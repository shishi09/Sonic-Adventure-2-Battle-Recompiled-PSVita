// Running the bundled tools (compiler, linker, Vita packers) the same way on Windows, macOS and Linux.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace installer {

namespace fs = std::filesystem;

// Paths as UTF-8 text and back.
std::string u8(const fs::path& p);
fs::path pathU8(const std::string& s);

struct RunResult {
    bool started = false;
    bool blocked = false;  // the system's protection refused it (Windows: Smart App Control, antivirus, company rules)
    bool cancelled = false;
    int code = -1;
    std::string error;  // why it did not start
};
// Runs a program to its end in `cwd`, its output going to the file `log` (relative to cwd); stops it when `cancel`
// becomes true. Low priority: the computer stays usable. Children never outlive the installer.
RunResult run(const fs::path& exe, const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log, const std::atomic<bool>& cancel,
              const std::function<void()>& tick = {});

// Calls fn(i) for i in [0, n) on `jobs` threads, in order; stops handing out work once one returns false.
bool parallelFor(size_t n, unsigned jobs, const std::function<bool(size_t)>& fn);

// How many compilers fit at once (threads and memory: one takes up to ~350 MB).
unsigned compileJobs();

std::string readText(const fs::path& p, size_t maxLines);
void openUrl(const std::string& url);

}  // namespace installer
