"""The all-zero check's page list covers the final partial page (gpu/vk/vk_texture.cpp, the Windows zero check's
RX_VK_ZERO_UNTOUCHED page list; issue 124, Sacrappy's review of PR 169).

Sacrappy's review: the page list (page_keep) held total >> 12 pages, so a texture whose total is not a multiple of
4 KB lost its final partial page, and a read chunk made only of that tail page passed the "all its pages untouched"
test (the chunk loop's q < page_keep.size() guard lets an out-of-range index through), so the check never read those
bytes. Rounding the count up ((total + 4095) >> 12) puts the tail page back under all four verdicts.

The code is Windows-only (#if defined(_WIN32)): CI has no Windows job and never compiles it, and the Linux build does
not run it, so there is no game log line that proves it here. This check runs the rule on this PC: the page-list block
and the chunk's skip are cut out of the source and compiled with the Windows calls stubbed, over a 32 MiB + 2 KB
storage (33556480 bytes: 8192 full pages plus a 2 KB tail page, so total >> 12 drops the tail):
  - the tail written and nothing else: its page is in the list, marked kept, and the chunk made only of it is READ
    (with main's total >> 12 the same run drops the page and skips the chunk - the check fails there, which is what
    shows the rule, not the stubs, decides);
  - the tail clean: the chunk made only of it is still SKIPPED, as before (the four verdicts unchanged);
  - a storage that is a multiple of 4 KB: the count and the reads are unchanged by the rounding.
The places that use the list are read as text: the chunk loop's guard is q < page_keep.size() (an out-of-range index
passes it), and the written runs' and the imports' loops bound at pages.

python -I -B tests/test_zero_check_tail_page.py [--cxx g++]
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # (tests/srccut.py: python -I leaves this folder off the path)
from srccut import block   # noqa: E402

RUN_ALL_ARGS = ["--cxx", "{cxx}"]

ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r"""
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

// (the Windows the zero check's page list asks of: the block it is cut from is #if defined(_WIN32))
using ULONG_PTR = unsigned long long;
using DWORD = unsigned int;
using PVOID = void*;
struct PSAPI_WORKING_SET_EX_INFORMATION {
    PVOID VirtualAddress;
    struct { ULONG_PTR Flags; } VirtualAttributes;
};

// (what the working set says of each page, by page index, and what the written runs and the GPU imports say: the
// case sets them; the defaults say nothing, so every page is a skip candidate)
static std::vector<ULONG_PTR> g_flags;
static std::vector<std::pair<uint64_t, uint64_t>> g_written;
static std::vector<std::pair<uint64_t, uint64_t>> g_imported;
static const uint8_t* g_base = nullptr;
static bool g_ws_ok = true;

static void* GetCurrentProcess() { return (PVOID)g_base; }
static bool K32QueryWorkingSetEx(void*, PSAPI_WORKING_SET_EX_INFORMATION* ws, DWORD size) {
    if (!g_ws_ok) return false;
    for (DWORD i = 0; i < size / (DWORD)sizeof *ws; i++) {
        const uint64_t page = ((const uint8_t*)ws[i].VirtualAddress - g_base) >> 12;
        ws[i].VirtualAttributes.Flags = page < g_flags.size() ? g_flags[page] : 0;
    }
    return true;
}
static void logf(const char*, ...) { }
static void memory_written_runs(uint64_t, uint64_t, uint32_t, std::vector<std::pair<uint64_t, uint64_t>>& out) { out = g_written; }
static int memory_guest_imported(uint64_t lo, uint64_t hi) {
    for (const auto& r : g_imported) if (lo >= r.first && hi <= r.second) return 1;
    return 0;
}

struct Texture { uint64_t gpu = 0; };

// (the page list, then the chunk loop's skip and reads, as upload_all_zero's part() runs them: chunks of 64 KB over
// [0, total), a chunk read when its pages do not all say "nothing behind it")
static int run_case(uint64_t total, std::vector<uint64_t>& read) {
    std::vector<uint8_t> storage(total, 0);
    const uint8_t* p = storage.data();
    g_base = p;
    Texture tex;
    tex.gpu = 1ull << 36;   // (a live memory's guest address: under the 1 << 40 import ceiling, as the check requires)
    const auto t0 = std::chrono::steady_clock::now();   // (the cut's mode-2 branch times from it; the real one is taken before the #if)
    @KEEP@
    for (uint64_t at = 0; at < total; at += 65536) {
        const uint64_t end = std::min<uint64_t>(total, at + 65536);
        @SKIP@
        read.push_back(at);
    }
    return (int)page_keep.size();
}

