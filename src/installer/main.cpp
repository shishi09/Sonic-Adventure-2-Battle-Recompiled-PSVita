// "SA2B for PS Vita - Installer": the four steps from the player's disc to the console, in a window
// that looks like the game's own menus. (1) choose the disc image, (2) make the game from it
// (engine.h), (3) copy it to the console (card.h), (4) what to press on the Vita.
//
// Files, in the user's application folder: installer.ini, installer.log, ready/ (the result).
// Options (tests): --shot <file.bmp> <page> [--lang fr|en] [--disc <image>] [--data <folder>] [--kit <folder>];
// --auto <log> <card>: clicks through every step by itself, from the menu to the last page, then quits.
// It only ever copies to the card named there, never to another one that happens to be connected.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include "installer/card.h"
#include "installer/engine.h"
#include "installer/lang.h"
#include "installer/process.h"
#include "installer/ui.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>

namespace installer {
namespace {

using namespace ui;
using launcher::Bytes;
using launcher::Disc;

constexpr SDL_FColor kWhite{1, 1, 1, 1}, kDim{0.62f, 0.70f, 0.90f, 1}, kGold{1, 0.85f, 0.4f, 1}, kGreen{0.55f, 1, 0.6f, 1}, kRed{1, 0.5f, 0.45f, 1};

std::string fmtClock(float seconds) {
    char b[32];
    const long s = long(seconds);
    std::snprintf(b, sizeof b, "%ld:%02ld", s / 60, s % 60);
    return b;
}
std::string fmtLeft(float eta) {
    if (eta < 0) return "";
    if (eta < 60) return tr("   moins d'une minute", "   less than a minute left");
    const std::string m = std::to_string(long(eta / 60) + 1);
    return g_french ? "   encore " + m + " min environ" : "   about " + m + " min left";
}

enum class Page { Main, Prepare, Connect, Copy, Console };

struct Item {
    std::string text;  // the words on the button
    std::string help;
    std::function<void()> act;
};

struct App {
    SDL_Window* win = nullptr;
    fs::path kit, data;
    std::string discPath;
    bool quit = false;

    Page page = Page::Main;
    int sel = 0, step = 0;  // step: page of the console's instructions
    float t = 0, pageT = 0, glow[8] = {};
    std::string status;
    float statusT = -100;

    Disc disc;
    bool haveArt = false, rightDisc = false, kitOk = false;
    std::string discNote;
    Tex pano, logo, bars, bokeh[3], ownBokeh[3], goldRing, vita;
    Text text, ownText;
    bool discText = false;
    std::map<std::string, Label> labels;
    struct Light {
        float x, y, vx, vy, size, phase;
        int kind;
    };
    std::vector<Light> lights;

    Engine engine;
    Engine::Ready ready;
    CardWatcher watcher;
    std::vector<Card> cards;
    Copier copier;
    fs::path target;       // where the last copy went
    bool toFolder = false, ejected = false, ejectTried = false;

    std::mutex dialogLock;
    std::string picked;
    enum class Ask { None, Disc, Folder, CardRoot } asked = Ask::None;
    bool pickedDone = false, dialogFailed = false;

    const Text& body() const { return discText ? text : ownText; }
    void say(const std::string& s) { status = s, statusT = t; }

    // ---- settings ----
    void load() {
        std::ifstream f(data / "installer.ini");
        for (std::string l; std::getline(f, l);) {
            const size_t eq = l.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = l.substr(0, eq), v = l.substr(eq + 1);
            if (k == "language") g_french = v == "fr";
            else if (k == "disc") discPath = v;
        }
    }
    void save() const {
        std::error_code ec;
        fs::create_directories(data, ec);
        std::ofstream(data / "installer.ini") << "language=" << (g_french ? "fr" : "en") << "\ndisc=" << discPath << "\n";
    }

    // ---- the disc and its art ----
    // The game's id from the image's first bytes, .rvz and .wia included (they keep the disc's header).
    static std::string gameIdOf(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        char h[0x60] = {};
        f.read(h, sizeof h);
        if (f.gcount() < std::streamsize(sizeof h)) return "";
        const size_t at = !std::memcmp(h, "RVZ\1", 4) || !std::memcmp(h, "WIA\1", 4) ? 0x58 : 0;
        std::string id(h + at, 6);
        return std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'); }) ? id : "";
    }
    void loadArt(const fs::path& iso) {
        std::string err;
        if (!disc.open(iso, err) || disc.gameId() != "GSNE8P") return;
        for (Tex* x : {&pano, &logo, &bars, &bokeh[0], &bokeh[1], &bokeh[2]}) freeTex(*x);
        Bytes raw;
        if (disc.read("alphaTitle_e.prs", raw)) {
            const std::vector<Image> a = launcher::gvrTextures(launcher::prsDecompress(raw));
            if (a.size() >= 12) {
                // the title's backdrop, as its screen draws it: two 640x512 halves one above the other
                Image p;
                p.w = 640, p.h = 1024;
                p.rgba.assign(size_t(p.w) * p.h * 4, 0);
                auto blit = [&](const Image& s, int ox, int oy) {
                    for (int y = 0; y < s.h && oy + y < p.h; y++)
                        std::memcpy(&p.rgba[(size_t(oy + y) * p.w + ox) * 4], &s.rgba[size_t(y) * s.w * 4], size_t(std::min(s.w, p.w - ox)) * 4);
                };
                blit(a[3], 0, 0), blit(a[4], 512, 0), blit(a[5], 512, 256);
                blit(a[6], 0, 512), blit(a[7], 512, 512), blit(a[8], 512, 768);
                pano = makeTex(p), logo = makeTex(a[2]);
                for (int k = 0; k < 3; k++) bokeh[k] = makeTex(a[size_t(9 + k)]);
            }
        }
        if (disc.read("newMenu_e.prs", raw)) {
            const std::vector<Image> a = launcher::gvrTextures(launcher::prsDecompress(raw));
            if (a.size() > 6) bars = makeTex(a[6]);
        }
        launcher::Font f;
        if (f.load(disc)) discText = text.fromDisc(f);
        haveArt = bool(logo);
    }
    void setDisc(const std::string& path) {
        discPath = path, rightDisc = false, discNote.clear();
        std::error_code ec;
        const fs::path p = pathU8(path);
        if (path.empty()) return;
        if (!fs::exists(p, ec)) {
            discNote = tr("Le fichier choisi n'est plus là. Choisissez votre disque à nouveau.", "The file you chose is gone. Choose your disc again.");
            return;
        }
        if (!kitOk) return;
        const std::string id = gameIdOf(p);
        std::string ext = u8(p.extension());
        for (char& c : ext) c = char(std::tolower(uint8_t(c)));
        const bool packed = ext == ".rvz" || ext == ".wia" || ext == ".gcz" || ext == ".ciso" || ext == ".wbfs";
        if (ext == ".zip" || ext == ".7z" || ext == ".rar")
            discNote = tr("C'est une archive. Extrayez-la d'abord, puis choisissez le fichier .iso ou .rvz.", "This is an archive. Extract it first, then choose the .iso or .rvz file.");
        else if (id == "GSNE8P" || (packed && id != "GSNP8P" && id != "GSNJ8P")) rightDisc = true;  // (other packed kinds: checked while preparing)
        else if (id == "GSNP8P" || id == "GSNJ8P")
            discNote = id == "GSNP8P" ? tr("C'est la version européenne. Il faut la version USA (GSNE8P).", "This is the European version. The USA version is needed (GSNE8P).")
                                      : tr("C'est la version japonaise. Il faut la version USA (GSNE8P).", "This is the Japanese version. The USA version is needed (GSNE8P).");
        else discNote = tr("Ce fichier n'est pas l'image du disque de Sonic Adventure 2: Battle (USA).", "This file is not a disc image of Sonic Adventure 2: Battle (USA).");
        if (rightDisc && !packed) loadArt(p);
        refreshReady();
        if (rightDisc && packed && !haveArt && ready.ok) loadArt(pathU8(ready.disc));
    }
    void refreshReady() {
        ready = Engine::ready(data);
        if (ready.ok && ready.version != Engine::kitVersion(kit)) ready.ok = false;  // made by an older installer
    }

