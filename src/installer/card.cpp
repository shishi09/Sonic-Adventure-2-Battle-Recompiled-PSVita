#include "installer/card.h"

#include "installer/lang.h"
#include "installer/process.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace installer {

namespace {

constexpr size_t kChunk = 1 << 20;

// A file read or written without the system's cache in between: what is read back really comes from
// the card. Buffers are page aligned, reads and writes are whole chunks except the last.
struct Buffer {
    uint8_t* p;
    Buffer() : p(static_cast<uint8_t*>(::operator new(kChunk, std::align_val_t(4096)))) {}
    ~Buffer() { ::operator delete(p, std::align_val_t(4096)); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
};

class RawFile {
public:
    ~RawFile() { close(); }
#ifdef _WIN32
    bool openRead(const fs::path& p) {
        m_h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        return m_h != INVALID_HANDLE_VALUE;
    }
    bool openWrite(const fs::path& p) {
        m_h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return m_h != INVALID_HANDLE_VALUE;
    }
    long read(uint8_t* b) {
        DWORD n = 0;
        return ReadFile(m_h, b, DWORD(kChunk), &n, nullptr) ? long(n) : -1;
    }
    bool write(const uint8_t* b, size_t n) {
        DWORD w = 0;
        return WriteFile(m_h, b, DWORD(n), &w, nullptr) && w == n;
    }
    bool sync() { return FlushFileBuffers(m_h) != 0; }
    void close() {
        if (m_h != INVALID_HANDLE_VALUE) CloseHandle(m_h);
        m_h = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE m_h = INVALID_HANDLE_VALUE;
#else
    bool openRead(const fs::path& p) {
        m_fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (m_fd < 0) return false;
#ifdef __APPLE__
        fcntl(m_fd, F_NOCACHE, 1);
#else
        posix_fadvise(m_fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
        return true;
    }
    bool openWrite(const fs::path& p) {
        m_fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#ifdef __APPLE__
        if (m_fd >= 0) fcntl(m_fd, F_NOCACHE, 1);  // (nothing left in memory that a later read could find)
#endif
        return m_fd >= 0;
    }
    long read(uint8_t* b) {
        size_t n = 0;
        while (n < kChunk) {
            const ssize_t r = ::read(m_fd, b + n, kChunk - n);
            if (r < 0) return -1;
            if (r == 0) break;
            n += size_t(r);
        }
        return long(n);
    }
    bool write(const uint8_t* b, size_t n) {
        while (n) {
            const ssize_t w = ::write(m_fd, b, n);
            if (w <= 0) return false;
            b += w, n -= size_t(w);
        }
        return true;
    }
    bool sync() {
#ifdef __APPLE__
        if (fcntl(m_fd, F_FULLFSYNC) == 0) return true;
#endif
        return fsync(m_fd) == 0;
    }
    void close() {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = -1;
    }

private:
    int m_fd = -1;
#endif
};

std::vector<fs::path> volumes() {
    std::vector<fs::path> out;
    std::error_code ec;
#ifdef _WIN32
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(mask >> i & 1)) continue;
        const wchar_t root[] = {wchar_t(L'A' + i), L':', L'\\', 0};
        const UINT type = GetDriveTypeW(root);
        if (type == DRIVE_REMOVABLE || type == DRIVE_FIXED) out.push_back(root);
    }
#elif defined(__APPLE__)
    for (const auto& e : fs::directory_iterator("/Volumes", ec))
        if (!e.is_symlink(ec)) out.push_back(e.path());
#else
    std::ifstream f("/proc/mounts");
    for (std::string dev, dir, rest; f >> dev >> dir && std::getline(f, rest);) {
        if (!dev.starts_with("/dev/")) continue;
        std::string d;  // spaces and the like are written \040
        for (size_t i = 0; i < dir.size(); i++)
            if (dir[i] == '\\' && i + 3 < dir.size()) d += char(std::stoi(dir.substr(i + 1, 3), nullptr, 8)), i += 3;
            else d += dir[i];
        if (d.starts_with("/media/") || d.starts_with("/run/media/") || d.starts_with("/mnt")) out.push_back(d);
    }
#endif
    return out;
}

struct Job {
    fs::path src, dst;
    uint64_t size = 0;
};

}  // namespace

bool isVitaCard(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_directory(root / "app", ec)) return false;
    for (const char* d : {"appmeta", "license", "VitaShell", "user", "patch", "tai"})
        if (fs::is_directory(root / d, ec)) return true;
    return false;
}

Card describeCard(const fs::path& root) {
    Card c;
    std::error_code ec;
    c.root = root;
    c.name = u8(root.filename());
    if (c.name.empty()) c.name = u8(root);
    const fs::space_info s = fs::space(root, ec);
    c.free = ec ? 0 : s.available;
    c.hasGame = fs::exists(root / "data" / "sa2b" / "modules_play", ec);
    return c;
}

