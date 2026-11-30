# Copyright (C) 2026 Sacrappy

"""The co-op presence protocol's codec and checks (host/hl_coop_proto.h), compiled alone and run over plain buffers
(tests/hl_coop_proto_test.c): the layout, malformed, oversized, replayed and out-of-range packets, the passphrase tag, the
sequence window, the rate limit, a fuzz run.

python -I -B tests/test_coop_proto.py
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class CoopProto(unittest.TestCase):
    def test_codec_and_checks(self):
        compiler = shutil.which("gcc") or shutil.which("clang")
        if not compiler:
            self.skipTest("no C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "proto_test.exe"
            build = subprocess.run([compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-o", str(exe),
                                    str(ROOT / "tests" / "hl_coop_proto_test.c")], text=True, capture_output=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