    // ---- file dialogs ----
    void ask(Ask what) {
        asked = what;
        auto done = [](void* ud, const char* const* list, int) {
            App* a = static_cast<App*>(ud);
            std::lock_guard g(a->dialogLock);
            a->picked = list && list[0] ? list[0] : "";
            a->dialogFailed = !list;
            a->pickedDone = true;
        };
        static const SDL_DialogFileFilter filters[] = {{"GameCube", "iso;gcm;rvz;wia;gcz;ciso;wbfs;ISO;GCM;RVZ"}, {"*", "*"}};
        if (what == Ask::Disc) SDL_ShowOpenFileDialog(done, this, win, filters, 2, nullptr, false);
        else SDL_ShowOpenFolderDialog(done, this, win, nullptr, false);
    }
    void pollDialog() {
        std::string p;
        {
            std::lock_guard g(dialogLock);
            if (!pickedDone) return;
            pickedDone = false, p = picked;
            if (dialogFailed)  // (a Linux without any file chooser)
                say(tr("La fenêtre de choix ne s'ouvre pas. Glissez l'image du disque sur cette fenêtre.", "The file window doesn't open. Drag the disc image onto this window."));
            dialogFailed = false;
        }
        const Ask what = asked;
        asked = Ask::None;
        if (p.empty()) return;
        if (what == Ask::Disc) {
            setDisc(p), save(), go(Page::Main);
        } else if (what == Ask::Folder) {
            toFolder = true;
            startCopy(pathU8(p) / "SA2B PS Vita (ux0)");
        } else if (what == Ask::CardRoot) {
            if (isVitaCard(pathU8(p))) toFolder = false, startCopy(pathU8(p));
            else say(tr("Ce dossier n'est pas la carte d'une PS Vita : le dossier « app » n'y est pas.", "This folder is not a PS Vita's card: it has no \"app\" folder."));
        }
    }

    // ---- moving around ----
    void go(Page p, int select = 0) {
        if (p == Page::Connect) watcher.start();
        else if (page == Page::Connect) watcher.stop(), cards.clear();
        page = p, sel = select, pageT = 0;
        std::fill(std::begin(glow), std::end(glow), 0.f);
    }
    void prepare() {
        go(Page::Prepare);
        engine.start(kit, data, pathU8(discPath));
    }
    void startCopy(const fs::path& root) {
        target = root, ejected = ejectTried = false;
        go(Page::Copy);
        copier.start(data / "ready", pathU8(ready.disc), root);
    }
    void console(int s) { step = s, go(Page::Console, s > 0 ? 1 : 0); }

