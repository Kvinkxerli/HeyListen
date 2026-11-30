// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

// The Mods tab's helper process (modmenu_proc.h). Windows: CreateProcessW with a command line quoted element by element (the rules of
// CommandLineToArgvW, so every element comes out as ONE argument), a job object that kills it when the game ends. POSIX: posix_spawn with an argument
// vector, its own process group. (The POSIX half is written the way host/hos_crash_dialog.c starts its helpers; it is not built or run on the
// machine this was written on.)
#include "modmenu_proc.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace modmenu {
namespace {

constexpr size_t kErrKeep = 4096;
constexpr int kPollMs = 15;

std::mutex live_mu;
#ifdef _WIN32
std::vector<HANDLE> live;   // (processes running now)
HANDLE job_handle() {
    static HANDLE job = [] {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (!h) return (HANDLE) nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof info)) return CloseHandle(h), (HANDLE) nullptr;
        return h;
    }();
    return job;
}
std::wstring wide(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(n, 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
/// One argument as CommandLineToArgvW reads it back: in quotes, a quote preceded by backslashes gets them doubled and one more
void quote(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) cmd += L' ';
    cmd += L'"';
    for (size_t i = 0; i < a.size(); i++) {
        size_t slashes = 0;
        while (i < a.size() && a[i] == L'\\') slashes++, i++;
        if (i == a.size()) cmd.append(slashes * 2, L'\\');   // (before the closing quote)
        else if (a[i] == L'"') cmd.append(slashes * 2 + 1, L'\\'), cmd += L'"';
        else cmd.append(slashes, L'\\'), cmd += a[i];
    }
    cmd += L'"';
}
void drain(HANDLE pipe, std::string& into, size_t cap, bool* over) {
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) return;
        char buf[8192];
        DWORD got = 0;
        if (!ReadFile(pipe, buf, std::min<DWORD>(avail, sizeof buf), &got, nullptr) || got == 0) return;
        if (into.size() + got > cap) {
            if (over) *over = true;
            into.append(buf, cap > into.size() ? cap - into.size() : 0);
            return;
        }
        into.append(buf, got);
    }
}
#else
std::vector<pid_t> live;
void drain(int fd, std::string& into, size_t cap, bool* over) {
    for (;;) {
        char buf[8192];
        const ssize_t got = read(fd, buf, sizeof buf);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return;   // (nothing now, or the end)
        if (into.size() + (size_t)got > cap) {
            if (over) *over = true;
            into.append(buf, cap > into.size() ? cap - into.size() : 0);
            return;
        }
        into.append(buf, (size_t)got);
    }
}
#endif
void keep_tail(std::string& s) {
    if (s.size() > kErrKeep) s.erase(0, s.size() - kErrKeep);
}

}  // namespace

