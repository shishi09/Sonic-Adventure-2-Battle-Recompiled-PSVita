// The part of the installer that is this project's own code, for the web page (tools/web): checks the disc,
// reads the game's program from it, draws the bubble's pictures and translates the program to C++. The page
// gives it files that only exist in memory, then runs the compiler and the Vita tools itself.
//   web <fr|en>     /kit (kit.txt), /work/cfg (names.txt, patchpoints.txt), /disc.iso ->
//                   /work/gen, /work/art, /installer.log, /result.txt (sha1=, note=, error=)
#include "installer/engine.h"
#include "installer/lang.h"
#include "installer/process.h"

#include <exception>
#include <fstream>

extern "C" __attribute__((import_module("env"), import_name("progress"))) void hostProgress(int step, float frac, const char* text, size_t size);

namespace installer {

void webProgress(int step, float frac, const std::string& detail) { hostProgress(step, frac, detail.data(), detail.size()); }

// process.h's, as far as the engine needs them here: no other program to run
std::string u8(const fs::path& p) { return p.string(); }
fs::path pathU8(const std::string& s) { return s; }
RunResult run(const fs::path&, const std::vector<std::string>&, const fs::path&, const fs::path&, const std::atomic<bool>&, const std::function<void()>&) { return {}; }
bool parallelFor(size_t n, unsigned, const std::function<bool(size_t)>& fn) {
    for (size_t i = 0; i < n; i++)
        if (!fn(i)) return false;
    return true;
}
unsigned compileJobs() { return 1; }
std::string readText(const fs::path&, size_t) { return {}; }

}  // namespace installer

int main(int argc, char** argv) {
    using namespace installer;
    g_french = argc > 1 && std::string(argv[1]) == "fr";
    Engine e;
    bool ok = false;
    std::string error;
    try {
        ok = e.webPrepare("/kit", "/", "/disc.iso");
        error = e.status().error;
    } catch (const std::exception& x) {
        error = x.what();
    }
    std::ofstream o("/result.txt");
    o << "sha1=" << e.discSha1() << "\nnote=" << e.status().note << "\nerror=" << (ok ? "" : error) << "\n";
    return ok ? 0 : 1;
}