    std::vector<Item> items() {
        std::vector<Item> v;
        auto add = [&](const char* fr, const char* en, const char* hfr, const char* hen, std::function<void()> act) { v.push_back({tr(fr, en), tr(hfr, hen), std::move(act)}); };
        switch (page) {
        case Page::Main:
            if (rightDisc && ready.ok)
                add("COPIER SUR LA VITA", "COPY TO THE VITA", "Le jeu est prêt. Il reste à le copier sur votre console.", "The game is ready. All that is left is to copy it to your console.", [this] { go(Page::Connect); });
            else if (rightDisc)
                add("PRÉPARER LE JEU", "PREPARE THE GAME", "Fabrique le jeu pour la PS Vita à partir de votre disque. Une seule fois, sans rien à taper.",
                    "Makes the game for the PS Vita from your disc. Done once, nothing to type.", [this] { prepare(); });
            if (kitOk) add(rightDisc ? "AUTRE DISQUE" : "CHOISIR LE DISQUE", rightDisc ? "OTHER DISC" : "CHOOSE THE DISC", "L'image de votre disque Sonic Adventure 2: Battle, version USA : fichier .iso ou .rvz.",
                "The image of your Sonic Adventure 2: Battle disc, USA version: an .iso or .rvz file.", [this] { ask(Ask::Disc); });
            add("ENGLISH", "FRANÇAIS", "Show this installer in English.", "Afficher cet installateur en français.", [this] { g_french = !g_french, setDisc(discPath), save(); });
            add("QUITTER", "QUIT", "Fermer l'installateur.", "Close the installer.", [this] { quit = true; });
            break;
        case Page::Prepare: {
            const Engine::Status s = engine.status();
            if (s.running) {
                add("ANNULER", "CANCEL", "Arrêter. Il faudra recommencer depuis le début.", "Stop. It will start over from the beginning next time.", [this] { engine.cancel(); });
            } else if (!s.done) {
                add("RÉESSAYER", "TRY AGAIN", "Recommencer la préparation.", "Prepare the game again.", [this] { prepare(); });
                add("RETOUR", "BACK", "Retour au menu.", "Back to the menu.", [this] { go(Page::Main); });
            }
            break;
        }
        case Page::Connect:
            for (const Card& c : cards)
                if (v.size() < 2)
                    v.push_back({tr("COPIER", "COPY"), (g_french ? "Copier le jeu sur la carte « " + c.name + " ». " : "Copy the game to the card \"" + c.name + "\". ") +
                                                           (c.hasGame ? tr("La version du jeu déjà installée est remplacée, vos sauvegardes sont gardées.", "The version of the game already there is replaced, your saves are kept.") : ""),
                                 [this, r = c.root] { toFolder = false, startCopy(r); }});
            add("DANS UN DOSSIER", "TO A FOLDER", "Copier les fichiers dans un dossier de l'ordinateur, rangés comme sur la carte (pour le FTP ou un lecteur de cartes).",
                "Copy the files to a folder on this computer, laid out like the card (for FTP or a card reader).", [this] { ask(Ask::Folder); });
            if (cards.empty())
                add("MONTRER LA CARTE", "SHOW THE CARD", "La Vita est branchée mais pas trouvée ? Montrez ici le lecteur de sa carte.", "The Vita is connected but not found? Show its card's drive here.", [this] { ask(Ask::CardRoot); });
            add("RETOUR", "BACK", "Retour au menu.", "Back to the menu.", [this] { go(Page::Main); });
            break;
        case Page::Copy: {
            const Copier::Status s = copier.status();
            if (s.running) {
                add("ANNULER", "CANCEL", "Arrêter la copie. Ce qui est déjà copié est gardé.", "Stop copying. What is already copied is kept.", [this] { copier.cancel(); });
            } else if (s.done) {
                if (toFolder) add("OUVRIR", "OPEN", "Ouvrir le dossier.", "Open the folder.", [this] { openUrl(u8(target)); });
                add("CONTINUER", "CONTINUE", "Voir ce qu'il reste à faire sur la PS Vita.", "See what is left to do on the PS Vita.", [this] { console(0); });
            } else {
                add("RÉESSAYER", "TRY AGAIN", "Recommencer la copie. Les fichiers déjà bons ne sont pas recopiés.", "Copy again. The files that are already right are not copied twice.", [this] {
                    if (toFolder || isVitaCard(target)) startCopy(target);
                    else go(Page::Connect);
                });
                add("RETOUR", "BACK", "Retour.", "Back.", [this] { go(Page::Connect); });
            }
            break;
        }
        case Page::Console:
            if (step > 0) add("PRÉCÉDENT", "PREVIOUS", "", "", [this] { console(step - 1); });
            if (step < 3) add("SUIVANT", "NEXT", "", "", [this] { console(step + 1); });
            else add("TERMINER", "FINISH", "", "", [this] { go(Page::Main); });
            break;
        }
        return v;
    }

    std::vector<SDL_FRect> layout(const std::vector<Item>& v) const {
        std::vector<SDL_FRect> r;
        if (page == Page::Main) {
            const float w = 500, h = 66, gap = 84, x = 700, y0 = 350 - float(v.size()) * gap / 2;
            for (size_t i = 0; i < v.size(); i++) r.push_back({x, y0 + float(i) * gap, w, h});
        } else {
            const float gap = 24, w = v.size() > 3 ? 280.f : 350.f, total = float(v.size()) * (w + gap) - gap;
            for (size_t i = 0; i < v.size(); i++) r.push_back({(kW - total) / 2 + float(i) * (w + gap), 542, w, 54});
        }
        return r;
    }

    // ---- input ----
    void move(int d) {
        const int n = int(items().size());
        if (n) sel = (sel + d + n) % n;
    }
    void accept() {
        const std::vector<Item> v = items();
        if (sel < int(v.size()) && v[size_t(sel)].act && asked == Ask::None) v[size_t(sel)].act();
    }
    void back() {
        if (page == Page::Connect) go(Page::Main);
        else if (page == Page::Prepare && !engine.running()) go(Page::Main);
        else if (page == Page::Copy && !copier.running()) go(Page::Connect);
        else if (page == Page::Console) step > 0 ? console(step - 1) : go(Page::Main);
    }

