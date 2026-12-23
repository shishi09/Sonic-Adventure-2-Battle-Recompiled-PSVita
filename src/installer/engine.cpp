#include "installer/engine.h"

#include "installer/art.h"
#include "installer/lang.h"
#include "installer/process.h"
#include "launcher/disc.h"
#include "launcher/sha1.h"
#include "recompiler/build.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

namespace installer {

#ifdef __wasi__
void webProgress(int step, float frac, const std::string& detail);  // web.cpp
#endif

using launcher::Bytes;
using launcher::Disc;
using launcher::Sha1;

namespace {

#ifdef _WIN32
constexpr const char* kExe = ".exe";
#else
constexpr const char* kExe = "";
#endif
constexpr const char* kGameId = "GSNE8P";
// Redump's dump of Sonic Adventure 2: Battle (USA), and its program as extracted (docs/SETUP.md): an
// image that is not a 1:1 copy still has the same program, and is accepted on this.
constexpr const char* kDiscSha1 = "f8cc51128df2a3b0da9d6f3a234c895a4cd7dc22";
constexpr const char* kProgramSha1 = "e23d2e3b41d2b051b3360fb1b55f9af6a96d6c37";
constexpr uint64_t kDiscSize = 1459978240;
constexpr float kWeight[Engine::kSteps] = {0.06f, 0.02f, 0.10f, 0.72f, 0.08f, 0.02f};
constexpr const char* kVpk = "sa2b_vita_play.vpk";

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
bool isRel(const Bytes& h) {
    if (h.size() < 0x40) return false;
    const uint32_t id = be32(&h[0]), next = be32(&h[4]), prev = be32(&h[8]), nsec = be32(&h[12]), off = be32(&h[16]), ver = be32(&h[28]);
    return id > 0 && id < 0x1000 && next == 0 && prev == 0 && nsec > 1 && nsec < 64 && (off == 0x40 || off == 0x48 || off == 0x4C) && ver >= 1 && ver <= 3;
}
std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}
std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
bool writeFile(const fs::path& p, const std::string& s) {
    std::ofstream o(p, std::ios::binary);
    o.write(s.data(), std::streamsize(s.size()));
    return bool(o);
}
std::string mb(uint64_t n) { return std::to_string(n >> 20) + tr(" Mo", " MB"); }

// "key=value" lines.
std::map<std::string, std::string> readKeys(const fs::path& p) {
    std::map<std::string, std::string> m;
    std::ifstream f(p);
    for (std::string l; std::getline(f, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (const size_t eq = l.find('='); eq != std::string::npos) m[l.substr(0, eq)] = l.substr(eq + 1);
    }
    return m;
}
// An arguments file of the kit: one or more per line, # comments; "@NAME" alone is replaced by a list.
std::vector<std::string> arguments(const fs::path& p, const std::map<std::string, std::vector<std::string>>& lists) {
    std::vector<std::string> out;
    std::ifstream f(p);
    for (std::string l; std::getline(f, l);) {
        if (const size_t h = l.find('#'); h != std::string::npos) l.resize(h);
        std::istringstream words(l);
        for (std::string w; words >> w;) {
            if (auto it = lists.find(w); it != lists.end()) out.insert(out.end(), it->second.begin(), it->second.end());
            else out.push_back(w);
        }
    }
    return out;
}
// SHA-1 of what the console loads from a .velf: its program headers and their segments. The rest (the
// table of names) is in an order of its own on each system, and changes nothing.
std::string velfSha1(const fs::path& p) {
    const std::string b = readFile(p);
    auto u32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= b.size()) std::memcpy(&v, &b[o], 4); return v; };
    const size_t ph = u32(28), n = u32(44) & 0xFFFF;
    Sha1 h;
    for (size_t i = 0; i < n && ph + 32 * (i + 1) <= b.size(); i++) {
        const size_t at = u32(ph + 32 * i + 4), size = u32(ph + 32 * i + 16);
        if (at > b.size() || size > b.size() - at) return {};
        h.add(b.data() + ph + 32 * i, 32);
        h.add(b.data() + at, size);
    }
    return h.hex();
}
// Bytes between the end of the code segment and the start of the data segment, or -1.
long segmentGap(const fs::path& elf) {
    const std::string b = readFile(elf);
    if (b.size() < 52 || b.compare(0, 4, "\x7F" "ELF") != 0) return -1;
    auto u32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= b.size()) std::memcpy(&v, &b[o], 4); return v; };
    auto u16 = [&](size_t o) { uint16_t v = 0; if (o + 2 <= b.size()) std::memcpy(&v, &b[o], 2); return v; };
    const uint32_t ph = u32(28), n = u16(44), size = u16(42);
    std::vector<std::pair<uint32_t, uint32_t>> loads;
    for (uint32_t i = 0; i < n; i++)
        if (const size_t p = ph + size_t(i) * size; u32(p) == 1) loads.push_back({u32(p + 8), u32(p + 20)});
    return loads.size() < 2 ? -1 : long(loads[1].first) - long(loads[0].first + loads[0].second);
}

}  // namespace

