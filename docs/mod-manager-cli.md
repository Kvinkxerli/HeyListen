<!-- Copyright (C) 2026 Sacrappy -->
<!-- Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md -->

# The mod manager as a service: the command line contract

The mod manager's core is one Python file, `mods.py` (`engine/builder/py/hookshot_builder/mods.py` in the source tree, `tools/modmgr/mods.py` in a
release). The launchers and the **in-game menu** use it as a helper process: they start it, read ONE JSON object, and draw. This page is the contract.
`engine/tests/test_mod_cli_contract.py` reads the blocks marked `contract` below and fails when a real answer has a key the page does not list, lacks
one it lists, or has a value of another type.

## How to start it

```
python -I -B <path>/mods.py <command> [arguments] --game <game folder> [options]
```

- A FILE path, never `-m`; `-I -B` always; the arguments are an argument list, never one command string (a mod's name is an argument, not text pasted
  into a command). Use the build tools' Python (`tools/python/python.exe` in a release).
- The answer is ONE line of JSON, UTF-8, on stdout (`ensure_ascii` is off: `--ascii` below gives plain text). Nothing else is written to stdout.
- **Exit code**: 0 when `"ok": true`; 1 when `"ok": false`; 2 when the arguments are wrong (the answer is still the JSON error form).
- **Errors** always have this form, and `error` is a sentence for the player, never a stack trace:

```contract error
{"ok": false, "error": "str"}
```

- The process never asks anything and never needs a terminal. It may take long only for `gb install` (a download) and `gb list`/`show` on a slow
  network; every network call has a timeout (25 s).
- **One install at a time** per game folder: a second `install` / `gb install` (another process, another thread) is refused at once with the error
  "another install is already running in this game folder: ...". Reading commands are never blocked.
- **Names** (`name`, `folder`, `installed_as`, `order` entries, variant `id`s) are the exact text to pass back to a command. They may hold any
  character. To DRAW them use the row's `title` (see `--ascii`).

## Global options (any command)

| option | effect |
|---|---|
| `--game <folder>` | required. The game folder; the mods folder is `<game>/mods` (or `HOS_MODS`). |
| `--ascii` | every string of the answer is reduced to printable ASCII (accents dropped: `é` becomes `e`; anything else becomes `?`; control characters become a space; a new line stays). |
| `--charset <name>` | the same for another character set a font can draw (`latin1`, `cp1252`, ...); characters it cannot encode become `?`. `--ascii` is `--charset ascii`. |
| `--maxlen <n>` | every string that is not an identifier is cut to `n` characters, ending with `...` when cut. |

`--ascii`, `--charset` and `--maxlen` are done in the core, on the finished answer, so the menu gets text it can draw. They do NOT touch the
identifiers (the keys `name`, `folder`, `installed_as`, `order`, `moved_to`, `path`, `mods_folder`, `game`, `md5`, every key ending in `url`, the variant
`id`s, and the `mods` lists inside a conflict): those stay exact, because the menu passes them back. Draw `title` (installed mods) instead of `name`.
The objects `manifest` and `origin` are what an author or GameBanana says: display text, reduced like the rest. For the `gb` commands a `name` is display
text (GameBanana rows are passed back by `id`) and is reduced; only the urls, `path`, `md5`, `installed`, `installed_as` and the variant `id`s stay exact.

## Progress while it works

`gb install` (and `install`) with `--progress` writes lines on **stderr**, each ending with a new line, in exactly these two forms:

```
stage <download|verify|unpack>
progress <bytes done> <bytes total>
```

`progress` comes about once per megabyte during `stage download`, `total` is the size GameBanana gave. The final JSON is on stdout, as always.

**Stopping**: killing the process (the menu's Cancel) at any time is safe. The download goes to a file the OS removes when the process ends (nothing is
left in `mods/.cache/gb/dl`), nothing is installed unless the whole archive was downloaded and checked, an unpack is staged in a hidden folder and
moved into place in one step (a staging folder left by a killed process is removed by the next command that runs when no install is running).

## Commands

### `status`: everything the Installed view needs, in ONE call

`status [--since <state_id>]`. The list of installed mods, the conflicts, the rebuild answer and the "changed since the game started" inputs.

- `state_id`: a short text that changes when what the game READS at its start changes (which mods are on, their order, their RomFS files). Ask for it
  with `state-id` (or from `status`) when the game starts and keep it; later pass it as `--since`: `changed_since` is then `true` when the mods
  the game reads are not the ones it started with (a restart is needed), `false` when they are, and `null` when no `--since` was given.
