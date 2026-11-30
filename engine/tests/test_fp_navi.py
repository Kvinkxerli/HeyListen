# Copyright (C) 2026 Sacrappy

"""Game-free: the First person option's search for Navi reads nothing it has not range-checked.

Cuts fp_rd, the guest call, fp_set_materials_on, fp_navi_try and fp_navi_search out of host/hos_main.c and compiles them
with tests/fp_navi_test.c: a fake heap and main, a fake Link, look-alike objects whose model list, slot, model or vtable
pointers lie outside the mapped ranges, and a real-looking Navi. The traps must be skipped with no read outside the fake
ranges, Navi found, and one search's model look-ups bounded.

    python -I -B tests/test_fp_navi.py [--cc gcc]
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (python -I leaves the check's own folder off the path)
from srccut import between

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cc", default=shutil.which("gcc") or shutil.which("clang") or "cc")
    a = p.parse_args()
    text = (ROOT / "host" / "hos_main.c").read_text(encoding="utf-8")
    cut = "\n".join([
        between(text, "static int fp_in_main(", "static int fp_set_head_visible("),
        between(text, "static int fp_heap_ptr(", "static void fp_navi(Ctx *c, uint64_t link"),
    ])
    with tempfile.TemporaryDirectory(prefix="heylisten-fp-navi-") as tmp:
        temp = Path(tmp)
        (temp / "fp_navi_cut.inc").write_text(cut, encoding="utf-8")
        exe = temp / "fp_navi_test"
        cmd = [a.cc, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(temp), "-I", str(ROOT / "host"), str(ROOT / "tests/fp_navi_test.c"),
               *(["-lm"] if sys.platform != "win32" else []), "-o", str(exe)]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        assert r.returncode == 0, r.stdout
        r = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        assert r.returncode == 0 and "checks:" in r.stdout, r.stdout
        print(r.stdout.strip())
    print("ok: fp navi")


if __name__ == "__main__":
    main()