    // ---- drawing ----
    void drawBackground(float dt) {
        fill({0, 0, kW, kH}, {0.01f, 0.01f, 0.04f, 1});
        if (pano) {
            const float ph = pano.h * kW / pano.w;
            for (float y = -std::fmod(t * 120.f * kW / pano.w, ph); y < kH; y += ph) ui::draw(pano, {0, y, kW, ph}, 0.08f, 0.08f, 0.08f);
        } else {  // no disc yet: slanted bands of our own, going up the same way
            const float ph = 160;
            for (float y = -std::fmod(t * 60.f, ph) - 200; y < kH + 200; y += ph) {
                const SDL_FColor c{0.03f, 0.07f, 0.20f, 0.5f}, z{0.02f, 0.03f, 0.10f, 0.2f};
                const SDL_Vertex q[4] = {{{0, y + 200}, c, {0, 0}}, {{kW, y}, z, {0, 0}}, {{kW, y + 70}, z, {0, 0}}, {{0, y + 270}, c, {0, 0}}};
                const int idx[6] = {0, 1, 2, 0, 2, 3};
                SDL_RenderGeometry(g_ren, nullptr, q, 4, idx, 6);
            }
        }
        gradient({0, kH - 160, kW, 160}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0.45f}, {0, 0, 0, 0.45f});
        for (Light& b : lights) {
            b.x += b.vx * dt, b.y += b.vy * dt;
            if (b.y < -b.size) b.y = kH + b.size, b.x = float(std::rand() % int(kW));
            if (b.x < -b.size) b.x = kW + b.size;
            if (b.x > kW + b.size) b.x = -b.size;
            const Tex& tx = bokeh[b.kind] ? bokeh[b.kind] : ownBokeh[b.kind];
            ui::draw(tx, {b.x - b.size / 2, b.y - b.size / 2, b.size, b.size}, 1, 1, 1, 0.35f + 0.25f * std::sin(b.phase + t * 0.8f), SDL_BLENDMODE_ADD);
        }
    }
    Label& label(const std::string& s) {
        Label& l = labels[s];
        if (!l.tex) l = makeLabel(s);
        return l;
    }
    // Words in capitals `cap` pixels high, centred on (x, y); at most maxW wide.
    void words(const std::string& s, float x, float y, float cap, float maxW, float r, float g, float b, float a, int align = 1) {
        const Label& l = label(s);
        const float k = std::min(cap / l.cap, maxW / l.tex.w), w = l.tex.w * k;
        ui::draw(l.tex, {align == 1 ? x - w / 2 : align == 2 ? x - w : x, y - (l.top + l.cap / 2) * k, w, l.tex.h * k}, r, g, b, a);
    }
    void bar(SDL_FRect r, bool on, float glowing, float a) {
        r.x += (1 - a) * 40;
        if (bars) {
            const float k = on ? 1.f : 0.78f;
            ui::draw(bars, {0, 0, 256, 41}, r, k, k, k, a);
            if (glowing > 0) ui::draw(bars, {0, 0, 256, 41}, r, 0.5f, 0.8f, 1, glowing * (0.22f + 0.1f * std::sin(t * 5)) * a, SDL_BLENDMODE_ADD);
            return;
        }
        // a bar of our own, in the same spirit: cyan to violet, a bright rim, fine scan lines
        const float k = on ? 1.f : 0.72f;
        gradient(r, {0.05f * k, 0.80f * k, 1.0f * k, a}, {0.28f * k, 0.26f * k, 0.78f * k, a}, {0.24f * k, 0.22f * k, 0.70f * k, a}, {0.02f * k, 0.55f * k, 0.90f * k, a});
        for (float y = r.y + 8; y < r.y + r.h - 6; y += 8) fill({r.x + 8, y, r.w - 16, 3}, {0.02f, 0.10f, 0.45f, 0.28f * a});
        const SDL_FColor rim{0.35f * k, 0.95f * k, 1.0f * k, a};
        fill({r.x, r.y, r.w, 2}, rim), fill({r.x, r.y + r.h - 2, r.w, 2}, rim), fill({r.x, r.y, 2, r.h}, rim), fill({r.x + r.w - 2, r.y, 2, r.h}, rim);
        if (glowing > 0) fill(r, {0.4f, 0.8f, 1, glowing * (0.10f + 0.06f * std::sin(t * 5)) * a});
    }
    void progress(SDL_FRect r, float f, float shine = 0) {
        f = std::clamp(f, 0.f, 1.f);
        fill({r.x - 2, r.y - 2, r.w + 4, r.h + 4}, {0.1f, 0.5f, 0.9f, 0.6f});
        fill(r, {0.01f, 0.03f, 0.12f, 1});
        if (f <= 0) return;
        const SDL_FRect d{r.x, r.y, r.w * f, r.h};
        gradient(d, {0.05f, 0.75f, 1, 1}, {0.30f, 0.95f, 1, 1}, {0.10f, 0.45f, 0.95f, 1}, {0.03f, 0.25f, 0.75f, 1});
        if (shine > 0) fill(d, {1, 1, 1, shine});
    }
    void panel(SDL_FRect r) {
        fill(r, {0.01f, 0.02f, 0.08f, 0.62f});
        const SDL_FColor rim{0.1f, 0.6f, 1, 0.45f};
        fill({r.x, r.y, r.w, 1.5f}, rim), fill({r.x, r.y + r.h - 1.5f, r.w, 1.5f}, rim), fill({r.x, r.y, 1.5f, r.h}, rim), fill({r.x + r.w - 1.5f, r.y, 1.5f, r.h}, rim);
    }

    void frame(float dt, bool present = true) {
        t += dt, pageT += dt;
        if (page == Page::Connect) {
            const size_t before = cards.size();
            cards = watcher.cards();
            if (cards.size() != before) sel = 0;
        }
        SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
        SDL_RenderClear(g_ren);
        drawBackground(dt);
        const std::vector<Item> v = items();
        sel = std::clamp(sel, 0, std::max(0, int(v.size()) - 1));

        if (logo) {  // large beside the menu, small in the corner elsewhere
            static float k = 1;
            k += ((page == Page::Main ? 1.f : 0.f) - k) * std::min(1.f, dt * 8);
            const float size = 230 + 300 * k;
            ui::draw(logo, {90 * k - 4, 82 * k - 22 + (1 - k) * 28, size, size});
        }
        if (page != Page::Main) {
            const char* title = page == Page::Prepare   ? tr("PRÉPARATION", "PREPARING")
                                : page == Page::Connect ? tr("BRANCHER LA VITA", "CONNECT THE VITA")
                                : page == Page::Copy    ? tr("COPIE", "COPYING")
                                                        : tr("SUR LA VITA", "ON THE VITA");
            const float a = std::min(1.f, pageT * 5);
            words(title, kW - 56, 62 - (1 - a) * 20, 38, 800, 1, 1, 1, a, 2);
        }
        switch (page) {
        case Page::Main: drawMain(); break;
        case Page::Prepare: drawPrepare(); break;
        case Page::Connect: drawConnect(); break;
        case Page::Copy: drawCopy(); break;
        case Page::Console: drawConsole(); break;
        }

        const std::vector<SDL_FRect> rects = layout(v);
        for (size_t i = 0; i < v.size(); i++) {
            const bool on = int(i) == sel;
            glow[i % 8] += ((on ? 1.f : 0.f) - glow[i % 8]) * std::min(1.f, dt * 12);
            const float k = std::clamp((pageT - 0.05f * float(i)) * 6, 0.f, 1.f), a = 1 - (1 - k) * (1 - k);
            const SDL_FRect r = rects[i];
            bar(r, on, glow[i % 8], a);
            const float cx = r.x + r.w / 2 + (1 - a) * 40, cy = r.y + r.h / 2;
            if (on) words(v[i].text, cx, cy, r.h * 0.5f, r.w - 36, 1, 1, 1, a);
            else words(v[i].text, cx, cy, r.h * 0.5f, r.w - 36, 0.16f, 0.24f, 0.55f, a);
        }

        // footer: what the selected button does, or a message
        fill({0, kH - 108, kW, 108}, {0, 0, 0, 0.45f});
        gradient({0, kH - 109, kW, 2}, {0.1f, 0.6f, 1, 0}, {0.1f, 0.9f, 1, 0.8f}, {0.1f, 0.9f, 1, 0.8f}, {0.1f, 0.6f, 1, 0});
        const bool recent = t - statusT < 8;
        const std::string help = recent ? status : sel < int(v.size()) ? v[size_t(sel)].help : "";
        body().drawWrapped(help, 60, kH - 94, kW - 120, 0.92f, recent ? kGold : kWhite, 1, 29, 2);
        if (!discPath.empty()) body().draw(std::string(tr("Disque : ", "Disc: ")) + u8(pathU8(discPath).filename()), kW / 2, kH - 28, 0.7f, kDim, 1);
        if (present) SDL_RenderPresent(g_ren);
    }

