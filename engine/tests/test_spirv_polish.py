"""The run-time polish of a translated module (RX_VK_POLISH, default off; gpu/vk/spirv_polish.h).

The header is compiled and run on its own against hand-made modules (the negation made on register bits becomes OpFNegate, every
other xor stays; the float-control and contraction drops; a truncated module untouched). The source is checked to apply it where the
driver's module is made, and to put the mask in the pipeline ledger's fingerprint.

python -I -B tests/test_spirv_polish.py [--cxx g++]
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VK = ROOT / "gpu/vk"


def check_source():
    shader = (VK / "vk_shader.cpp").read_text(encoding="utf-8")
    for needle in ("SpirvPolish::EnvMask()", "SpirvPolish::Apply(polished, polish)", "add(0x504F4C49534800ull | polish)"):
        if needle not in shader:
            raise SystemExit("vk_shader.cpp no longer has: " + needle)
    if shader.index("SpirvPolish::Apply(polished, polish)") > shader.index("ci.codeSize = spirv.size() * 4;"):
        raise SystemExit("the polish is applied after the module's size is taken")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    check_source()
    with tempfile.TemporaryDirectory(prefix="spirv-polish-") as tmp:
        exe = Path(tmp) / "polish"
        subprocess.run([args.cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-D_CRT_SECURE_NO_WARNINGS", "-I", str(VK), "-I", str(VK / "eden"),
                        str(ROOT / "tests/test_spirv_polish.cpp"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
