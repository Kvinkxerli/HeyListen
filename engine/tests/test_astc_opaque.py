# Copyright (C) 2026 Sacrappy

"""Compile and run the check of which ASTC blocks are opaque or gray by their encoding alone (gpu/vk/astc_block_kind.h; no
game/GPU). Ported from Longshot de091ae29's tests/test_astc_opaque.py: this tree has no texdecode folder, so the full decode
the rule is checked against is suyu's (engine/gpu/third_party/suyu), -DNDEBUG over its asserts (an error block decodes to
transparent black, as the check expects).

The second check reads gpu/vk/vk_texture.cpp's sources: Sacrappy's PR 168 review asked for ONE rule - the endpoint rule -
in create() and in the upload check, the opaque test before the gray one, and the upload's verdict written back. This pins
those invariants, so a later change cannot put the remake loop back."""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (tests/srccut.py: python -I leaves this folder off the path)
from srccut import block  # noqa: E402


def check_source():
    texture = (ROOT / "gpu/vk/vk_texture.cpp").read_text(encoding="utf-8")
    fail = []
    upload = block(texture, "bool upload_astc_gpu(")
    if "astc_block_kinds::blocks_kinds(" not in upload:
        fail.append("upload_astc_gpu: the upload check does not use the endpoint rule (astc_block_kinds::blocks_kinds)")
    if "astc_bytes_alpha(" in upload:
        fail.append("upload_astc_gpu: the upload check still uses the alpha-mode rule (astc_bytes_alpha)")
    if "kinds_memo[key] =" not in upload:
        fail.append("upload_astc_gpu: an upload that disagrees does not write its verdict back to the memo")
    create = block(texture, "if (want_bc1 || want_bc5) {")
    if create.index("want_bc1 && (kinds & kAstcOpaque)") > create.index("want_bc5 && (kinds & kAstcGray)"):
        fail.append("create: the gray test still runs before the opaque test (gray opaque textures double in size)")
    if fail:
        raise SystemExit("\n".join(fail))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="astc-opaque-") as tmp:
        exe = Path(tmp) / "astc-opaque"
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-DNDEBUG",
                        "-I", str(ROOT / "gpu/third_party/suyu"), "-I", str(ROOT / "gpu/compat"),
                        str(ROOT / "tests/test_astc_opaque.cpp"),
                        str(ROOT / "gpu/third_party/suyu/video_core/textures/astc.cpp"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    check_source()
    print("PASS: the ASTC blocks' kinds, and one rule in create() and the upload check")


if __name__ == "__main__":
    main()