int main() {
    const uint64_t full = 32ull << 20;   // (32 MiB plus a 2 KB tail page: 8192 full pages + 1)
    std::vector<uint8_t> storage((size_t)(full + 2048), 0);
    const uint64_t total = full + 2048;

    // (a: the tail page was written, nothing else says anything: its page is in the list and kept, and the chunk
    // made only of it is read - with main's total >> 12 the page is out of the list and the chunk is skipped)
    g_flags.clear();
    g_written = { { full, total } };
    g_imported.clear();
    std::vector<uint64_t> read;
    int pages = run_case(total, read);
    bool tail_read = std::find(read.begin(), read.end(), full) != read.end();
    std::printf("a pages %d tail_read %d reads %zu\n", pages, (int)tail_read, read.size());
    if (pages != (int)(total + 4095) / 4096 || !tail_read) { std::printf("FAIL a\n"); return 1; }

    // (b: the tail is clean: the chunk made only of it is still skipped, as the four verdicts always skipped it)
    g_flags.clear();
    g_written.clear();
    g_imported.clear();
    read.clear();
    pages = run_case(total, read);
    tail_read = std::find(read.begin(), read.end(), full) != read.end();
    std::printf("b pages %d tail_read %d reads %zu\n", pages, (int)tail_read, read.size());
    if (pages != (int)(total + 4095) / 4096 || tail_read || !read.empty()) { std::printf("FAIL b\n"); return 1; }

    // (c: a storage that is a multiple of 4 KB: the rounding changes nothing, and a written tail-free storage still
    // skips every clean chunk)
    g_flags.clear();
    g_written.clear();
    g_imported.clear();
    read.clear();
    pages = run_case(full, read);
    std::printf("c pages %d reads %zu\n", pages, read.size());
    if (pages != (int)(full >> 12) || !read.empty()) { std::printf("FAIL c\n"); return 1; }

    // (d: a GPU import covering the tail page keeps it, as it keeps every other page of an import: the query's end is
    // the page-rounded storage end, past total)
    g_flags.clear();
    g_written.clear();
    g_imported = { { 1ull << 36, (1ull << 36) + ((total + 4095) & ~4095ull) } };
    read.clear();
    pages = run_case(total, read);
    tail_read = std::find(read.begin(), read.end(), full) != read.end();
    std::printf("d pages %d tail_read %d reads %zu\n", pages, (int)tail_read, read.size());
    if (pages != (int)(total + 4095) / 4096 || !tail_read) { std::printf("FAIL d\n"); return 1; }

    std::printf("PASS: the page list covers the final partial page: a written tail is read, a clean tail is still "
                "skipped, a multiple of 4 KB is unchanged, an import keeps it\n");
    return 0;
}
"""


def need(cond, why):
    if not cond:
        raise SystemExit("FAIL: " + why)


def build_and_run(cxx, keep_text, skip_text):
    with tempfile.TemporaryDirectory(prefix="zero-tail-") as temp:
        src, exe = Path(temp) / "zero.cpp", Path(temp) / "zero.exe"
        src.write_text(FIXTURE.replace("@KEEP@", keep_text).replace("@SKIP@", skip_text), encoding="utf-8")
        r = subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            return None, r.stdout + r.stderr
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    cxx = p.parse_args().cxx
    tex = (ROOT / "gpu" / "vk" / "vk_texture.cpp").read_text(encoding="utf-8")

    keep = block(tex, "std::vector<uint8_t> page_keep;")
    skip = block(tex, "if (!page_keep.empty()) {")
    need("(total + 4095) >> 12" in keep, "the page list does not round the count up: the final partial page is out of it")
    need("#169 review, Sacrappy" in keep, "the page list does not name the review it answers")
    need("q < page_keep.size() && page_keep[q]" in skip, "the chunk loop's guard is not the one the review named")
    need("memory_written_runs(tex.gpu, total, 0, ever)" in keep, "the written runs' loop does not start at generation 0")
    need("i < ((b + 4095) >> 12) && i < pages" in keep, "the written runs' loop does not bound at the rounded page count")

    rc, out = build_and_run(cxx, keep, skip)
    print(out, end="")
    if rc is None:
        raise SystemExit("FAIL: the rule did not compile")
    if rc:
        raise SystemExit("FAIL: the tail page is not covered: " + out)

    # (the rule, not the stubs, decides: the same fixture with main's total >> 12 must fail - the written tail's page
    # is out of the list, so the chunk made only of it is skipped without being read)
    old = keep.replace("const uint64_t pages = (total + 4095) >> 12;", "const uint64_t pages = total >> 12;")
    need(old != keep, "the page list's count line is not the one the fixture reverts")
    rc, out = build_and_run(cxx, old, skip)
    print(out, end="")
    if rc is None:
        raise SystemExit("FAIL: main's formula did not compile")
    if rc == 0:
        raise SystemExit("FAIL: main's formula passed too: the stubs, not the rule, decided")
    if "FAIL a" not in out:
        raise SystemExit("FAIL: main's formula did not fail the written tail: " + out)
    print("PASS: the all-zero check's page list covers the final partial page (issue 124, Sacrappy's review of PR 169);"
          " main's total >> 12 fails the written tail")


if __name__ == "__main__":
    main()