- `needs_rebuild` is true when the enabled CODE mods differ from what the game was built with (a rebuild is needed, not just a restart).

```contract status
{
  "ok": "bool", "game": "str", "mods_folder": "str",
  "mods": [{
    "name": "str", "title": "str", "folder": "str", "kind": "str", "enabled": "bool", "locked": "bool", "order": "int", "size": "int", "files": "int",
    "replaces": ["str"], "replaces_total": "int", "code_patches": ["str"], "manifest": "obj|null", "origin": "obj|null", "readme": "str",
    "code_module": "str", "code_module_note": "str", "warnings": ["str"], "conflicts": ["str"]
  }],
  "conflicts": [{"$oneof": [
    {"type": "str", "mods": ["str"], "winner": "str", "files": ["str"], "count": "int", "text": "str"},
    {"type": "str", "mods": ["str"], "winner": "null", "build_id": "str", "offset": "int", "count": "int", "text": "str"}
  ]}],
  "needs_rebuild": "bool",
  "rebuild": {"needs_rebuild": "bool", "reason": "str", "added": ["str"], "removed": ["str"], "changed": ["str"], "code_mods": "str", "enabled_code_mods": ["str"]},
  "state_id": "str", "changed_since": "bool|null",
  "counts": {"mods": "int", "enabled": "int", "conflicts": "int"},
  "gb_installed": ["int"]
}
```

Fields of a mod row: `kind` is `romfs`, `exefs` (code patches) or `both`; `enabled` false means the folder's name starts with `-` (or `_`); `locked` means a
folder above it is off, so it cannot be switched alone; `order` is its place (1 = lowest priority; the LAST mod that has a file wins); `size` in bytes;
`replaces` the first 2000 RomFS paths it replaces (`replaces_total` is the whole count); `manifest` is what the AUTHOR's `mod.json` (else `mod.toml`)
says, as `{name, version, author, description, license, page_url, game_build[], requires[]}` with only the keys the author gave; `origin` is the
manager's own record for a mod installed from GameBanana (`{source, mod_id, file_id, file_date, name, version, author, license, md5, page_url, label,
file_name}`, keys present when known) and `null` otherwise; `readme` is the file name of its read-me or `""`.

`code_module` says how a mod with an added code module (`exefs/subsdk1..9`) stands, and `code_module_note` says why (the checker's sentence):
`none` (no such module; the note is `""`), `supported` (a patch and a module of the one family the recompiled game can run: the builder builds it
into the game, so a rebuild is needed), `unsupported` (it rewrites the game's instructions while it runs, or is not a module we can read: it cannot
be built into the game; the note says what stopped it), `unchecked` (the game folder keeps no copy of the game's code, `.hookshot_exefs`, so it cannot
be checked here: the builder checks it at the rebuild). The checker is `nx2/subsdk_mods.py` (it never runs the module); when it cannot be found the
case is `unsupported`.

### `list`

`list`: the same answer as `status` without `state_id`, `changed_since`, `counts` and `gb_installed`.

```contract list
{
  "ok": "bool", "game": "str", "mods_folder": "str",
  "mods": [{
    "name": "str", "title": "str", "folder": "str", "kind": "str", "enabled": "bool", "locked": "bool", "order": "int", "size": "int", "files": "int",
    "replaces": ["str"], "replaces_total": "int", "code_patches": ["str"], "manifest": "obj|null", "origin": "obj|null", "readme": "str",
    "code_module": "str", "code_module_note": "str", "warnings": ["str"], "conflicts": ["str"]
  }],
  "conflicts": [{"$oneof": [
    {"type": "str", "mods": ["str"], "winner": "str", "files": ["str"], "count": "int", "text": "str"},
    {"type": "str", "mods": ["str"], "winner": "null", "build_id": "str", "offset": "int", "count": "int", "text": "str"}
  ]}],
  "needs_rebuild": "bool",
  "rebuild": {"needs_rebuild": "bool", "reason": "str", "added": ["str"], "removed": ["str"], "changed": ["str"], "code_mods": "str", "enabled_code_mods": ["str"]}
}
```

### `state-id`

`state-id`: only the id, fast (no network, no conflict analysis). For the game to call at its start.

```contract state-id
{"ok": "bool", "state_id": "str"}
```

### `enable <name>` / `disable <name>`

The mod's folder gets or loses its `-`. `needs_rebuild` is only present when something changed.

```contract switch
{"ok": "bool", "name": "str", "enabled": "bool", "changed": "bool", "needs_rebuild?": "bool"}
```

### `order <name> [<name> ...]` and `move <name> up|down`

`order` puts the names given last, in that order (lowest priority first). `move` moves one mod one place (`up` = lower priority).

```contract order
{"ok": "bool", "order": ["str"]}
```

### `remove <name>`

Moves the mod to `mods/.removed/`; nothing is deleted.

```contract remove
{"ok": "bool", "name": "str", "moved_to": "str", "note": "str"}
```

### `install <zip or folder> [--name N] [--replace] [--off] [--force]`

The safe install of a local archive. Refused whole, with nothing written, for a hostile archive; an archive that adds a code module (`subsdk`) is
checked once unpacked (see `code_module` above): a module of the supported family is installed like any code mod, `needs_rebuild` is true and `notes`
says "this mod adds a code module of the supported kind"; an unsupported one is refused with the checker's reason (nothing installed), unless
`--force`; when the game folder keeps no copy of the game's code the mod is installed OFF (`enabled` false, a warning says it will be checked at the
rebuild). Windows programs and scripts in it are dropped with a warning.

```contract install
{"ok": "bool", "installed": ["str"], "enabled": "bool", "warnings": ["str"], "notes": ["str"], "needs_rebuild": "bool"}
```

### `readme <name>`

```contract readme
{"ok": "bool", "name": "str", "file": "str", "text": "str"}
```

### `needs-rebuild`

```contract needs-rebuild
{"ok": "bool", "needs_rebuild": "bool", "reason": "str", "added": ["str"], "removed": ["str"], "changed": ["str"], "code_mods": "str", "enabled_code_mods": ["str"]}
```

`code_mods` is the value to give the builder's `--code-mods` option for the rebuild (`on` when a code mod is enabled).

### `gb list [--page N] [--sort ALIAS] [--search TEXT] [--category ID] [--adult]`

One page (15 mods) of GameBanana's library of this game. Sort aliases: `Generic_Newest`, `Generic_Oldest`, `Generic_LatestModified`,
`Generic_NewAndUpdated`, `Generic_LatestUpdated`, `Generic_Alphabetically`, `Generic_ReverseAlphabetically`, `Generic_MostLiked`, `Generic_MostViewed`,
`Generic_MostCommented`, `Generic_LatestComment`, `Generic_MostDownloaded`. Write the text options as `--search=TEXT` (a text that starts with `-` is safe).
Mods with a content rating are left out (counted in `hidden_adult`) unless `--adult`. Answers are cached 10 minutes. `picture_url` is for `gb picture`;
`page_url` is only ever an `https://gamebanana.com/...` address (else `""`).