    void drawMain() {
        if (!logo) {  // before a disc is chosen: the name in our own letters, and what is needed
            words("SONIC ADVENTURE 2", 340, 128, 34, 560, 1, 1, 1, 1);
            words("BATTLE", 340, 180, 34, 560, 1, 0.62f, 0.25f, 1);
            words("PS VITA", 340, 226, 22, 560, 0.45f, 0.85f, 1, 1);
        }
        if (haveArt) {
            const char* what = ready.ok ? tr("Le jeu est prêt.", "The game is ready.") : tr("Bon disque : version USA.", "Right disc: USA version.");
            body().draw(what, 351, 540, 1.0f, kGreen, 1);
        } else {
            const float x = 80, w = 520;
            float y = 292;
            panel({x - 24, y - 24, w + 48, 218});
            body().draw(tr("Il vous faut :", "You need:"), x, y, 1.0f, kGold);
            const char* need[] = {
                tr("L'image de votre disque du jeu, version USA (.iso ou .rvz)", "The image of your game disc, USA version (.iso, .rvz)"),
                tr("Une PS Vita avec le homebrew (HENkaku, h-encore) et VitaShell", "A PS Vita with homebrew (HENkaku, h-encore), VitaShell"),
                tr("1,6 Go libres sur sa carte, et 3 Go ici", "1.6 GB free on its card, and 3 GB here"),
                tr("Le fichier libshacccg.suprx sur la Vita (expliqué à la fin)", "The file libshacccg.suprx on the Vita (explained at the end)"),
            };
            y += 40;
            for (const char* s : need) {
                body().draw("-", x, y, 0.85f, kGold);
                y += float(body().drawWrapped(s, x + 20, y, w - 20, 0.85f, kWhite)) * 25.5f + 9;
            }
        }
        const std::string note = !kitOk ? tr("Le dossier « kit » est introuvable. Extrayez tout le fichier téléchargé dans un dossier, puis lancez l'installateur depuis ce dossier.",
                                             "The \"kit\" folder is missing. Extract everything you downloaded to a folder, then start the installer from that folder.")
                                        : discNote;
        if (!note.empty()) {
            panel({676, 540, 548, 66});
            const bool two = body().measure(note, 0.85f) > 520;  // (one line: larger, in the middle)
            body().drawWrapped(note, 690, two ? 545 : 559, 520, two ? 0.72f : 0.85f, kRed, 1, 28, 3);
        }
    }

    void drawPrepare() {
        const Engine::Status s = engine.status();
        const char* head = s.running  ? tr("Fabrication du jeu à partir de votre disque", "Making the game from your disc")
                           : s.done   ? tr("Le jeu est prêt", "The game is ready")
                           : s.cancelled ? tr("Annulé", "Cancelled")
                                         : tr("La préparation s'est arrêtée", "The preparation stopped");
        panel({230, 116, 820, 410});
        body().draw(head, kW / 2, 130, 1.1f, kWhite, 1);
        for (int i = 0; i < Engine::kSteps; i++) {
            const float y = 176 + float(i) * 32;
            const bool past = s.done || i < s.step, now = i == s.step && !s.done;
            const SDL_FColor c = past ? kGreen : now ? (s.running ? kGold : s.cancelled ? kDim : kRed) : kDim;
            body().draw(std::to_string(i + 1) + ".  " + Engine::stepName(i), 320, y, 0.9f, c);
            const std::string state = past ? tr("Fait", "Done") : !now ? "" : s.running ? std::to_string(int(s.stepFrac * 100)) + "%" : s.cancelled ? tr("Annulé", "Cancelled") : tr("Arrêté", "Stopped");
            body().draw(state, 960, y, 0.9f, c, 2);
        }
        if (s.failed) {
            body().drawWrapped(s.error, 260, 382, 760, 0.85f, kRed, 1, 29, 4);
            body().draw(std::string(tr("Détails : ", "Details: ")) + u8(data / "installer.log"), kW / 2, 498, 0.62f, kDim, 1);
            return;
        }
        if (!s.running && !s.done) return;
        body().draw(s.detail, kW / 2, 378, 0.75f, kDim, 1);
        progress({290, 408, 700, 32}, s.overall, 0.12f + 0.08f * std::sin(t * 4));
        body().draw(std::to_string(int(s.overall * 100)) + "%   " + fmtClock(s.elapsed) + (s.running ? fmtLeft(s.eta) : ""), kW / 2, 450, 0.9f, kWhite, 1);
        body().drawWrapped(!s.note.empty() ? s.note : tr("Vous pouvez continuer à utiliser l'ordinateur.", "You can go on using the computer."), 250, 484, 780, 0.75f, kDim, 1, 28, 1);
    }

    // The console, `scale` of its 960x430 picture, with what its screen shows; `press`: the button to press.
    void drawVita(float x, float y, float k, const Spot* press, const std::function<void(SDL_FRect)>& screen) {
        ui::draw(vita, {x, y, vita.w * k, vita.h * k});
        const SDL_FRect s{x + kVitaScreen.x * k, y + kVitaScreen.y * k, kVitaScreen.w * k, kVitaScreen.h * k};
        screen(s);
        if (press) {
            const float beat = 0.5f + 0.5f * std::sin(t * 6), r = (press->r * (1.5f + 0.35f * beat)) * k + 5;
            const float cx = x + press->x * k, cy = y + press->y * k;
            ui::draw(goldRing, {cx - r * 1.2f, cy - r * 1.2f, r * 2.4f, r * 2.4f}, 1, 1, 1, 0.75f + 0.25f * beat);
        }
    }
    // Lines of VitaShell's file list; `at`: the one selected.
    void fileList(SDL_FRect s, const char* path, const std::vector<std::string>& lines, int at) {
        fill(s, {0.05f, 0.06f, 0.10f, 1}), fill({s.x, s.y, s.w, 24}, {0.10f, 0.13f, 0.22f, 1});
        body().draw(path, s.x + 10, s.y + 3, 0.68f, kDim);
        for (size_t i = 0; i < lines.size(); i++) {
            const float y = s.y + 34 + float(i) * 25;
            if (int(i) == at) fill({s.x + 4, y - 2, s.w - 8, 24}, {0.15f, 0.45f, 0.95f, 0.45f + 0.15f * std::sin(t * 6)});
            body().draw(lines[i], s.x + 14, y, 0.72f, int(i) == at ? kWhite : kDim);
        }
    }