const char* Engine::stepName(int s) {
    switch (s) {
    case DiscStep: return tr("Vérifier votre disque", "Checking your disc");
    case Program: return tr("Lire le programme du jeu", "Reading the game's program");
    case Translate: return tr("Traduire le programme", "Translating the program");
    case Compile: return tr("Compiler pour la PS Vita", "Compiling for the PS Vita");
    case Modules: return tr("Assembler les niveaux", "Putting the levels together");
    case Package: return tr("Créer le fichier à installer", "Making the file to install");
    }
    return "";
}

Engine::~Engine() {
    cancel();
    if (m_thread.joinable()) m_thread.join();
}

std::string Engine::kitVersion(const fs::path& kit) { return readKeys(kit / "kit.txt")["version"]; }

Engine::Ready Engine::ready(const fs::path& data) {
    Ready r;
    std::error_code ec;
    auto k = readKeys(data / "ready" / "made.txt");
    r.version = k["version"], r.disc = k["disc"];
    r.ok = !r.version.empty() && fs::exists(data / "ready" / kVpk, ec) && fs::file_size(pathU8(r.disc), ec) > (1u << 28) && !ec;
    return r;
}

void Engine::start(const fs::path& kit, const fs::path& data, const fs::path& disc) {
    if (m_running) return;
    if (m_thread.joinable()) m_thread.join();
    m_kit = kit, m_data = data, m_work = data / "work", m_source = m_iso = disc;
    m_converted = false;
    m_expected.clear();
    {
        std::lock_guard g(m_lock);
        m_status = {};
        m_status.running = true;
    }
    m_cancel = false, m_running = true;
    m_t0 = std::chrono::steady_clock::now();
    m_thread = std::thread([this] { run(); });
}

Engine::Status Engine::status() const {
    std::lock_guard g(m_lock);
    Status s = m_status;
    if (s.running) {
        s.elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - m_t0).count();
        if (s.overall > 0.2f && s.elapsed > 8) s.eta = s.elapsed * (1 - s.overall) / s.overall;
    }
    return s;
}

void Engine::set(int step, float frac, const std::string& detail) {
    std::lock_guard g(m_lock);
    m_status.step = step;
    m_status.stepFrac = std::clamp(frac, 0.f, 1.f);
    float o = 0;
    for (int i = 0; i < step; i++) o += kWeight[i];
    m_status.overall = std::min(1.f, o + kWeight[step] * m_status.stepFrac);
    m_status.detail = detail;
#ifdef __wasi__
    webProgress(step, m_status.stepFrac, detail);
#endif
}

#ifdef __wasi__
bool Engine::webPrepare(const fs::path& kit, const fs::path& data, const fs::path& disc) {
    m_kit = kit, m_data = data, m_work = data / "work", m_source = m_iso = disc;
    m_t0 = std::chrono::steady_clock::now();
    fs::create_directories(m_work / "gen");
    log("game " + kitVersion(kit) + ", in a browser");
    return prepareDisc() && program() && translate();
}
#endif

