"""The pipeline state lists (gpu/vk/vk_draw.cpp: hookshot_pipeline_states.bin, written as the game is played): show one, or merge
several into the list a release ships (work/pipeline_states.bin, copied by nx2/make_game.py beside the game as
hookshot_pipeline_states_shipped.bin, whose pipelines the first start's shader preparation builds before the title).

    python -I nx2/pipeline_states.py <list>...                    what they hold
    python -I nx2/pipeline_states.py --out work/pipeline_states.bin <list>...   merged, each pipeline once

A list holds no game code: each record is a pipeline's stage code keys (hashes of the game's shaders, which the player's own
hookshot_shaders.bin turns back into the shaders), the program variant's hash, and the formats and draw state baked into the pipeline.

    <list>: "HKSTATE2", u32 record size (696), then the records:
            u64 code[4] (vertex or mesh, fragment, task, the header-only stage), u64 variant,
            u32 mesh, topology, targets, samples, depth format, has depth, u32 color formats[8], u8 color types[8],
            u64 blend[8], u32 vertex attributes[16], u32 attribute count, u32 strides[16], u32 divisors[16],
            u32 blend enables, channel mask, polygon mode, depth clamp, alpha to coverage, pad      (388 bytes: version 1's too)
            u32 answers (<= 128), u32 questions (<= 96), u32 reserved (0; 1: a version 1 record carried), u32 pointer words (<= 16),
            u32 pointer words[16] (the constant buffer words the translation found to be pointers: stage << 24 | buffer << 16 | offset),
            u8 answers[128] (each answer's type, in the order the translation lists them), u8 questions[96] (each as asked), 4 zero bytes
    "HKSTATE1" (528 bytes: the same 388, then u32 answers (<= 24), u32 questions (<= 32), u32 answers[24] (stage, descriptor,
    image, type), u8 questions[32]) is read too. A record is the same pipeline in either version when its first 388 bytes are the same
    (the identity): the merge keeps one of them, the version 2 one, and the one that kept answers over one that kept none.
"""
import argparse
import collections
import struct
import sys

MAGIC = b"HKSTATE2"
SIZE = 696
MAGIC1 = b"HKSTATE1"
SIZE1 = 528
CORE = 388


def read(path):
    """The records of a list, each as a version 2 record (a version 1 one carried: its answers' types in their order, reserved 1)"""
    with open(path, "rb") as f:
        data = f.read()
    size = struct.unpack_from("<I", data, 8)[0] if len(data) >= 12 else 0
    body = data[12:]
    if data[:8] == MAGIC and size == SIZE:
        return [body[i:i + SIZE] for i in range(0, len(body) - SIZE + 1, SIZE)]
    if data[:8] == MAGIC1 and size == SIZE1:
        out = []
        for i in range(0, len(body) - SIZE1 + 1, SIZE1):
            r = body[i:i + SIZE1]
            na, nq = struct.unpack_from("<2I", r, 388)
            if na > 24 or nq > 32:
                continue
            types = bytes(struct.unpack_from("<I", r, 396 + 4 * k)[0] & 0xFF for k in range(na))
            out.append(r[:CORE] + struct.pack("<4I", na, nq, 1, 0) + bytes(64) + types.ljust(128, b"\x00") + r[492:492 + nq].ljust(96, b"\x00") + bytes(4))
        return out
    raise SystemExit("%s: not a pipeline state list" % path)


def describe(recs):
    programs = collections.Counter()
    kinds = collections.Counter()
    for r in recs:
        code = struct.unpack_from("<4Q", r, 0)
        mesh = struct.unpack_from("<I", r, 40)[0]
        programs[(code, mesh)] += 1
        kinds["mesh" if mesh else "graphics"] += 1
    return "%d pipelines (%s) of %d programs" % (len(recs), ", ".join("%s %d" % kv for kv in sorted(kinds.items())), len(programs))


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("lists", nargs="+")
    p.add_argument("--out")
    a = p.parse_args()
    merged, at = [], {}   # (by identity: the first 388 bytes)
    for path in a.lists:
        recs = read(path)
        print("%s: %s" % (path, describe(recs)))
        for r in recs:
            k = r[:CORE]
            if k not in at:
                at[k] = len(merged)
                merged.append(r)
                continue
            old = merged[at[k]]
            # (the same pipeline: a record that kept answers is better than one that kept none; else the version 2 one, else the first)
            have = lambda x: struct.unpack_from("<2I", x, 388) != (0, 0)
            if have(r) and not have(old):
                merged[at[k]] = r
            elif have(r) == have(old) and old[396] == 1 and r[396] == 0:
                merged[at[k]] = r
    if a.out:
        with open(a.out, "wb") as f:
            f.write(MAGIC + struct.pack("<I", SIZE) + b"".join(merged))
        print("%s: %s" % (a.out, describe(merged)))


if __name__ == "__main__":
    sys.exit(main())