    void drawConnect() {
        panel({60, 128, 1160, 392});
        drawVita(84, 172, 0.62f, cards.empty() ? &kVitaSelect : nullptr, [&](SDL_FRect s) {
            if (cards.empty()) return fileList(s, "VitaShell", {"imc0:", "ur0:", "ux0:"}, 2);
            fill(s, {0.05f, 0.06f, 0.10f, 1});
            body().draw(tr("USB connecté", "USB connected"), s.x + s.w / 2, s.y + s.h / 2 - 12, 0.95f, kGreen, 1);
        });
        const float x = 712, w = 480;
        float y = 146;
        auto line = [&](int n, const char* s) {
            body().draw(std::to_string(n) + ".", x, y, 0.95f, kGold);
            y += float(body().drawWrapped(s, x + 30, y, w - 30, 0.95f, kWhite, 0, 28)) * 26.6f + 12;
        };
        line(1, tr("Branchez la PS Vita à l'ordinateur avec son câble USB.", "Connect the PS Vita to this computer with its USB cable."));
        line(2, tr("Sur la Vita, ouvrez VitaShell.", "On the Vita, open VitaShell."));
        line(3, tr("Appuyez sur SELECT : la Vita se met en mode USB.", "Press SELECT: the Vita goes into USB mode."));
        y += 4;
        if (!cards.empty()) {
            const Card& c = cards[0];
            body().drawWrapped((g_french ? "PS Vita trouvée : " : "PS Vita found: ") + c.name + ", " + std::to_string(c.free >> 20) + tr(" Mo libres.", " MB free."), x, y, w, 0.95f, kGreen);
            y += 56;
            if (c.hasGame)
                body().drawWrapped(tr("Le jeu y est déjà : il sera remplacé. Vos sauvegardes sont gardées.", "The game is already on it: it will be replaced. Your saves are kept."), x, y, w, 0.8f, kGold);
            return;
        }
        body().draw(std::string(tr("Recherche de la PS Vita", "Looking for the PS Vita")) + std::string(size_t(t * 2) % 4, '.'), x, y, 0.95f, kGold);
        y += 38;
        if (pageT > 15)
            body().drawWrapped(tr("Rien ne vient ? Si la Vita parle de FTP : START dans VitaShell, réglez « SELECT » sur USB. Avec une carte SD2Vita, choisissez-la aussi dans ces réglages (USB device).",
                                  "Nothing happens? If the Vita talks about FTP: press START in VitaShell and set the SELECT button to USB. With an SD2Vita card, choose it there too (USB device)."),
                               x, y, w, 0.72f, kDim, 0, 29);
    }

    void drawCopy() {
        const Copier::Status s = copier.status();
        if (s.done && !toFolder && !ejectTried) {  // once: so that the cable can be pulled safely
            ejectTried = true;
            ejected = ejectCard(target);
        }
        const char* head = s.running  ? (toFolder ? tr("Copie dans le dossier", "Copying to the folder") : tr("Copie sur la PS Vita", "Copying to the PS Vita"))
                           : s.done   ? tr("Tout est copié et vérifié", "Everything is copied and checked")
                           : s.cancelled ? tr("Copie annulée", "Copy cancelled")
                                         : tr("La copie s'est arrêtée", "The copy stopped");
        panel({230, 150, 820, 350});
        body().draw(head, kW / 2, 176, 1.15f, s.done ? kGreen : s.failed ? kRed : kWhite, 1);
        if (s.failed) {
            body().drawWrapped(s.error, 270, 250, 740, 0.95f, kRed, 1, 30, 5);
            return;
        }
        progress({290, 262, 700, 34}, s.frac, s.running ? 0.12f + 0.08f * std::sin(t * 4) : 0);
        if (s.running) {
            body().draw(s.detail, kW / 2, 226, 0.8f, kDim, 1);
            body().draw(std::to_string(int(s.frac * 100)) + "%   " + fmtClock(s.elapsed) + fmtLeft(s.eta), kW / 2, 312, 0.95f, kWhite, 1);
            if (!toFolder) body().draw(tr("Ne débranchez pas le câble et n'éteignez pas la Vita.", "Do not unplug the cable or turn the Vita off."), kW / 2, 372, 0.95f, kGold, 1);
            body().drawWrapped(tr("Chaque fichier est relu après la copie : c'est ce qui prend du temps, mais le jeu ne démarrera pas avec un fichier abîmé.",
                                  "Every file is read back after it is copied: it takes time, but the game would not start with a damaged file."),
                               270, 416, 740, 0.78f, kDim, 1, 29, 2);
        } else if (s.done) {
            if (toFolder)
                body().drawWrapped(tr("Copiez maintenant le contenu de ce dossier dans « ux0: », sur la carte de la Vita : le dossier « data » avec « data », « downloads » avec « downloads ».",
                                      "Now copy what is in this folder to \"ux0:\", on the Vita's card: \"data\" goes with \"data\", \"downloads\" with \"downloads\"."),
                                   270, 330, 740, 0.92f, kWhite, 1, 30, 4);
            else
                body().drawWrapped(ejected ? tr("La carte est éjectée : vous pouvez débrancher le câble.", "The card is ejected: you can unplug the cable.")
                                           : tr("Éjectez la carte de la Vita sur l'ordinateur avant de débrancher le câble.", "Eject the Vita's card on this computer before you unplug the cable."),
                                   270, 340, 740, 0.95f, ejected ? kWhite : kGold, 1, 30, 3);
        }
    }