bool Engine::fail(const std::string& why) {
    log("FAILED: " + why);
    std::lock_guard g(m_lock);
    if (m_cancel) m_status.cancelled = true;
    else if (!m_status.failed) m_status.failed = true, m_status.error = why;  // the first one is the cause
    return false;
}

void Engine::log(const std::string& line) {
    std::lock_guard g(m_logLock);
    char b[32];
    std::snprintf(b, sizeof b, "%7.1f s  ", std::chrono::duration<float>(std::chrono::steady_clock::now() - m_t0).count());
    std::ofstream(m_data / "installer.log", std::ios::app) << b << line << "\n";
}

void Engine::run() {
    std::error_code ec;
    fs::create_directories(m_data, ec);
    std::ofstream(m_data / "installer.log", std::ios::trunc);
    const std::string version = kitVersion(m_kit);
    log("game " + version + ", from " + u8(m_source.filename()));
    bool ok = false;
    do {
        if (version.empty() || !fs::exists(m_kit / "tools" / (std::string("clang") + kExe), ec)) {
            fail(tr("Il manque des fichiers à l'installateur. Téléchargez-le à nouveau et extrayez tout le dossier.",
                    "The installer's own files are missing. Download it again and extract the whole folder."));
            break;
        }
        const fs::space_info sp = fs::space(m_data, ec);
        if (!ec && sp.available < (3ull << 30)) {
            fail(std::string(tr("Il faut 3 Go libres sur l'ordinateur pendant la préparation ; il reste ", "3 GB must be free on this computer while it works; there is only ")) +
                 mb(sp.available) + ".");
            break;
        }
        fs::remove_all(m_work, ec);
        fs::create_directories(m_work / "gen", ec);
        fs::create_directories(m_work / "obj", ec);
        fs::create_directories(m_work / "mod", ec);
        fs::create_directories(m_work / "suprx", ec);
        // the kit's inputs next to the work files: the tools then only see short relative paths, whatever
        // the name of the player's folder
        for (const char* d : {"ours", "lib", "include", "cfg"}) {
            fs::copy(m_kit / d, m_work / d, fs::copy_options::recursive, ec);
            if (ec) break;
        }
        if (ec) {
            fail(std::string(tr("Impossible d'écrire dans ", "Can't write to ")) + u8(m_work) + " (" + ec.message() + ").");
            break;
        }
        m_tools = m_kit / "tools";
#ifdef __APPLE__
        // what comes from the internet is quarantined, and macOS may refuse each tool inside even once the
        // player has allowed the installer itself: copies (contents only) are not
        fs::create_directories(m_work / "tools", ec);
        for (const auto& e : fs::directory_iterator(m_tools, ec)) {
            const fs::path to = m_work / "tools" / e.path().filename();
            if (!writeFile(to, readFile(e.path()))) ec = std::make_error_code(std::errc::io_error);
            else fs::permissions(to, fs::perms::owner_all, ec);
            if (ec) break;
        }
        if (ec) {
            fail(std::string(tr("Impossible d'écrire dans ", "Can't write to ")) + u8(m_work) + " (" + ec.message() + ").");
            break;
        }
        m_tools = m_work / "tools";
#endif
        {
            std::ifstream f(m_kit / "expected.txt");
            for (std::string name, sha; f >> name >> sha;) m_expected.push_back({name, sha});
        }
        if (!checkTools() || !prepareDisc() || !program() || !translate() || !compile() || !modules() || !package()) break;
        // in place, all at once: a failed build never leaves half a game
        const fs::path out = m_data / "ready", old = m_data / "ready.old";
        fs::remove_all(old, ec);
        fs::rename(out, old, ec);
        fs::create_directories(out, ec);
        if (m_converted) {
            fs::rename(m_iso, out / "sa2b_usa.iso", ec);
            m_iso = out / "sa2b_usa.iso";
        }
        fs::rename(m_work / "suprx", out / "modules_play", ec);
        if (!ec) fs::rename(m_work / kVpk, out / kVpk, ec);
        if (ec) {
            fail(std::string(tr("Impossible de ranger le résultat : ", "Couldn't store the result: ")) + ec.message() + ".");
            break;
        }
        writeFile(out / "made.txt", "version=" + version + "\ndisc=" + u8(m_iso) + "\nsha1=" + m_discSha1 + "\n");
        fs::remove_all(old, ec);
        ok = true;
    } while (false);
    m_dol.clear(), m_rels.clear();
    if (!std::getenv("SA2B_KEEP_WORK")) fs::remove_all(m_work, ec);  // (about 1 GB)
    {
        std::lock_guard g(m_lock);
        m_status.elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - m_t0).count();
        m_status.running = false, m_status.done = ok;
        if (!ok && m_cancel) m_status.cancelled = true, m_status.failed = false;
        if (ok) m_status.overall = 1, m_status.stepFrac = 1;
    }
    log(ok ? "done" : m_cancel ? "cancelled" : "stopped");
    m_running = false;
}