```contract gb-list
{
  "ok": "bool", "page": "int", "per_page": "int", "total": "int", "pages": "int", "complete": "bool", "hidden_adult": "int",
  "mods": [{
    "id": "int", "name": "str", "version": "str", "author": "str", "author_url": "str", "category": "str", "likes": "int", "views": "int", "updated": "int",
    "added": "int", "has_files": "bool", "obsolete": "bool", "adult": "bool", "page_url": "str", "picture_url": "str", "installed": "bool",
    "installed_as": "str", "maybe_update": "bool"
  }]
}
```

### `gb categories`

```contract gb-categories
{"ok": "bool", "categories": [{"id": "int", "name": "str", "count": "int"}]}
```

### `gb show <mod id>`

The detail of one mod: the author's text as plain text, the credits, and the FILES (newest first). `installable` false comes with `refusal`, a sentence
(GameBanana has not finished checking it, it is not a .zip, it is too big: the sentence names the setting `limits.max_archive_bytes`, ...). `date`
and `updated` are Unix seconds.

```contract gb-show
{
  "ok": "bool", "id": "int", "name": "str", "version": "str", "trashed": "bool", "withheld": "bool", "private": "bool", "obsolete": "bool", "game": "int",
  "description": "str", "license": "str", "license_checklist": {"yes": ["str"], "ask": ["str"], "no": ["str"]},
  "credits": [{"group": "str", "authors": ["str"]}], "downloads": "int", "likes": "int", "updated": "int", "page_url": "str", "category": "str",
  "author": "str", "author_url": "str", "adult": "bool",
  "files": [{"id": "int", "file": "str", "label": "str", "size": "int", "date": "int", "downloads": "int", "url": "str", "md5": "str", "archived": "bool",
             "installable": "bool", "refusal": "str"}],
  "installed": "bool", "installed_file_id": "int", "update_available": "bool"
}
```

### `gb install <mod id> [--file <file id>|auto] [--variant NAME] [--progress]`

