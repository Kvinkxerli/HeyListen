// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// gpu/vk/modmenu_proc.cpp: a helper process through an argument list, the output cap, the time limit, the cancel, stderr's lines.
// Usage: modmenu_proc_test <python>
#include "../gpu/vk/modmenu_proc.h"
#include <chrono>
#include <cstdio>
#include <thread>

using namespace modmenu;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static std::string last_err;
static void on_err(const std::string& t, void*) { last_err = t; }

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string py = argv[1];
    std::atomic<bool> no{false};
    // each element is ONE argument, whatever it holds
    {
        const std::vector<std::string> odd = {"plain", "with space", "q\"uote", "back\\slash\\", "trail\\\\", "--game=C:\\My Game\\", "-x; echo hi & dir", "", "%PATH%", "caf\xC3\xA9"};
        std::vector<std::string> v = {py, "-I", "-B", "-c", "import sys,json;sys.stdout.buffer.write(json.dumps(sys.argv[1:]).encode())"};
        v.insert(v.end(), odd.begin(), odd.end());
        RunOut r = run_process(v, ".", 1 << 20, 20000, no);
        CHECK(r.started && r.exit_code == 0);
        // (the accented one is compared apart: json.dumps writes it as \u00e9)
        CHECK(r.out.find("[\"plain\", \"with space\", \"q\\\"uote\", \"back\\\\slash\\\\\", \"trail\\\\\\\\\", \"--game=C:\\\\My Game\\\\\", \"-x; echo hi & dir\", \"\", \"%PATH%\", \"caf\\u00e9\"]") == 0);
    }
    // the output cap
    {
        RunOut r = run_process({py, "-I", "-B", "-c", "import sys\nwhile True: sys.stdout.write('x'*65536); sys.stdout.flush()"}, ".", 100000, 20000, no);
        CHECK(r.started && r.too_big && r.out.size() <= 100000);
    }
    // the time limit
    {
        const auto t0 = std::chrono::steady_clock::now();
        RunOut r = run_process({py, "-I", "-B", "-c", "import time; time.sleep(30)"}, ".", 1000, 600, no);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(r.started && r.timed_out && ms < 5000);
    }
    // cancel, from another thread
    {
        std::atomic<bool> stop{false};
        std::thread t([&] { std::this_thread::sleep_for(std::chrono::milliseconds(400)); stop = true; });
        const auto t0 = std::chrono::steady_clock::now();
        RunOut r = run_process({py, "-I", "-B", "-c", "import time; time.sleep(30)"}, ".", 1000, 60000, stop);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        t.join();
        CHECK(r.cancelled && !r.timed_out && ms < 5000);
    }
    // stderr's lines arrive while it runs; the exit code
    {
        last_err.clear();
        RunOut r = run_process({py, "-I", "-B", "-c", "import sys,time\nsys.stderr.write('stage download\\nprogress 5 10\\n'); sys.stderr.flush(); time.sleep(0.2); print('{}'); sys.exit(3)"}, ".", 1000, 20000, no, on_err);
        CHECK(r.exit_code == 3 && r.out.find("{}") == 0 && last_err.find("progress 5 10") != std::string::npos);
    }
    // a program that is not there
    {
        RunOut r = run_process({"C:\\no\\such\\python.exe", "x"}, ".", 1000, 1000, no);
        CHECK(!r.started && !r.why.empty());
    }
    // kill_all ends a running helper
    {
        std::thread t([] { std::this_thread::sleep_for(std::chrono::milliseconds(400)); kill_all(); });
        const auto t0 = std::chrono::steady_clock::now();
        RunOut r = run_process({py, "-I", "-B", "-c", "import time; time.sleep(30)"}, ".", 1000, 60000, no);
        t.join();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(r.started && ms < 5000);
    }
    printf(failures ? "%d FAILED\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