// Starts every tool once, at the very beginning: a system that refuses one of them (Windows decides file by
// file) says so in a second and names them all, not one by one after minutes of work.
bool Engine::checkTools() {
    const std::string ext = lower(u8(m_source.extension()));
    std::string refused, broken;
    int count = 0;
    bool stop = false;
    for (const char* name : {"nodtool", "clang", "arm-vita-eabi-ld", "arm-vita-eabi-objcopy", "arm-vita-eabi-strip", "vita-elf-create", "vita-make-fself", "vita-pack-vpk"}) {
        const RunResult r = installer::run(m_tools / (std::string(name) + kExe), {"--version"}, m_work, "tool.log", m_cancel);
        if (r.cancelled) return fail("cancelled");
        if (r.started) continue;
        log(std::string("tool refused: ") + r.error);
        count++;
        std::string& list = r.blocked ? refused : broken;
        list += (list.empty() ? "" : ", ") + std::string(name);
        if (std::string(name) != "nodtool" || (ext != ".iso" && ext != ".gcm")) stop = true;  // (a plain image needs no conversion)
    }
    if (!count) log("all 8 tools start");
    if (!stop) return true;
    if (!refused.empty())
        return fail(tr("La protection de Windows a bloqué des outils de l'installateur, car ils ne sont pas signés : ", "Windows' protection blocked some of the installer's tools, because they are not signed: ") +
                    refused + tr(". Votre disque n'est pas en cause.", ". Your disc is not the problem."));
    return fail(tr("Des outils de l'installateur ne démarrent pas : ", "Some of the installer's tools don't start: ") + broken +
                tr(". Téléchargez-le à nouveau et extrayez tout le dossier. Un antivirus peut aussi les bloquer.", ". Download it again and extract the whole folder. An antivirus may also block them."));
}

// A tool of the kit, in the work folder. Its output goes to installer.log when it fails.
bool Engine::tool(const char* name, std::vector<std::string> args, const std::string& logName) {
    const RunResult r = installer::run(m_tools / (std::string(name) + kExe), args, m_work, pathU8(logName), m_cancel);
    if (r.cancelled) return fail("cancelled");
    if (!r.started) {
        std::string why = std::string(name) + ": " + r.error + ". ";
        return fail(why + tr("Un antivirus l'a peut-être bloqué.", "An antivirus may have blocked it."));
    }
    if (r.code != 0) {
        log(std::string(name) + " stopped (code " + std::to_string(r.code) + "):\n" + readText(m_work / pathU8(logName), 30));
        return fail(std::string(name) + tr(" s'est arrêté. Le détail est dans installer.log.", " stopped. The details are in installer.log."));
    }
    return true;
}