    void drawConsole() {
        panel({60, 128, 1160, 392});
        const Spot* press[] = {&kVitaCircle, &kVitaCross, nullptr, nullptr};
        drawVita(84, 172, 0.62f, press[step], [&](SDL_FRect s) {
            if (step == 0) {
                fill(s, {0.05f, 0.06f, 0.10f, 1});
                body().draw(tr("USB connecté", "USB connected"), s.x + s.w / 2, s.y + s.h / 2 - 12, 0.95f, kGreen, 1);
            } else if (step == 1) {
                fileList(s, "ux0:downloads/", {"..", "sa2b_vita_play.vpk"}, 1);
            } else if (step == 2) {
                fileList(s, "ur0:data/", {"..", "libshacccg.suprx"}, 1);
            } else {
                gradient(s, {0.05f, 0.20f, 0.55f, 1}, {0.02f, 0.05f, 0.25f, 1}, {0.01f, 0.02f, 0.12f, 1}, {0.03f, 0.10f, 0.35f, 1});
                const float k = 92, cx = s.x + s.w / 2, cy = s.y + s.h / 2 - 8;
                ui::draw(ownBokeh[0], {cx - k * 0.75f, cy - k * 0.75f, k * 1.5f, k * 1.5f}, 1, 1, 1, 0.8f + 0.2f * std::sin(t * 5), SDL_BLENDMODE_ADD);
                if (logo) ui::draw(logo, {cx - k * 0.6f, cy - k * 0.52f, k * 1.2f, k * 1.2f});
                else words("SA2B", cx, cy, 20, k, 1, 1, 1, 1);
                body().draw("Sonic Adventure 2 Battle", cx, s.y + s.h - 30, 0.62f, kWhite, 1);
            }
        });
        const float x = 712, w = 480;
        body().draw(tr("Étape ", "Step ") + std::to_string(step + 1) + " / 4", x, 146, 0.8f, kDim);
        const char* head[] = {tr("Quitter le mode USB", "Leave USB mode"), tr("Installer le jeu", "Install the game"), tr("Le fichier de Sony", "Sony's file"), tr("Jouer !", "Play!")};
        body().draw(head[step], x, 174, 1.2f, kGold);
        const char* what[] = {
            tr("Débranchez le câble, puis appuyez sur ROND dans VitaShell pour quitter le mode USB.", "Unplug the cable, then press CIRCLE in VitaShell to leave USB mode."),
            tr("Dans VitaShell, ouvrez « ux0: », puis « downloads ». Placez-vous sur « sa2b_vita_play.vpk » et appuyez sur CROIX. Répondez oui aux questions.\nLe jeu apparaît ensuite sur l'écran d'accueil.",
               "In VitaShell, open \"ux0:\", then \"downloads\". Go to \"sa2b_vita_play.vpk\" and press CROSS. Say yes to the questions.\nThe game then appears on the home screen."),
            tr("Le jeu a besoin de « libshacccg.suprx », un fichier de Sony que nous n'avons pas le droit de fournir. Regardez s'il est déjà dans « ur0:data » : beaucoup de homebrews l'utilisent.\nS'il n'y est pas, l'application ShaRKF00D le "
               "récupère depuis votre console. Sans lui, le jeu se ferme tout de suite.",
               "The game needs \"libshacccg.suprx\", a file made by Sony that we are not allowed to provide. See if it is already in \"ur0:data\": many homebrew games use it.\nIf it is not, the app ShaRKF00D gets it from your own "
               "console. Without it, the game closes at once."),
            tr("Quittez VitaShell et lancez la bulle Sonic Adventure 2 Battle. Au premier lancement, choisissez les commandes qui vous conviennent.\nEn jeu, SELECT + L ouvre les réglages.\nPour plus de fluidité, installez PSVshell et réglez-le sur "
               "500 MHz.",
               "Leave VitaShell and start the Sonic Adventure 2 Battle bubble. The first time, choose the controls that suit you.\nIn the game, SELECT + L opens the settings.\nFor a smoother game, install PSVshell and set it to 500 MHz."),
        };
        body().drawWrapped(what[step], x, 222, w, 0.92f, kWhite, 0, 30);
    }

    void init() {
        const float c[3][3] = {{0.3f, 0.9f, 1}, {1, 0.35f, 0.55f}, {0.45f, 0.5f, 1}};
        for (int k = 0; k < 3; k++) ownBokeh[k] = makeTex(softRing(c[k][0], c[k][1], c[k][2]));
        goldRing = makeTex(softRing(1, 0.82f, 0.25f));
        vita = makeTex(vitaPicture());
        ownText.fromOwnFont();
        std::mt19937 rng(1234);
        std::uniform_real_distribution<float> u(0, 1);
        for (int i = 0; i < 34; i++)
            lights.push_back({u(rng) * kW, u(rng) * kH, (u(rng) - 0.5f) * 14, -6 - u(rng) * 16, 30 + u(rng) * u(rng) * 150, u(rng) * 6.28f, int(u(rng) * 3) % 3});
        std::error_code ec;
        kitOk = fs::exists(kit / "kit.txt", ec) && fs::exists(kit / "tools", ec);
        setDisc(discPath);
    }
    // Each frame: a finished preparation brings its art and the next step.
    void poll() {
        pollDialog();
        if (page == Page::Prepare && !engine.running() && engine.status().done) {
            refreshReady();
            if (!haveArt && ready.ok) loadArt(pathU8(ready.disc));
            if (ready.ok) go(Page::Connect);
        }
    }
};

fs::path findKit(const fs::path& base) {
    std::error_code ec;
    for (const fs::path& p : {base / "kit", base / "../Resources/kit", base / "../share/sa2b-installer/kit"})
        if (fs::exists(p / "kit.txt", ec)) return fs::weakly_canonical(p, ec);
    return base / "kit";
}
bool systemIsFrench() {
    int n = 0;
    bool fr = false;
    if (SDL_Locale** l = SDL_GetPreferredLocales(&n)) {
        fr = n > 0 && l[0]->language && !std::strcmp(l[0]->language, "fr");
        SDL_free(l);
    }
    return fr;
}

}  // namespace
}  // namespace installer

int main(int argc, char** argv) {
    using namespace installer;
    std::string shot, shotPage, lang, discArg, dataArg, kitArg, autoLog, autoCard;
    float shotTime = 2;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--shot") shot = next(), shotPage = next();
        else if (a == "--lang") lang = next();
        else if (a == "--disc") discArg = next();
        else if (a == "--data") dataArg = next();
        else if (a == "--kit") kitArg = next();
        else if (a == "--auto") autoLog = next(), autoCard = next();
        else if (a == "--time") shotTime = float(std::atof(next().c_str()));
    }
    SDL_SetAppMetadata("SA2B PS Vita Installer", "1.0.1", "org.sa2b.vita-installer");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "SA2B PS Vita", SDL_GetError(), nullptr);
        return 1;
    }
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);  // (no "insert a disk" window for an empty card reader)
#endif
    static App app;
    const char* base = SDL_GetBasePath();
    app.kit = kitArg.empty() ? findKit(pathU8(base ? base : ".")) : fs::absolute(pathU8(kitArg));
    if (!dataArg.empty()) app.data = fs::absolute(pathU8(dataArg));
#ifdef _WIN32
    else if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA")) app.data = fs::path(local) / "SA2B Vita Installer";
