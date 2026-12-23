// The installer without its window (tests, and people who prefer a terminal):
//   sa2b_installer_cli <kit> <disc image> [<work folder>]
#include "installer/engine.h"
#include "installer/process.h"

#include <cstdio>
#include <thread>

int main(int argc, char** argv) {
    using namespace installer;
    if (argc < 3) return std::puts("usage: sa2b_installer_cli <kit> <disc image> [<work folder>]"), 2;
    Engine e;
    e.start(fs::absolute(argv[1]), fs::absolute(argc > 3 ? argv[3] : "sa2b_vita"), fs::absolute(argv[2]));
    int step = -1;
    while (e.running()) {
        const Engine::Status s = e.status();
        if (s.step != step) step = s.step, std::printf("%6.1f s  %s\n", s.elapsed, Engine::stepName(step)), std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const Engine::Status s = e.status();
    if (!s.done) return std::printf("%s\n", s.cancelled ? "cancelled" : s.error.c_str()), 1;
    std::printf("%6.1f s  done, %d of %d files identical to the tested build\n", s.elapsed, s.same, s.checked);
    return 0;
}