// 1. A plain .iso, and the whole image's SHA-1.
bool Engine::prepareDisc() {
    set(DiscStep, 0, "");
    const std::string ext = lower(u8(m_source.extension()));
    float from = 0;
    if (ext != ".iso" && ext != ".gcm") {
        // compressed images (.rvz, .wia, .gcz, .ciso, .wbfs, .nfs, .tgc...): nodtool makes the plain copy the Vita needs
        const fs::path iso = m_work / "disc.iso";
        const RunResult r = installer::run(m_tools / (std::string("nodtool") + kExe), {"convert", u8(fs::absolute(m_source)), "disc.iso"}, m_work, "nod.log", m_cancel, [&] {
            std::error_code ec;
            const uint64_t n = fs::file_size(iso, ec);
            if (!ec) set(DiscStep, 0.8f * float(double(n) / double(kDiscSize)), std::string(tr("conversion en .iso, ", "converting to .iso, ")) + mb(n));
        });
        if (r.cancelled) return fail("cancelled");
        if (!r.started) return fail("nodtool: " + r.error + ". " + tr("Un antivirus l'a peut-être bloqué.", "An antivirus may have blocked it."));
        if (r.code != 0) {
            log("nodtool stopped (code " + std::to_string(r.code) + "):\n" + readText(m_work / "nod.log", 20));
            return fail(tr("L'image du disque n'a pas pu être convertie : le fichier est sans doute incomplet ou abîmé. Copiez-le à nouveau, puis réessayez.",
                           "The disc image couldn't be converted: the file is probably incomplete or damaged. Copy it again, then retry."));
        }
        m_iso = iso, m_converted = true, from = 0.8f;
    }
    Disc disc;
    std::string err;
    if (!disc.open(m_iso, err)) return fail(tr("Ce fichier n'est pas une image de disque GameCube lisible.", "This file is not a GameCube disc image that can be read."));
    if (disc.gameId() != kGameId)
        return fail(tr("Ce n'est pas la version USA du jeu (GSNE8P). Ce disque est : ", "This is not the USA version of the game (GSNE8P). This disc is: ") + disc.gameId() + ".");
    std::ifstream f(m_iso, std::ios::binary);
    std::error_code ec;
    const uint64_t total = fs::file_size(m_iso, ec);
    Sha1 h;
    std::vector<char> buf(8 << 20);
    uint64_t done = 0;
    while (f) {
        if (m_cancel) return fail("cancelled");
        f.read(buf.data(), std::streamsize(buf.size()));
        const size_t n = size_t(f.gcount());
        if (!n) break;
        h.add(buf.data(), n);
        done += n;
        set(DiscStep, from + (1 - from) * float(double(done) / double(std::max<uint64_t>(1, total))), mb(done) + " / " + mb(total));
    }
    if (done != total) return fail(tr("L'image du disque n'a pas pu être lue en entier.", "Couldn't read the whole disc image."));
    m_discSha1 = h.hex();
    log("disc SHA-1 " + m_discSha1 + (m_discSha1 == kDiscSha1 ? " (the Redump dump)" : " (not the Redump dump)"));
    return true;
}

