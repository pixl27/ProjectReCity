#include "child_runner.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

namespace recity::memprobe {

namespace {

constexpr std::size_t kMaxStdout = 1u << 20;
constexpr std::size_t kMaxStderr = 4096;

struct Handle {
    HANDLE h = nullptr;
    ~Handle() { reset(); }
    void reset(HANDLE v = nullptr) {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = v;
    }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

// Lit un tube jusqu'à sa fermeture ; garde au plus `limit` octets mais continue de vider le tube.
void drain(HANDLE pipe, std::string& out, std::size_t limit) {
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
        if (out.size() < limit) out.append(buf, std::min<std::size_t>(n, limit - out.size()));
    }
}

}  // namespace

ChildResult run_child(const std::wstring& command_line, unsigned timeout_s) {
    ChildResult result;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle out_read, out_write, err_read, err_write, job;
    if (!CreatePipe(&out_read.h, &out_write.h, &sa, 0) || !CreatePipe(&err_read.h, &err_write.h, &sa, 0)) return result;
    SetHandleInformation(out_read.h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read.h, HANDLE_FLAG_INHERIT, 0);

    job.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (job.h) SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_write.h;
    si.hStdError = err_write.h;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd(command_line.begin(), command_line.end());
    cmd.push_back(L'\0');

    const auto start = std::chrono::steady_clock::now();
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi))
        return result;
    Handle process, thread;
    process.reset(pi.hProcess);
    thread.reset(pi.hThread);
    if (job.h) AssignProcessToJobObject(job.h, process.h);
    ResumeThread(thread.h);
    result.launched = true;
    // Le parent ferme ses bouts d'écriture : la lecture voit la fin quand l'enfant se termine.
    out_write.reset();
    err_write.reset();

    std::thread out_reader([&] { drain(out_read.h, result.out, kMaxStdout); });
    std::thread err_reader([&] { drain(err_read.h, result.err, kMaxStderr); });
    if (WaitForSingleObject(process.h, timeout_s * 1000u) == WAIT_TIMEOUT) {
        result.timed_out = true;
        if (job.h) TerminateJobObject(job.h, 1);
        else TerminateProcess(process.h, 1);
        WaitForSingleObject(process.h, 5000);
    }
    DWORD code = 0;
    GetExitCodeProcess(process.h, &code);
    result.exit_code = code;
    job.reset();   // tue d'éventuels descendants qui garderaient les tubes ouverts
    out_reader.join();
    err_reader.join();
    result.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}

Verdict verdict_from_exit(const ChildResult& r) noexcept {
    if (!r.launched || r.timed_out) return Verdict::crash;
    switch (r.exit_code) {
    case 0: return Verdict::pass;
    case 1: return Verdict::fail;
    case 2: return Verdict::unsupported;
    case 3: return Verdict::setup_error;
    case 4: return Verdict::skipped_resource;
    default: return Verdict::crash;
    }
}

}  // namespace recity::memprobe
