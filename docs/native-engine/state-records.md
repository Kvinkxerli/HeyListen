# The pipeline state list: records, versions and what is prepared before play

The game builds its graphics pipelines before play from a list of recorded states (`hookshot_pipeline_states_shipped.bin`, from
`profile/pipeline_states.bin`, and the player's own `hookshot_pipeline_states.bin`). A record is one pipeline: the stages' code keys, the
texture answers the program was translated with, the formats and the draw state. No shader text, no title id, no path.
Code: `engine/gpu/vk/vk_draw.cpp` (`StateRecV1`, `StateRecV2`, `state_list_read`, `state_record`, `state_list_prepare`),
`vk_shader.cpp` (`seed_variant_of`), `state_report.h` (what a player sends). Tools: `engine/nx2/pipeline_states.py` (merge),
`tools/release/check_states.py` (the rules), `tools/release/zone_coverage.py`.

## Layouts

Both start with the same 388 bytes, which are also a record's identity (a pipeline is the same pipeline in either version when
they are equal; the sent file and the merge go by it): code keys x4, variant (the hash of the answers), mesh, topology, targets,
samples, depth format, has depth, colour formats[8], colour types[8], blend[8], vertex attributes[16], attribute count, strides[16],
divisors[16], blend enables, channel mask, polygon mode, depth clamp, alpha to coverage, one zero word.

| Version | File magic | Record | Then |
|---|---|---|---|
| 1 | `HKSTATE1` | 528 | u32 answers (at most 24), u32 questions (at most 32), 24 u32 answers (stage, descriptor, image, type), 32 question bytes. A variant with more answers or questions kept none |
| 2 | `HKSTATE2` | 696 | u32 answers (at most 128), u32 questions (at most 96), u32 reserved (0, or 1: a version 1 record carried over), u32 pointer words (at most 16), 16 u32 pointer words (stage << 24, constant buffer << 16, offset; never a value), 128 answer bytes (each answer's type, 0x80 for an integer format, in the order the translation lists them), 96 question bytes, 4 zero bytes |

Version 2 keeps the answers by their order, not by descriptor: the start translates the program again and takes its own descriptors,
which differ between GPUs (a mesh program made with the compute fallback has more stages than a native one). The game reads both
versions, writes version 2 only (an own list found in version 1 is written again as version 2 at the first new record), and
`nx2/pipeline_states.py` merges both into version 2 (one record per identity: the one that kept answers, then the version 2 one).
A version 1 record carried over is `reserved = 1`; a shipped record that is carried over or kept no answers is "poor": a version 2
record of the same identity from a player is sent once (`state_report.h` `record_poor`), so the list improves through play.
The relay (the owner's private server) has to accept `"v": 2`, `record_size` 696, `HKSTATE2`, and dedupe by the first 388 bytes.
A session queues at most 1,400 records (under 1 MB of payload).

## A variant before the game

`state_list_prepare` makes each program once from the seed (`hookshot_shaders.bin`, nx2/shader_census.py), then each variant of it
(`seed_variant_of`): the translation takes the record's questions in the order asked, and the record's answers are put on the descriptors
the translation lists. The variant counts as made when the translation has as many answers as the record; it is made under its own hash,
which the notes find by the record's (so a record recorded on another GPU's layout is prepared here too). Before this, a version 1
record counted as made when the descriptors it named existed, whatever the translation had.

## The reasons a listed state is not prepared (the log's `state list:` line counts each)

| Reason | Where | Now |
|---|---|---|
| a stage is not in the seed | `state_list_prepare`, `seed_program_of` | The development slots had a seed of 8 Nov (36,397 stages); the census of today (nx2/shader_census.py, 42,856 stages) has all 222 stages the 149 programs lack. A player's seed is made at each install or update (make_game.py). Replace a slot's seed |
| the record kept no answers | version 1 past 24 answers or 32 questions | Version 2 has room for 128 / 96 (the most seen in play: 24 / 41). 503 records (236 variants of 193 programs; 372 of them from the earlier shipped list, 9 from the relay) stay poor: no answers and no questions to translate with, and the 19-zone tour does not draw their pipelines with the present build (a v2 record of the same identity replaces one the day a run or a player draws it). Only 54 of them are of programs that have any record with answers |
| the recorded answers do not fit the translation | `seed_variant_of` | Explained (2 Dec): 2,354 of the shipped list's 2,356 were recorded by a build or a GPU without handle tables (`RX_VK_HANDLE_TABLES=0`, or before 17 Nov: a handle read from a table was one or two single descriptors, not one array of 64), so their translation had one or two descriptors more. They come from the development slots' and the earlier shipped list's records (the same list's records from after 17 Nov all fit). Their questions are asked again by the translation here (876 of 877 variants took exactly as many as the record has), the textures' types follow from the questions, and the variant it has is the one a draw makes here: the start notes the record under that variant ("from their questions" in the log). 1,872 of the 2,400 records had a twin of the same draw state that fits, so the pipelines they come to were mostly built already (11,458 distinct pipelines before, 11,545 after). `RX_VK_STATE_LIST_DIAG=1` translates each such record again as the other kind of GPU would (kept nowhere) and says how many fit that one. 2 records remain (a translation that took 24 of 25 questions; one that has neither) |
| a mesh program on a GPU without mesh shaders | `state_list_prepare` | Skipped: the fallback's pipelines need the vertex input a native mesh record does not hold. Per GPU |
| a header-only stage | `state_list_prepare` | None in the list |
| a program too big for the driver's compile (memory rule) | `precompile_run` | Linux, Mesa's Intel driver only |
| the update path | `state_list_prepare(background)` | A lazy update (in play) makes programs only and notes no pipeline: the next start does |
| the compute programs | `precompile_run` | Lazy when the pipeline cache has this driver's data |