#endif
    else if (char* pref = SDL_GetPrefPath(nullptr, "SA2B Vita Installer")) app.data = pathU8(pref), SDL_free(pref);
    g_french = systemIsFrench();
    app.load();
    if (!lang.empty()) g_french = lang == "fr";
    if (!discArg.empty()) app.discPath = discArg == "none" ? "" : u8(fs::absolute(pathU8(discArg)));

    int w = 1280, h = 720;
    if (const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay()); dm && shot.empty()) {
        if (dm->h >= 1300) w = 1600, h = 900;
        else if (dm->w < 1366 || dm->h < 800) w = 1024, h = 576;
    }
    if (!SDL_CreateWindowAndRenderer("Sonic Adventure 2: Battle - PS Vita", w, h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (shot.empty() ? 0 : SDL_WINDOW_HIDDEN), &app.win, &g_ren)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "SA2B PS Vita", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetRenderVSync(g_ren, 1);
    SDL_SetRenderLogicalPresentation(g_ren, int(kW), int(kH), SDL_LOGICAL_PRESENTATION_LETTERBOX);
    app.init();

    if (!shot.empty()) {  // a picture of one page (checking the look)
        SDL_SetRenderVSync(g_ren, 0);
        if (shotPage == "prepare") app.prepare();
        else if (shotPage == "connect") app.go(Page::Connect);
        else if (shotPage.starts_with("copy")) app.toFolder = false, app.startCopy(pathU8(shotPage.substr(5)));
        else if (shotPage.starts_with("console")) app.console(std::atoi(shotPage.c_str() + 7));
        else app.sel = std::atoi(shotPage.c_str() + 4);
        if (shotPage == "prepare" || shotPage == "connect" || shotPage.starts_with("copy"))
            for (float s = 0; s < shotTime; s += 0.05f) app.frame(0.05f), SDL_Delay(50);
        else
            for (int i = 0; i < 60; i++) app.frame(1 / 30.f);
        app.frame(1 / 60.f, false);
        if (SDL_Surface* s = SDL_RenderReadPixels(g_ren, nullptr)) SDL_SaveBMP(s, shot.c_str()), SDL_DestroySurface(s);
        SDL_Quit();
        return 0;
    }

    // --auto: real clicks, sent through the window's own events
    std::ofstream autoOut;
    if (!autoLog.empty()) autoOut.open(pathU8(autoLog));
    float autoWait = 1;
    bool autoCopied = false;
    auto autopilot = [&](float dt) {
        if ((autoWait -= dt) > 0) return;
        autoWait = 0.7f;
        const std::vector<Item> v = app.items();
        int i = -1;
        std::string note;
        if (app.page == Page::Main) {
            if (autoCopied) i = int(v.size()) - 1;  // quit
            else if (app.rightDisc) i = 0;
        } else if (app.page == Page::Prepare) {
            const Engine::Status s = app.engine.status();
            if (s.failed) note = "failed: " + s.error, app.quit = true;
        } else if (app.page == Page::Connect) {
            if (app.cards.size() == 1 && app.cards[0].root == pathU8(autoCard)) i = 0;
        } else if (app.page == Page::Copy) {
            const Copier::Status s = app.copier.status();
            if (s.failed) note = "failed: " + s.error, app.quit = true;
            if (s.done && app.ejectTried) i = int(v.size()) - 1, autoCopied = true, note = app.ejected ? "copied, ejected" : "copied, not ejected";
        } else {
            i = int(v.size()) - 1;
        }
        if (!note.empty()) autoOut << note << std::endl;
        if (i < 0) return;
        const SDL_FRect r = app.layout(v)[size_t(i)];
        autoOut << "page " << int(app.page) << ": " << v[size_t(i)].text << std::endl;
        SDL_Event e{};
        e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        e.button.windowID = SDL_GetWindowID(app.win);
        e.button.button = SDL_BUTTON_LEFT, e.button.down = true, e.button.clicks = 1;
        SDL_RenderCoordinatesToWindow(g_ren, r.x + r.w / 2, r.y + r.h / 2, &e.button.x, &e.button.y);
        SDL_PushEvent(&e);
    };

    Uint64 last = SDL_GetTicksNS();
    float repeat = 0;
    int held = 0;
    while (!app.quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            SDL_ConvertEventToRenderCoordinates(g_ren, &e);
            auto under = [&](float x, float y) {
                const auto r = app.layout(app.items());
                for (size_t i = 0; i < r.size(); i++)
                    if (x >= r[i].x && x < r[i].x + r[i].w && y >= r[i].y && y < r[i].y + r[i].h) return int(i);
                return -1;
            };
            switch (e.type) {
            case SDL_EVENT_QUIT: app.quit = true; break;
            case SDL_EVENT_DROP_FILE:
                if (app.page == Page::Main && e.drop.data) app.setDisc(e.drop.data), app.save();
                break;
            case SDL_EVENT_KEY_DOWN:
                switch (e.key.key) {
                case SDLK_UP: case SDLK_LEFT: app.move(-1); break;
                case SDLK_DOWN: case SDLK_RIGHT: case SDLK_TAB: app.move(1); break;
                case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: if (!e.key.repeat) app.accept(); break;
                case SDLK_ESCAPE: case SDLK_BACKSPACE: if (!e.key.repeat) app.back(); break;
                default: break;
                }
                break;
            case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e.gdevice.which); break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                switch (e.gbutton.button) {
                case SDL_GAMEPAD_BUTTON_DPAD_UP: case SDL_GAMEPAD_BUTTON_DPAD_LEFT: app.move(-1); break;
                case SDL_GAMEPAD_BUTTON_DPAD_DOWN: case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: app.move(1); break;
                case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_START: app.accept(); break;
                case SDL_GAMEPAD_BUTTON_EAST: app.back(); break;
                default: break;
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (const int i = under(e.motion.x, e.motion.y); i >= 0) app.sel = i;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (e.button.button == SDL_BUTTON_LEFT)
                    if (const int i = under(e.button.x, e.button.y); i >= 0) app.sel = i, app.accept();
                break;
            default: break;
            }
        }
        const Uint64 now = SDL_GetTicksNS();
        const float dt = std::min(0.1f, float(now - last) / 1e9f);
        last = now;
        int dir = 0, count = 0;
        if (SDL_JoystickID* pads = SDL_GetGamepads(&count)) {
            for (int i = 0; i < count; i++)
                if (SDL_Gamepad* g = SDL_GetGamepadFromID(pads[i])) {
                    const int v = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY), x = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX);
                    if (v < -20000 || x < -20000) dir = -1;
                    else if (v > 20000 || x > 20000) dir = 1;
                }
            SDL_free(pads);
        }
        if (dir != held) held = dir, repeat = 0;
        if (dir && (repeat -= dt) <= 0) app.move(dir), repeat = 0.3f;
        app.poll();
        if (autoOut.is_open()) autopilot(dt);
        app.frame(dt);
        if (SDL_GetWindowFlags(app.win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) SDL_Delay(100);
    }
    app.save();
    app.engine.cancel(), app.copier.cancel();  // (both threads are waited for when they are destroyed)
    SDL_HideWindow(app.win);
    app.watcher.stop();
    while (app.engine.running() || app.copier.running()) SDL_Delay(20);
    SDL_Quit();
    return 0;
}
