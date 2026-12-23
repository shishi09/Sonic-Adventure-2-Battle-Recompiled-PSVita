// Makes the PS Vita game from the player's own disc, without a command line: what docs/VITA.md does by
// hand. Nothing of the game ships with the installer. Its "kit" folder holds the tools (clang, the
// linker, the Vita packers), this project's own code already compiled for the Vita, and the open source
// libraries it links with; the game's code is translated and compiled here, from the disc.
//
//   1. Disc       .rvz/.gcz/... turned into a plain .iso; the image's SHA-1 against the known dump
//   2. Program    main.dol and the 95 code modules read from it, the bubble's pictures made
//   3. Translate  PowerPC -> C++ (src/recompiler, in this program)
//   4. Compile    that C++ for the Vita, one clang per processor thread
//   5. Modules    94 .suprx (levels, bosses, menus...)
//   6. Package    eboot.bin and the .vpk
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace installer {

class Engine {
public:
    enum Step { DiscStep, Program, Translate, Compile, Modules, Package, kSteps };
    static const char* stepName(int s);

    struct Status {
        bool running = false, done = false, failed = false, cancelled = false;
        int step = DiscStep;
        float stepFrac = 0, overall = 0;
        std::string detail, error, note;
        float elapsed = 0, eta = -1;  // seconds; eta -1: not known yet
        int same = 0, checked = 0;    // files identical to the tested build's
    };

    ~Engine();
    void start(const std::filesystem::path& kit, const std::filesystem::path& data, const std::filesystem::path& disc);
    void cancel() { m_cancel = true; }
    bool running() const { return m_running; }
    Status status() const;

    // The result, in <data>/ready: sa2b_vita_play.vpk, modules_play/*.suprx, and what they were made from.
    struct Ready {
        bool ok = false;
        std::string version, disc;       // the game version; the disc image to copy (a plain .iso)
    };
    static Ready ready(const std::filesystem::path& data);
    static std::string kitVersion(const std::filesystem::path& kit);
#ifdef __wasi__
    // The browser version (web.cpp, tools/web): steps 1 to 3 only, on this thread; the page runs the tools.
    bool webPrepare(const std::filesystem::path& kit, const std::filesystem::path& data, const std::filesystem::path& disc);
    std::string discSha1() const { return m_discSha1; }
#endif

private:
    void run();
    bool checkTools();
    bool prepareDisc();
    bool program();
    bool translate();
    bool compile();
    bool modules();
    bool package();
    bool tool(const char* name, std::vector<std::string> args, const std::string& log);
    bool pad(const std::string& elf, long minGap, long extra, const char* symbol, const std::string& obj, bool& needed);
    void check(const std::string& name, const std::filesystem::path& file);
    void set(int step, float frac, const std::string& detail);
    bool fail(const std::string& why);
    void log(const std::string& line);

    std::filesystem::path m_kit, m_tools, m_data, m_work, m_source, m_iso;
    std::string m_discSha1;
    bool m_converted = false;
    std::vector<uint8_t> m_dol;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> m_rels;
    std::vector<std::pair<std::string, std::string>> m_expected;
    std::thread m_thread;
    std::atomic<bool> m_running{false}, m_cancel{false};
    mutable std::mutex m_lock, m_logLock;
    Status m_status;
    std::chrono::steady_clock::time_point m_t0;
};

}  // namespace installer