// 2. main.dol, every .rel, and the .prs files that unpack to a REL module (the Chao World's); then the
//    bubble's pictures.
bool Engine::program() {
    set(Program, 0, "");
    const char* unreadable = tr("Le programme du jeu est illisible dans cette image de disque.", "Can't read the game's program from this disc image.");
    Disc disc;
    std::string err;
    if (!disc.open(m_iso, err) || !disc.readDol(m_dol)) return fail(unreadable);
    m_rels.clear();
    const std::vector<Disc::File> files = disc.files();
    for (size_t i = 0; i < files.size(); i++) {
        if (m_cancel) return fail("cancelled");
        const Disc::File& f = files[i];
        const std::string low = lower(f.path);
        const bool prs = low.ends_with(".prs");
        if (!prs && !low.ends_with(".rel")) continue;
        std::string name = f.path;
        std::replace(name.begin(), name.end(), '/', '_');
        if (prs) {
            Bytes head(std::min<uint32_t>(f.size, 512));
            if (!disc.readAt(f.offset, head.data(), head.size())) return fail(unreadable);
            if (!isRel(launcher::prsDecompress(head, 0x40))) continue;
        }
        Bytes raw(f.size);
        if (!disc.readAt(f.offset, raw.data(), raw.size())) return fail(unreadable);
        if (prs) m_rels.emplace_back(name.substr(0, name.size() - 4) + "_prs.rel", launcher::prsDecompress(raw));
        else m_rels.emplace_back(name, std::move(raw));
        set(Program, 0.7f * float(i + 1) / float(files.size()), std::to_string(m_rels.size()) + " modules");
    }
    std::sort(m_rels.begin(), m_rels.end(), [](auto& a, auto& b) { return a.first < b.first; });
    Sha1 h;
    auto add = [&](const std::string& name, const std::vector<uint8_t>& data) {
        uint8_t len[8];
        for (int k = 0; k < 8; k++) len[k] = uint8_t(uint64_t(data.size()) >> (8 * k));
        h.add(name.c_str(), name.size() + 1), h.add(len, 8), h.add(data.data(), data.size());
    };
    add("main.dol", m_dol);
    for (auto& [n, d] : m_rels) add(n, d);
    const std::string sha = h.hex();
    log("main.dol " + std::to_string(m_dol.size()) + " bytes, " + std::to_string(m_rels.size()) + " modules, program SHA-1 " + sha);
    if (sha != kProgramSha1)
        return fail(tr("Le programme de ce disque a été modifié ou abîmé : il faut une copie normale de la version USA.",
                       "This disc's program was changed or damaged: a normal copy of the USA version is needed."));
    if (m_discSha1 != kDiscSha1) {
        std::lock_guard g(m_lock);
        m_status.note = tr("Votre image n'est pas une copie parfaite du disque, mais le programme du jeu est bon.",
                           "Your image is not a perfect copy of the disc, but the game's program on it is right.");
    }
    fs::create_directories(m_work / "art");
    if (!makeBubbleArt(disc, m_work / "art", err)) return fail(std::string(tr("Images du disque : ", "Pictures of the disc: ")) + err + ".");
    return true;
}

// 3. PowerPC -> C++, in this process.
bool Engine::translate() {
    set(Translate, 0, "");
    sa2rc::Input in;
    in.dol = std::move(m_dol), in.rels = std::move(m_rels);
    in.names = readFile(m_work / "cfg" / "names.txt"), in.patches = readFile(m_work / "cfg" / "patchpoints.txt");
    sa2rc::Program prog;
    std::string err, notes;
    if (!sa2rc::buildProgram(in, prog, err, &notes, [this](float f) { set(Translate, 0.75f * f, tr("recherche des fonctions", "finding every function")); }))
        return fail(std::string(tr("Le traducteur n'a pas pu lire le programme : ", "The translator couldn't read the program: ")) + err);
    if (m_cancel) return fail("cancelled");
    set(Translate, 0.75f, tr("écriture du C++", "writing the C++"));
    sa2rc::EmitStats st;
    std::vector<sa2rc::OutputFile> files = sa2rc::emitProgram(prog, st, 24, 60000, true);
    uint64_t bytes = 0;
    for (size_t i = 0; i < files.size(); i++) {
        if (m_cancel) return fail("cancelled");
        if (!writeFile(m_work / "gen" / files[i].name, files[i].text))
            return fail(tr("Impossible d'écrire les fichiers de travail (disque plein ?).", "Couldn't write the work files (is the disk full?)."));
        bytes += files[i].text.size();
        std::string().swap(files[i].text);
        set(Translate, 0.9f + 0.1f * float(i + 1) / float(files.size()), std::to_string(i + 1) + " / " + std::to_string(files.size()));
    }
    log("translated " + std::to_string(st.functions) + " functions into " + std::to_string(files.size()) + " files, " + mb(bytes));
    return true;
}