Several records are one pipeline (draw state that is dynamic is in the record but not in the pipeline's key): 22,130 noted records come to
11,457 distinct pipelines, all built before play.

## What a start with the list did (2 Dec, the main PC, RTX 5070, a cold start: no program cache, no pipeline caches, an empty driver cache)

The list of 24,990 records (25,351 of the earlier list merged by identity, and 117 pipelines a tour of 19 zones made in play), a seed made
by today's census, `RX_VK_STATE_LIST_DIAG=1`:

- `state list: 2859 records not noted: ... 503 whose variant kept no answers ..., 2356 whose recorded answers do not fit the translation here; 22130 records are 11457 distinct pipelines`,
  `precompile: 11457 graphics (11457 made, 0 not)`: every pipeline the noted records come to is built before play; 0 programs "with stages not
  in the seed" (149 with the slots' seed of 8 Nov). The 2,859 records left are 11.4 % of the list: 503 are version 1 records that kept nothing
  (a new record of the same pipeline replaces them when a run or a player makes it), 2,356 are variants whose play had one or two texture
  descriptors more than the translation here has.
- A warp tour of 19 zones (Market, Hyrule Field, Kakariko, Kokiri, Lost Woods, Death Mountain Trail, Goron City, Dodongo's Cavern,
  Zora's River and Domain, the Castle, the Sacred Forest Meadow, the Graveyard, the Crater, Zora's Fountain, Gerudo Valley, the Wasteland): 0
  draws left out, 0 waits for shaders or pipelines, 21 programs failed to translate (the same at the start: none in play), and one pipeline
  made in play, a state the list did not hold (it is in the list now). The same tour with the version 1 list and the slots' seed made 723 pipelines in play.
- Cost against main's list of 9,854 states (same build, seed and cold caches, one zone): start to play 384 s against 393 s, the precompile 6,264
  pipelines in 86 s against 11,457 in 130 s, the driver's cache 354 MB against 555 MB.


### Again after the handle table finding (2 Dec, later: the same list, a cold start again, without the diagnostics)

- `state list: 505 records not noted: ... 503 whose variant kept no answers ..., 2 whose recorded answers do not fit the translation here; 24485 records are
  12855 ...` (the precompile built `11545 graphics (11545 made, 0 not)` from the cold start's own notes), `1564 variants by their textures (687 made, 876 from
  their questions)`: 99.0 % of the list is noted (24,485 of 24,990 records; 11.4 % were not before).
- The 19-zone tour again (23 warps, 30 s each, the `map:` line of each zone confirmed): the pipeline counter stayed at 11,905 from the first frame of play to the
  last (0 pipelines made in play, against 1 before and 723 with the version 1 list), 0 draws left out, 0 waits for shaders or pipelines, 21 programs
  failed (the same at the start).
- The start: play began 388 s after the process started (a cold start, no program cache, no pipeline caches), the precompile 135 s; the driver's cache 567 MB.

Note on the history: the subject of commit db737ea48 says "with the 140 the tour of 19 zones made in play"; the figure the notes above use is the one measured afterwards (117 pipelines the tour made in play that the earlier list lacked), and the list holds 24,990 records once merged by identity. Read the subject with that correction.
