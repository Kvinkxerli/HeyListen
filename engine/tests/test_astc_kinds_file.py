# Copyright (C) 2026 Sacrappy

"""The ASTC blocks' kinds kept between runs (RX_VK_ASTC_BC1, RX_VK_ASTC_BC5; no game/GPU required).

A big ASTC texture is kept as BC1 when its blocks are all opaque and as BC5 when they are all gray, which reading its blocks
at its creation tells: ~600 ms a run on the replay thread, the same textures every run. What a content's blocks were found
to be is kept in the game folder's hookshot_astc_kinds.bin, by the content's hash, so the next run hashes them
(as the first upload does anyway) and reads them no more.

This compiles and runs the file's rules (gpu/vk/astc_kinds_file.h: a round trip, a file cut short, longer, of another version
or too big taken as none) and checks that the renderer reads it before its first read of a content and writes it back.

python -I -B tests/test_astc_kinds_file.py [--cxx g++]
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (tests/srccut.py: python -I leaves this folder off the path)
from srccut import block   # noqa: E402

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]
VK = ROOT / "gpu/vk"


def check_source():
    texture = (VK / "vk_texture.cpp").read_text(encoding="utf-8")
    fail = []
    kinds = block(texture, "uint32_t storage_kinds(")
    look = kinds.find("kinds_by_content.find(content)")
    if look < 0 or kinds.rfind("kinds_file_load();", 0, look) < 0:
        fail.append("storage_kinds: the file is not read before the first look-up by content")
    if "kinds_file_dirty = true;" not in kinds:
        fail.append("storage_kinds: a content read is not marked to be written to the file")
    if "astc_kinds_file::save(kinds_file_path()" not in block(texture, "void kinds_file_frame("):
        fail.append("kinds_file_frame: the file is not written to the game folder's kinds file")
    frame = block(texture, "void texture_frame(")
    if "kinds_file_frame();" not in frame:
        fail.append("texture_frame: kinds_file_frame is not called every frame")
    elif frame.find("kinds_file_frame();") > frame.find("ledger_frame();"):
        fail.append("texture_frame: kinds_file_frame comes after the frame's own work, as it would when the frame is skipped")
    if fail:
        raise SystemExit("\n".join(fail))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="astc-kinds-file-") as tmp:
        exe = Path(tmp) / "astc-kinds-file"
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests/test_astc_kinds_file.cpp"), "-o",
                        str(exe)], check=True)
        subprocess.run([str(exe), tmp], check=True)
    check_source()
    print("PASS: the ASTC blocks' kinds kept between runs, and the renderer reads and writes them")


if __name__ == "__main__":
    main()