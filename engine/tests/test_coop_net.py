# Copyright (C) 2026 Sacrappy

"""The co-op session over UDP (host/hl_coop_net.c) on loopback: a host and a guest each see the other's place and pose; a wrong
passphrase sees nothing; hostile datagrams (bad magic, oversized, truncated, a stranger speaking as a guest) change nothing.

python -I -B tests/test_coop_net.py
"""
import shutil
import socket
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PORT = 47311


def build(tmp):
    compiler = shutil.which("gcc") or shutil.which("clang")
    if not compiler:
        return None
    exe = Path(tmp) / "net_test.exe"
    cmd = [compiler, "-std=gnu11", "-Wall", "-Wextra", "-O1", "-DHL_COOP_NET_LOOPBACK_ONLY", "-o", str(exe), str(ROOT / "tests" / "hl_coop_net_test.c")]
    if compiler.lower().find("mingw") >= 0 or exe.suffix == ".exe" and __import__("os").name == "nt":
        cmd.append("-lws2_32")
    r = subprocess.run(cmd, text=True, capture_output=True)
    assert r.returncode == 0, r.stderr
    return exe


def pair(exe, port, hpass=None, gpass=None, noise=None):
    h = subprocess.Popen([str(exe), "host", str(port)] + ([hpass] if hpass else []), stdout=subprocess.PIPE, text=True)
    g = subprocess.Popen([str(exe), "guest", str(port)] + ([gpass] if gpass else []), stdout=subprocess.PIPE, text=True)
    if noise:
        noise(port)
    return h.communicate(timeout=60)[0], g.communicate(timeout=60)[0]


def hostile(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for data in (b"", b"x" * 12, b"HLCP" + b"\0" * 8, b"\xff" * 2000, b"HLCP\x01\x03\x01\x00" + b"\0" * 80):
        s.sendto(data, ("127.0.0.1", port))
    s.close()


class CoopNet(unittest.TestCase):
    def test_session(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = build(tmp)
            if exe is None:
                self.skipTest("no C compiler")
            h, g = pair(exe, PORT, noise=hostile)
            self.assertIn("saw 20.0 5.0 -7.0 Move", h)   # the host sees the guest
            self.assertIn("saw 10.0 5.0 -7.0 Wait", g)   # the guest sees the host
            h, g = pair(exe, PORT + 1, "alpha", "alpha")
            self.assertIn("saw 20.0", h)
            self.assertIn("saw 10.0", g)
            h, g = pair(exe, PORT + 2, "alpha", "beta")
            self.assertIn(" 0\n", h)   # a wrong passphrase: nothing seen
            self.assertIn(" 0\n", g)


if __name__ == "__main__":
    unittest.main()
