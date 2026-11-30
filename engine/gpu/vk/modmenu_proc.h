// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* The Mods tab's helper process: the mod manager's core is started from a worker thread (never a game or render thread), with an argument LIST (no
   shell, no command string: modmenu_core.h builds the list; each element reaches the program as ONE argument), the working folder fixed, stdin
   closed, stdout read through a pipe with a size cap and a time limit, stderr read for the progress lines. The process is killed on cancel, on the
   time limit, on an answer over the cap, and when the game closes (Windows: a job object that kills its processes when the game's process ends, a crash
   too; Linux: modmenu_kill_all at exit and the process group). */
#pragma once

#include <atomic>
#include <string>
#include <vector>

namespace modmenu {

struct RunOut {
    bool started = false, timed_out = false, cancelled = false, too_big = false;
    int exit_code = -1;
    std::string out;   // (stdout, at most max_out bytes)
    std::string why;   // (when it did not start: one line)
};
/// Called from the polling thread with the text of stderr read so far (its last 4 KB) each time some arrives
using ErrCallback = void (*)(const std::string& tail, void* user);

/// Starts argv[0] with argv, in cwd, and waits for it, polling every few ms: stdout into RunOut::out (more than max_out bytes: killed, too_big), the
/// process killed when `cancel` becomes true (cancelled) or after timeout_ms (timed_out). Never blocks longer than that. Safe from any thread but a
/// render or game thread
RunOut run_process(const std::vector<std::string>& argv, const std::string& cwd, size_t max_out, int timeout_ms, const std::atomic<bool>& cancel,
                   ErrCallback on_err = nullptr, void* user = nullptr);
/// Every helper that runs, killed (the game is closing)
void kill_all();

}  // namespace modmenu