// 4. Every file, the largest first so that the last ones finish together.
bool Engine::compile() {
    set(Compile, 0, "");
    struct Src {
        std::string name;
        uint64_t size;
    };
    std::vector<Src> srcs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(m_work / "gen", ec))
        if (e.path().extension() == ".cpp") srcs.push_back({u8(e.path().stem()), e.file_size(ec)});
    std::sort(srcs.begin(), srcs.end(), [](const Src& a, const Src& b) { return a.size != b.size ? a.size > b.size : a.name < b.name; });
    uint64_t total = 0;
    for (const Src& s : srcs) total += s.size;
    const std::vector<std::string> dol = arguments(m_work / "cfg" / "compile_dol.args", {}), rel = arguments(m_work / "cfg" / "compile_rel.args", {});
    const unsigned jobs = compileJobs();
    log("compiling " + std::to_string(srcs.size()) + " files (" + mb(total) + "), " + std::to_string(jobs) + " at a time");
    std::atomic<uint64_t> done{0};
    std::atomic<size_t> count{0};
    const bool ok = parallelFor(srcs.size(), jobs, [&](size_t i) {
        const Src& s = srcs[i];
        // main.dol's files and the two tables go in the program, the modules' in the .suprx files
        const bool isDol = s.name.starts_with("dol_") || s.name == "rel_index";
        std::vector<std::string> args = isDol ? dol : rel;
        for (const std::string& a : {std::string("-c"), "gen/" + s.name + ".cpp", std::string("-o"), "obj/" + s.name + ".o"}) args.push_back(a);
        if (!tool("clang", args, "obj/" + s.name + ".log")) return false;
        const uint64_t d = done += s.size;
        set(Compile, float(double(d) / double(total)), std::to_string(++count) + " / " + std::to_string(srcs.size()) + tr(" fichiers", " files"));
        return true;
    });
    if (ok) log("compiled");
    return ok;
}

// vita-elf-create puts the Vita's own tables after the code, and fails when the data starts too close
// behind it: then a block of padding, linked in, pushes the data to the next page.
bool Engine::pad(const std::string& elf, long minGap, long extra, const char* symbol, const std::string& obj, bool& needed) {
    const long gap = segmentGap(m_work / elf);
    needed = gap >= 0 && gap < minGap;
    if (!needed) return true;
    writeFile(m_work / (obj + ".cpp"), "extern \"C\" { extern const unsigned char " + std::string(symbol) + "[" + std::to_string(gap + extra) +
                                           "]; __attribute__((used, aligned(4))) const unsigned char " + symbol + "[" + std::to_string(gap + extra) + "] = {1}; }\n");
    std::vector<std::string> args = arguments(m_work / "cfg" / "compile_rel.args", {});
    for (const std::string& a : {std::string("-c"), obj + ".cpp", std::string("-o"), obj}) args.push_back(a);
    log(elf + ": gap " + std::to_string(gap) + " bytes, padded");
    return tool("clang", args, obj + ".log");
}

void Engine::check(const std::string& name, const fs::path& file) {
    for (auto& [n, sha] : m_expected) {
        if (n != name) continue;
        const bool same = velfSha1(file) == sha;
        if (!same) log(name + " differs from the tested build");
        std::lock_guard g(m_lock);
        m_status.checked++, m_status.same += same;
    }
}