Installs ONE file after the player's click. The answer is one of three forms:

1. **Installed** (the `install` answer plus the mod's ids). With `--file auto`, `picked` says which file was taken and `others` lists the other files of the
   mod (so the menu can say "installed the newest; 2 other files exist").
2. **choose_file**: the mod has several files and neither `--file` nor `auto` was given: nothing was downloaded or installed; `files` is the list.
3. **choose_variant**: the archive holds several mods; nothing was installed; call again with `--variant <id>`.

`--file auto` picks the file a player expects: the mod's only file; else the NEWEST file that is installable and not archived; when none is installable the
call is refused with the reason of the newest. An update of an installed GameBanana mod replaces it in its own folder (the old one goes to `mods/.removed`).

```contract gb-install
{"$oneof": [
  {"ok": "bool", "installed": ["str"], "enabled": "bool", "warnings": ["str"], "notes": ["str"], "needs_rebuild": "bool", "mod_id": "int", "file_id": "int",
   "page_url": "str", "author": "str", "updated": "bool",
   "picked?": {"id": "int", "file": "str", "label": "str", "size": "int", "date": "int", "downloads": "int", "url": "str", "md5": "str", "archived": "bool",
               "installable": "bool", "refusal": "str"},
   "others?": [{"id": "int", "file": "str", "label": "str", "size": "int", "date": "int", "downloads": "int", "url": "str", "md5": "str", "archived": "bool",
                "installable": "bool", "refusal": "str"}]},
  {"ok": "bool", "installed": ["str"], "choose_file": "bool", "mod_id": "int", "name": "str",
   "files": [{"id": "int", "file": "str", "label": "str", "size": "int", "date": "int", "downloads": "int", "url": "str", "md5": "str", "archived": "bool",
              "installable": "bool", "refusal": "str"}]},
  {"ok": "bool", "installed": ["str"], "choose_variant": "bool", "mod_id": "int", "file_id": "int", "name": "str", "variants": [{"id": "str", "files": "int"}]}
]}
```

What is checked before anything is unpacked (the refusals are errors in the form above): the mod is not trashed, withheld or private, is for this game and
has no content rating (unless allowed); GameBanana's analysis and virus scan of the file are `done`, `ok` and `clean`; it has a size and an MD5; it is a
`.zip` not over the size cap (the message names the cap and `limits.max_archive_bytes`); its address is `https` on `gamebanana.com` or a subdomain, each
redirect hop too; the download is cut at the announced size and its size and MD5 must match. Then the safe install.

### `gb updates`

For each installed GameBanana mod: an update exists only when the installed file is no longer among the mod's files (its author replaced it), or when the
mod's version changed and the same variant has a newer file. A sibling variant that is merely newer is not an update. `new_file_id` 0 with
`update_available` true means several current files are candidates (`candidates`).

```contract gb-updates
{"ok": "bool", "updates": [{"$oneof": [
  {"mod_id": "int", "name": "str", "installed_file_id": "int", "update_available": "bool", "new_file_id": "int", "new_label": "str", "reason": "str",
   "candidates": ["int"], "gone": "bool"},
  {"mod_id": "int", "name": "str", "error": "str"}
]}]}
```

### `gb picture <url>`

Fetches (once, cached) a picture URL a `gb list` row gave and returns the cache file's path (PNG, JPEG, GIF or WebP, at most 2 MB).

```contract gb-picture
{"ok": "bool", "path": "str"}
```

## Settings (in `<game>/mods/mods.json`)

```
{"order": [...], "gamebanana": {"adult": false}, "limits": {"max_archive_bytes": 2147483648, "max_total_bytes": 2147483648, "max_files": 20000,
 "max_file_bytes": 1073741824}}
```

`order` is written by the manager. The manager also writes `mods/load_order.txt`, the plain list the game reads at its start (one enabled mod's name per
line, the last one wins; the game ignores names that are no mod). `limits` and `gamebanana.adult` are the player's settings.

## What the contract test checks

`engine/tests/test_mod_cli_contract.py` runs every command above (against a game folder it makes and a GameBanana look-alike on localhost) and compares each
answer with its `contract` block: the same keys, no more and no fewer (a key written `name?` is optional), the same types (`str`, `int`, `bool`, `null`,
`obj`, `any`, `a|b`, `[T]` for a list of T, `{"$oneof": [...]}` for alternatives). It also checks the exit codes, the error form, the `--ascii` /
`--charset` / `--maxlen` reduction, the progress lines, and that killing a `gb install` leaves nothing in `mods/.cache/gb/dl`.