CardWatcher::~CardWatcher() { stop(); }
void CardWatcher::start() {
    if (m_thread.joinable()) return;
    m_stop = false;
    m_thread = std::thread([this] {
        while (!m_stop) {
            std::vector<Card> found;
            for (const fs::path& v : volumes())
                if (isVitaCard(v)) found.push_back(describeCard(v));
            {
                std::lock_guard g(m_lock);
                m_cards = std::move(found);
            }
            for (int i = 0; i < 10 && !m_stop; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}
void CardWatcher::stop() {
    m_stop = true;
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard g(m_lock);
    m_cards.clear();
}
std::vector<Card> CardWatcher::cards() const {
    std::lock_guard g(m_lock);
    return m_cards;
}

Copier::~Copier() {
    cancel();
    if (m_thread.joinable()) m_thread.join();
}

void Copier::start(const fs::path& ready, const fs::path& iso, const fs::path& root) {
    if (m_running) return;
    if (m_thread.joinable()) m_thread.join();
    m_ready = ready, m_iso = iso, m_root = root;
    {
        std::lock_guard g(m_lock);
        m_status = {};
        m_status.running = true;
        m_total = 1, m_done = 0;
    }
    m_cancel = false, m_running = true;
    m_t0 = std::chrono::steady_clock::now();
    m_thread = std::thread([this] { run(); });
}

Copier::Status Copier::status() const {
    std::lock_guard g(m_lock);
    Status s = m_status;
    if (s.running) {
        s.elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - m_t0).count();
        s.frac = std::min(1.f, float(double(m_done) / double(std::max<uint64_t>(1, m_total))));
        if (s.frac > 0.03f && s.elapsed > 5) s.eta = s.elapsed * (1 - s.frac) / s.frac;
    }
    return s;
}

bool Copier::fail(const std::string& why) {
    std::lock_guard g(m_lock);
    if (m_cancel) m_status.cancelled = true;
    else if (!m_status.failed) m_status.failed = true, m_status.error = why;
    return false;
}

void Copier::run() {
    const char* lost = tr("La carte ne répond plus. Vérifiez le câble et que VitaShell est toujours en mode USB, puis réessayez.",
                          "The card stopped answering. Check the cable, and that VitaShell is still in USB mode, then try again.");
    auto work = [&]() -> bool {
        std::error_code ec;
        std::vector<Job> jobs;
        for (const auto& e : fs::directory_iterator(m_ready / "modules_play", ec))
            if (e.path().extension() == ".suprx") jobs.push_back({e.path(), m_root / "data" / "sa2b" / "modules_play" / e.path().filename()});
        std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.src < b.src; });
        if (jobs.empty()) return fail(tr("Le jeu préparé est introuvable : refaites la préparation.", "The prepared game is missing: prepare it again."));
        jobs.push_back({m_ready / "sa2b_vita_play.vpk", m_root / "downloads" / "sa2b_vita_play.vpk"});
        jobs.push_back({m_iso, m_root / "data" / "sa2b" / "sa2b_usa.iso"});
        uint64_t total = 0, need = 0;
        for (Job& j : jobs) {
            j.size = fs::file_size(j.src, ec);
            if (ec) return fail(std::string(tr("Fichier introuvable : ", "File not found: ")) + u8(j.src.filename()));
            total += 2 * j.size;
            std::error_code none;
            if (fs::file_size(j.dst, none) != j.size || none) need += j.size;
        }
        {
            std::lock_guard g(m_lock);
            m_total = total;
        }
        for (const fs::path& d : {m_root / "downloads", m_root / "data" / "sa2b" / "modules_play", m_root / "data" / "sa2b" / "saves"}) {
            fs::create_directories(d, ec);
            if (ec) return fail(std::string(tr("Impossible d'écrire sur la carte : ", "Can't write to the card: ")) + ec.message() + ".");
        }
        for (const Job& j : jobs) {  // what a copy cut short (cable pulled) left there: it would take the room of the new one
            std::error_code none;
            fs::remove(fs::path(j.dst) += ".part", none);
            fs::remove(j.dst.parent_path() / ("._" + u8(j.dst.filename()) + ".part"), none);
        }
        const fs::space_info sp = fs::space(m_root, ec);
        if (!ec && sp.available < need + (64ull << 20))
            return fail(std::string(tr("Pas assez de place : il faut ", "Not enough room: ")) + std::to_string((need >> 20) + 64) + tr(" Mo, il reste ", " MB are needed, there are ") +
                        std::to_string(sp.available >> 20) + tr(" Mo.", " MB left."));
        Buffer a, b;
        auto advance = [&](uint64_t n) {
            std::lock_guard g(m_lock);
            m_done += n;
        };
        // 1: identical, 0: different, -1: can't read, -2: cancelled
        auto same = [&](const Job& j, bool count) {
            RawFile s, d;
            if (!s.openRead(j.src) || !d.openRead(j.dst)) return -1;
            for (uint64_t at = 0;;) {
                if (m_cancel) return -2;
                const long n = s.read(a.p), m = d.read(b.p);
                if (n < 0 || m < 0) return -1;
                if (n != m || std::memcmp(a.p, b.p, size_t(n)) != 0) return 0;
                at += uint64_t(n);
                if (count) advance(uint64_t(n));
                if (size_t(n) < kChunk) return at == j.size ? 1 : 0;
            }
        };
        for (const Job& j : jobs) {
            const std::string name = u8(j.dst.filename());
            auto say = [&](const char* what) {
                std::lock_guard g(m_lock);
                m_status.detail = std::string(what) + name;
            };
            uint64_t start;
            {
                std::lock_guard g(m_lock);
                start = m_done;
            }
            std::error_code none;
            if (fs::file_size(j.dst, none) == j.size && !none) {
                say(tr("déjà sur la carte ? ", "already on the card? "));
                const int r = same(j, true);
                if (r == -2) return fail("cancelled");
                std::lock_guard g(m_lock);
                m_done = start + (r == 1 ? 2 * j.size : 0);
                if (r == 1) {
                    m_status.already++;
                    continue;
                }
            }
            const fs::path part = fs::path(j.dst) += ".part";
            // a damaged copy of this very file, and no room for both: the new one takes its place
            if (const fs::space_info left = fs::space(m_root, none); !none && left.available < j.size + (1u << 20) && fs::exists(j.dst, none)) fs::remove(j.dst, none);
            for (int attempt = 0;; attempt++) {
                {
                    std::lock_guard g(m_lock);
                    m_done = start;
                }
                say(tr("copie de ", "copying "));
                bool written = false;
                {
                    RawFile s, d;
                    if (!s.openRead(j.src)) return fail(std::string(tr("Fichier introuvable : ", "File not found: ")) + u8(j.src.filename()));
                    if (!d.openWrite(part)) return fail(lost);
                    for (;;) {
                        if (m_cancel) break;
                        const long n = s.read(a.p);
                        if (n < 0 || (n && !d.write(a.p, size_t(n)))) break;
                        advance(uint64_t(n));
                        if (size_t(n) < kChunk) {
                            written = d.sync();
                            break;
                        }
                    }
                }
                if (m_cancel || !written) {
                    fs::remove(part, none);
                    return fail(lost);
                }
                fs::rename(part, j.dst, ec);
                if (ec) return fail(lost);
#ifdef __APPLE__
                fs::remove(j.dst.parent_path() / ("._" + name), none);  // (what macOS adds on such cards)
                fs::remove(j.dst.parent_path() / ("._" + name + ".part"), none);
#endif
                say(tr("vérification de ", "checking "));
                const int r = same(j, true);
                if (r == 1) break;
                if (r == -2) return fail("cancelled");
                if (r == -1) return fail(lost);
                if (attempt == 1)
                    return fail(name + tr(" : le fichier relu sur la carte est différent. La carte est peut-être abîmée.",
                                          ": what was read back from the card is different. The card may be damaged."));
            }
            std::lock_guard g(m_lock);
            m_status.files++;
        }
        return true;
    };
    bool ok = false;
    try {
        ok = work();
    } catch (const std::exception& e) {
        fail(e.what());
    }
    std::lock_guard g(m_lock);
    m_status.elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - m_t0).count();
    m_status.running = false, m_status.done = ok;
    if (ok) m_status.frac = 1;
    m_running = false;
}

bool ejectCard(const fs::path& root) {
#ifdef _WIN32
    const std::wstring dev = L"\\\\.\\" + root.root_name().wstring();
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    bool ok = false;
    for (int i = 0; i < 20 && !ok; i++) {
        ok = DeviceIoControl(h, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &n, nullptr);
        if (!ok) Sleep(150);
    }
    ok = ok && DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &n, nullptr);
    if (ok) DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &n, nullptr);
    CloseHandle(h);
    return ok;
#else
    const std::atomic<bool> never{false};
    const fs::path tmp = fs::temp_directory_path();
#ifdef __APPLE__
    const RunResult r = run("/usr/sbin/diskutil", {"eject", u8(root)}, tmp, "sa2b_eject.log", never);
#else
    std::string dev;
    std::ifstream f("/proc/mounts");
    for (std::string d, m, rest; f >> d >> m && std::getline(f, rest);)
        if (m == u8(root)) dev = d;
    ::sync();
    const RunResult r = run("/usr/bin/udisksctl", {"unmount", "-b", dev}, tmp, "sa2b_eject.log", never);
#endif
    return r.started && r.code == 0;
#endif
}

}  // namespace installer
