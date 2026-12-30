# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""HOS_FPS_CLOTH_60: the cloth's solve gate (host/oot_high_fps.h, oot_cloth_gate; after Longshot 24e73f1f0 and 7c3c16f0a, cfw34683 and
Jeff Aigner). Above a cap of 60 a frame solves only when the game clock crosses a whole 60th: 60 solves a second at any rate, every
job of one frame makes the same choice, a cap of 60 (not timed), a step of 1 or more, 0, NaN and a clock gone back solve.

python -I -B tests/test_cloth_gate.py [--cc gcc]
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

RUN_ALL_ARGS = ["--cc", "gcc"]
ROOT = Path(__file__).resolve().parents[1]

C = r"""
#include "oot_high_fps.h"
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

/* (frames of `step` 60ths, `jobs` jobs each: the solves, and every job of a frame must agree) */
static int solves(double step, int frames, int jobs, int timed) {
    OotClothGate g = OOT_CLOTH_GATE_INIT;
    double clock = 1000.0;
    int n = 0;
    for (int f = 0; f < frames; f++) {
        clock += step;
        const int first = oot_cloth_gate(&g, clock, (float)step, timed);
        for (int j = 1; j < jobs; j++) CHECK(oot_cloth_gate(&g, clock, (float)step, timed) == first);
        n += first;
    }
    return n;
}
int main(void) {
    /* (a second of game time is 60 clock units: 60 solves at 120, 144, 240 and 200 fps, within one) */
    const double rates[] = {75, 90, 120, 144, 165, 200, 240, 360};
    for (int i = 0; i < 8; i++) {
        const int frames = (int)rates[i];   /* one second of frames: step = 60 / rate */
        const int n = solves(60.0 / rates[i], frames, 5, 1);
        CHECK(n >= 59 && n <= 61);
    }
    CHECK(solves(0.5, 120, 3, 1) >= 60 && solves(0.5, 120, 3, 1) <= 61);   /* (120 fps: one frame in two, the first frame solves) */
    CHECK(solves(0.5, 120, 3, 0) == 120);                 /* (a cap of 60: every frame) */
    CHECK(solves(1.0, 60, 3, 1) == 60 && solves(1.7, 60, 3, 1) == 60);   /* (a whole step or more) */
    CHECK(solves(0.0, 10, 3, 1) == 10);
    {   /* (the first frame solves; a clock gone back solves; NaN solves and clears the gate) */
        OotClothGate g = OOT_CLOTH_GATE_INIT;
        CHECK(oot_cloth_gate(&g, 10.25, 0.5f, 1) == 1);
        CHECK(oot_cloth_gate(&g, 10.75, 0.5f, 1) == 0);
        CHECK(oot_cloth_gate(&g, 11.25, 0.5f, 1) == 1);
        CHECK(oot_cloth_gate(&g, 2.0, 0.5f, 1) == 1);
        CHECK(oot_cloth_gate(&g, 2.5, 0.5f, 1) == 0);
        CHECK(oot_cloth_gate(&g, NAN, 0.5f, 1) == 1 && !g.have);
        CHECK(oot_cloth_gate(&g, 2.75, NAN, 1) == 1 && !g.have);
        CHECK(oot_cloth_gate(&g, 3.0, 0.5f, 1) == 1);
    }
    printf("ok\n");
    return 0;
}
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cc", default="gcc")
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as d:
        src, exe = Path(d) / "t.c", Path(d) / "t.exe"
        src.write_text(C)
        r = subprocess.run([a.cc, "-O1", "-I", str(ROOT / "host"), str(src), "-o", str(exe), "-lm"], capture_output=True, text=True)
        if r.returncode:
            sys.exit("compile failed:\n" + r.stdout + r.stderr)
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        if r.returncode or "ok" not in r.stdout:
            sys.exit("FAIL: " + r.stdout + r.stderr)
    print("cloth gate: ok")


if __name__ == "__main__":
    main()
