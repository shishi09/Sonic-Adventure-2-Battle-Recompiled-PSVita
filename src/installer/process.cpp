#include "installer/process.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
extern char** environ;
#endif

namespace installer {

std::string u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path pathU8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

#ifdef _WIN32
namespace {
// One argument as CommandLineToArgvW (and the C runtime) reads it back.
std::wstring quoted(const std::string& arg) {
    const std::wstring a = pathU8(arg).wstring();
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}
HANDLE theJob() {  // everything started ends with the installer, whatever happens to it
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
        return j;
    }();
    return job;
}
}  // namespace

RunResult run(const fs::path& exe, const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log, const std::atomic<bool>& cancel,
              const std::function<void()>& tick) {
    RunResult r;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    const fs::path logPath = cwd / log;
    HANDLE out = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return r.error = "can't write " + u8(logPath), r;
    // only this file's handle is inherited: the many children never hold each other's logs open
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> buf(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &size);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &out, sizeof out, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out;
    si.lpAttributeList = attrs;
    std::wstring cmd = quoted(u8(exe));
    for (const std::string& a : args) cmd += L" " + quoted(a);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr, cwd.c_str(),
                                   &si.StartupInfo, &pi);
    const DWORD e = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(out);
    if (!ok) {
        // 4551: Smart App Control or another application control policy; 1260: a policy; 225, 226: the antivirus
        r.blocked = e == ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION || e == ERROR_ACCESS_DISABLED_BY_POLICY || e == ERROR_VIRUS_INFECTED || e == ERROR_VIRUS_DELETED;
        return r.error = "couldn't start " + u8(exe.filename()) + " (error " + std::to_string(e) + ")", r;
    }
    r.started = true;
    AssignProcessToJobObject(theJob(), pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    while (WaitForSingleObject(pi.hProcess, 60) == WAIT_TIMEOUT) {
        if (tick) tick();
        if (cancel) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            r.cancelled = true;
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    r.code = int(code);
    return r;
}

unsigned compileJobs() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    const uint64_t byMemory = std::max<uint64_t>({1, ms.ullAvailPhys / (350ull << 20), ms.ullTotalPhys / (2048ull << 20)});
    return unsigned(std::min<uint64_t>({std::max(1u, std::thread::hardware_concurrency()), byMemory, 32}));
}

void openUrl(const std::string& url) { ShellExecuteW(nullptr, L"open", pathU8(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

#else  // macOS, Linux

RunResult run(const fs::path& exe, const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log, const std::atomic<bool>& cancel,
              const std::function<void()>& tick) {
    RunResult r;
    const std::string exeS = exe.string(), cwdS = cwd.string(), logS = (cwd / log).string();
    std::vector<char*> argv{const_cast<char*>(exeS.c_str())};
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    // fork + exec: the folder and the priority are the child's own
    int pipeFd[2];
    if (pipe(pipeFd) != 0) return r.error = "no more pipes", r;
    fcntl(pipeFd[1], F_SETFD, FD_CLOEXEC);
    fcntl(pipeFd[0], F_SETFD, FD_CLOEXEC);
    const pid_t pid = fork();
    if (pid == 0) {
        const int out = open(logS.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644), in = open("/dev/null", O_RDONLY);
        if (out >= 0) dup2(out, 1), dup2(out, 2);
        if (in >= 0) dup2(in, 0);
        for (int fd = 3; fd < 256; fd++)
            if (fd != pipeFd[1]) close(fd);
        setpriority(PRIO_PROCESS, 0, 8);
        if (chdir(cwdS.c_str()) == 0) execv(exeS.c_str(), argv.data());
        const int e = errno;
        (void)!write(pipeFd[1], &e, sizeof e);
        _exit(127);
    }
    close(pipeFd[1]);
    if (pid < 0) return close(pipeFd[0]), r.error = "couldn't start " + u8(exe.filename()), r;
    int e = 0;
    const bool failed = read(pipeFd[0], &e, sizeof e) == ssize_t(sizeof e);
    close(pipeFd[0]);
    if (failed) {
        waitpid(pid, nullptr, 0);
        return r.error = "couldn't start " + u8(exe.filename()) + " (" + std::string(strerror(e)) + ")", r;
    }
    r.started = true;
    int status = 0;
    for (int wait = 2;; wait = std::min(wait * 2, 50)) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) break;
        if (tick) tick();
        if (cancel) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            r.cancelled = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(wait));
    }
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return r;
}

unsigned compileJobs() {
    uint64_t total = 0;
#ifdef __APPLE__
    size_t n = sizeof total;
    sysctlbyname("hw.memsize", &total, &n, nullptr, 0);
#else
    total = uint64_t(sysconf(_SC_PHYS_PAGES)) * uint64_t(sysconf(_SC_PAGE_SIZE));
#endif
    const uint64_t byMemory = std::max<uint64_t>(1, total / (1024ull << 20));
    return unsigned(std::min<uint64_t>({std::max(1u, std::thread::hardware_concurrency()), byMemory, 32}));
}

void openUrl(const std::string& url) {
#ifdef __APPLE__
    const char* tool = "/usr/bin/open";
#else
    const char* tool = "xdg-open";
#endif
    char* argv[] = {const_cast<char*>(tool), const_cast<char*>(url.c_str()), nullptr};
    pid_t pid;
    if (posix_spawnp(&pid, tool, nullptr, nullptr, argv, environ) == 0) std::thread([pid] { waitpid(pid, nullptr, 0); }).detach();
}
#endif

bool parallelFor(size_t n, unsigned jobs, const std::function<bool(size_t)>& fn) {
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (unsigned k = 0; k < std::max(1u, std::min<unsigned>(jobs, unsigned(n))); k++)
        threads.emplace_back([&] {
            for (size_t i; ok && (i = next++) < n;)
                if (!fn(i)) ok = false;
        });
    for (std::thread& t : threads) t.join();
    return ok;
}

std::string readText(const fs::path& p, size_t maxLines) {
    std::ifstream f(p);
    std::string out;
    size_t n = 0;
    for (std::string l; n < maxLines && std::getline(f, l); n++) out += l + "\n";
    return out;
}

}  // namespace installer