#ifdef _WIN32
RunOut run_process(const std::vector<std::string>& argv, const std::string& cwd, size_t max_out, int timeout_ms, const std::atomic<bool>& cancel,
                   ErrCallback on_err, void* user) {
    RunOut r;
    if (argv.empty() || argv[0].empty()) return r.why = "no program", r;
    std::wstring cmd;
    for (const std::string& a : argv) quote(cmd, wide(a));
    const std::wstring prog = wide(argv[0]), dir = wide(cwd);
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr, in_h = INVALID_HANDLE_VALUE;
    auto close = [](HANDLE& h) { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); h = nullptr; };
    if (!CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
        close(out_r), close(out_w), close(err_r), close(err_w);
        return r.why = "no pipe", r;
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);   // (the child gets the write ends only)
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    in_h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_h, si.hStdOutput = out_w, si.hStdError = err_w;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(0);
    // (the program by its full path, not searched for; CREATE_NO_WINDOW: no console window; suspended until it is in the job)
    const BOOL made = CreateProcessW(prog.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                     dir.empty() ? nullptr : dir.c_str(), &si, &pi);
    close(out_w), close(err_w), close(in_h);
    if (!made) {
        close(out_r), close(err_r);
        return r.why = "the program could not be started (error " + std::to_string(GetLastError()) + ")", r;
    }
    if (HANDLE job = job_handle()) AssignProcessToJobObject(job, pi.hProcess);
    {
        std::lock_guard<std::mutex> lk(live_mu);
        live.push_back(pi.hProcess);
    }
    ResumeThread(pi.hThread);
    r.started = true;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    bool over = false, killed = false;
    for (;;) {
        const size_t before = err.size();
        drain(out_r, r.out, max_out, &over);
        drain(err_r, err, SIZE_MAX, nullptr);
        keep_tail(err);
        if (on_err && err.size() != before) on_err(err, user);
        const bool done = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
        if (done) {
            drain(out_r, r.out, max_out, &over);   // (what was written last)
            drain(err_r, err, SIZE_MAX, nullptr);
            keep_tail(err);
            if (on_err) on_err(err, user);
            break;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (!killed && (over || cancel.load(std::memory_order_relaxed) || ms > timeout_ms)) {
            r.too_big = over;
            r.cancelled = !over && cancel.load(std::memory_order_relaxed);
            r.timed_out = !over && !r.cancelled;
            TerminateProcess(pi.hProcess, 1);
            killed = true;
        }
        Sleep(kPollMs);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    r.exit_code = (int)code;
    {
        std::lock_guard<std::mutex> lk(live_mu);
        live.erase(std::remove(live.begin(), live.end(), pi.hProcess), live.end());
    }
    close(out_r), close(err_r);
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    return r;
}
void kill_all() {
    std::lock_guard<std::mutex> lk(live_mu);
    for (HANDLE h : live) TerminateProcess(h, 1);
}
#else
RunOut run_process(const std::vector<std::string>& argv, const std::string& cwd, size_t max_out, int timeout_ms, const std::atomic<bool>& cancel,
                   ErrCallback on_err, void* user) {
    RunOut r;
    if (argv.empty() || argv[0].empty()) return r.why = "no program", r;
    int out_p[2], err_p[2];
    if (pipe2(out_p, O_CLOEXEC) || pipe2(err_p, O_CLOEXEC)) return r.why = "no pipe", r;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_p[1], 2);
#ifdef __GLIBC__
#if __GLIBC__ > 2 || __GLIBC_MINOR__ >= 29
    if (!cwd.empty()) posix_spawn_file_actions_addchdir_np(&fa, cwd.c_str());
#endif
#endif
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setpgroup(&at, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    std::vector<char*> args;
    for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, argv[0].c_str(), &fa, &at, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(out_p[1]), close(err_p[1]);
    if (rc) {
        close(out_p[0]), close(err_p[0]);
        return r.why = "the program could not be started (error " + std::to_string(rc) + ")", r;
    }
    fcntl(out_p[0], F_SETFL, O_NONBLOCK), fcntl(err_p[0], F_SETFL, O_NONBLOCK);
    {
        std::lock_guard<std::mutex> lk(live_mu);
        live.push_back(pid);
    }
    r.started = true;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    bool over = false, killed = false;
    int status = 0;
    for (;;) {
        const size_t before = err.size();
        drain(out_p[0], r.out, max_out, &over);
        drain(err_p[0], err, SIZE_MAX, nullptr);
        keep_tail(err);
        if (on_err && err.size() != before) on_err(err, user);
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) {
            drain(out_p[0], r.out, max_out, &over);
            drain(err_p[0], err, SIZE_MAX, nullptr);
            keep_tail(err);
            if (on_err) on_err(err, user);
            break;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (!killed && (over || cancel.load(std::memory_order_relaxed) || ms > timeout_ms)) {
            r.too_big = over;
            r.cancelled = !over && cancel.load(std::memory_order_relaxed);
            r.timed_out = !over && !r.cancelled;
            kill(-pid, SIGKILL);   // (its group)
            kill(pid, SIGKILL);
            killed = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
    }
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    {
        std::lock_guard<std::mutex> lk(live_mu);
        live.erase(std::remove(live.begin(), live.end(), pid), live.end());
    }
    close(out_p[0]), close(err_p[0]);
    return r;
}
void kill_all() {
    std::lock_guard<std::mutex> lk(live_mu);
    for (pid_t p : live) kill(-p, SIGKILL), kill(p, SIGKILL);
}
#endif

}  // namespace modmenu