// 5. The 94 modules.
bool Engine::modules() {
    set(Modules, 0, "");
    std::vector<std::string> mods;
    {
        std::ifstream f(m_work / "gen" / "vita_rel_manifest.tsv");
        for (std::string l; std::getline(f, l);)
            if (const size_t a = l.find('\t'), b = l.find('\t', a + 1); a != std::string::npos) mods.push_back(l.substr(a + 1, b - a - 1));
    }
    if (mods.empty()) return fail("vita_rel_manifest.tsv");
    std::vector<std::string> objs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(m_work / "obj", ec))
        if (e.path().extension() == ".o") objs.push_back(u8(e.path().filename()));
    std::sort(objs.begin(), objs.end());
    std::atomic<size_t> count{0};
    return parallelFor(mods.size(), compileJobs(), [&](size_t i) {
        const std::string& m = mods[i];
        const std::string elf = "mod/" + m + ".elf", velf = "mod/" + m + ".velf", logName = "mod/" + m + ".log";
        std::vector<std::string> mine;
        for (const std::string& o : objs)
            if (o == m + "_table.o" || (o.starts_with(m + "_") && o.find_first_not_of("0123456789", m.size() + 1) == o.size() - 2)) mine.push_back("obj/" + o);
        auto link = [&](const std::vector<std::string>& extra) {
            return tool("arm-vita-eabi-ld", arguments(m_work / "cfg" / "module.link", {{"@OUT", {elf}}, {"@GAME", mine}, {"@PAD", extra}}), logName);
        };
        bool needed = false;
        const std::string padObj = "mod/" + m + ".pad.o";
        if (!link({}) || !pad(elf, 1024, 256, "sa2b_module_pad", padObj, needed)) return false;
        if (needed && !link({padObj, "--undefined=sa2b_module_pad"})) return false;
        if (!tool("arm-vita-eabi-objcopy", {"-R", ".note.GNU-stack", "-R", ".comment", elf}, logName)) return false;
        if (!tool("vita-elf-create", {"-n", "-e", "cfg/rel_exports.yml", elf, velf}, logName)) return false;
        check(m, m_work / velf);
        if (!tool("vita-make-fself", {"-c", velf, "suprx/" + m + ".suprx"}, logName)) return false;
        const size_t n = ++count;
        set(Modules, float(n) / float(mods.size()), std::to_string(n) + " / " + std::to_string(mods.size()));
        return true;
    });
}

// 6. The program (our code + the game's), and the .vpk.
bool Engine::package() {
    set(Package, 0, "");
    std::vector<std::string> game;
    for (int i = 0; i < 24; i++) game.push_back(std::string("obj/dol_") + char('0' + i / 10) + char('0' + i % 10) + ".o");
    game.push_back("obj/dol_table.o"), game.push_back("obj/rel_index.o");
    const std::string elf = "sa2b_vita.elf", velf = "sa2b_vita.velf";
    auto link = [&](const std::vector<std::string>& extra) {
        return tool("arm-vita-eabi-ld", arguments(m_work / "cfg" / "eboot.link", {{"@OUT", {elf}}, {"@GAME", game}, {"@PAD", extra}}), "link.log");
    };
    bool needed = false;
    if (!link({}) || !pad(elf, 4096, 4096, "sa2b_segment_pad", "segment_pad.o", needed)) return false;
    if (needed && !link({"segment_pad.o", "--undefined=sa2b_segment_pad"})) return false;
    set(Package, 0.3f, "");
    if (!tool("arm-vita-eabi-strip", {"-g", elf}, "strip.log") || !tool("vita-elf-create", {elf, velf}, "velf.log")) return false;
    check("eboot", m_work / velf);
    if (!tool("vita-make-fself", {"-s", "-c", velf, "eboot.bin"}, "fself.log")) return false;
    set(Package, 0.7f, "");
    if (!tool("vita-pack-vpk", {"-s", "cfg/param.sfo", "-b", "eboot.bin", "-a", "art/icon0.png=sce_sys/icon0.png", "-a", "art/bg.png=sce_sys/livearea/contents/bg.png", "-a",
                                "art/startup.png=sce_sys/livearea/contents/startup.png", "-a", "cfg/template.xml=sce_sys/livearea/contents/template.xml", kVpk}, "vpk.log"))
        return false;
    {
        std::lock_guard g(m_lock);
        log(std::to_string(m_status.same) + " of " + std::to_string(m_status.checked) + " files identical to the tested build");
    }
    return true;
}

}  // namespace installer
