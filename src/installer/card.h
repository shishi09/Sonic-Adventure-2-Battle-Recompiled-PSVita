// The PS Vita's memory card, seen by the computer through VitaShell's USB mode: finds it, copies the
// game to the right places, reads everything back from the card, ejects it. Also copies to a plain
// folder, laid out like the card (for people who use FTP or a card reader).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace installer {

struct Card {
    std::filesystem::path root;
    std::string name;
    uint64_t free = 0;
    bool hasGame = false;  // a version of the game is there already (it is replaced; saves are kept)
    bool operator==(const Card& o) const { return root == o.root; }
};

// Is it the root of a Vita's ux0: ?
bool isVitaCard(const std::filesystem::path& root);
Card describeCard(const std::filesystem::path& root);

// Looks for cards every second, on its own thread (a slow or dead drive never blocks the window).
class CardWatcher {
public:
    ~CardWatcher();
    void start();
    void stop();
    std::vector<Card> cards() const;

private:
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    mutable std::mutex m_lock;
    std::vector<Card> m_cards;
};

class Copier {
public:
    struct Status {
        bool running = false, done = false, failed = false, cancelled = false;
        float frac = 0, elapsed = 0, eta = -1;
        std::string detail, error;
        int files = 0, already = 0;  // copied; already there and identical
    };
    ~Copier();
    // `ready`: the engine's result folder; `iso`: the disc image; `root`: the card or the folder.
    void start(const std::filesystem::path& ready, const std::filesystem::path& iso, const std::filesystem::path& root);
    void cancel() { m_cancel = true; }
    bool running() const { return m_running; }
    Status status() const;

private:
    void run();
    bool fail(const std::string& why);

    std::filesystem::path m_ready, m_iso, m_root;
    std::thread m_thread;
    std::atomic<bool> m_running{false}, m_cancel{false};
    mutable std::mutex m_lock;
    Status m_status;
    uint64_t m_total = 1, m_done = 0;
    std::chrono::steady_clock::time_point m_t0;
};

// Ejects the card; false when the system refuses (a file is open on it...).
bool ejectCard(const std::filesystem::path& root);

}  // namespace installer
