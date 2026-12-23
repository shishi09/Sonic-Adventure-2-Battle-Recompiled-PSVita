// The page: one path, from the disc to the game on the Vita. The work itself is done by prepare-worker.js (check and
// translate), engine.js with tool-worker.js (compile, link, pack) and copy-worker.js (the card).
import { build } from "./engine.js";
import { LoadError, loadTools, discModule, poolSize, Pool } from "./tools.js";
import { saveReady, loadReady, keptFor, dropAll, dropZip } from "./ready.js";

const $ = s => document.querySelector(s);
let french = (localStorage.getItem("lang") ?? navigator.language).startsWith("fr");
const tr = (fr, en) => french ? fr.replace(/« /g, "«\u00a0").replace(/ ([»:;!?%])/g, "\u00a0$1") : en;
const esc = s => String(s).replace(/[&<>"]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);
const mb = n => Math.round(n / 1048576);

const canWrite = "showDirectoryPicker" in window;  // Chrome, Edge and their family
const missing = !("DecompressionStream" in window && "WebAssembly" in window && navigator.storage?.getDirectory && CSS.supports("width: 1cqw"));
// (Safari gets the compiler wrong: false results, or the page dies. See tools/web/README.md)
const safari = /AppleWebKit\//.test(navigator.userAgent) && !/Chrom(e|ium)\//.test(navigator.userAgent);
const phone = navigator.userAgentData?.mobile ?? /Android|iPhone|iPad/.test(navigator.userAgent);

// The state of the page. disc: null or {file, ok, why}; ready: null or {vpk, modules, same, checked}
export const app = {
    page: "disc", disc: null, ready: null, note: "", kept: null, log: [], fail: null,
    step: 0, frac: 0, detail: "", began: 0, card: null, copy: null,
    chooseDisc, prepare, copyTo, go,
};
const log = line => app.log.push(line);

// How long each step takes, in parts of the whole (measured)
const kSteps = [
    { name: () => tr("Télécharger les outils", "Downloading the tools"), part: 3 },
    { name: () => tr("Vérifier votre disque", "Checking your disc"), part: 3 },
    { name: () => tr("Lire le programme du jeu", "Reading the game's program"), part: 1 },
    { name: () => tr("Traduire le programme", "Translating the program"), part: 9 },
    { name: () => tr("Compiler pour la PS Vita", "Compiling for the PS Vita"), part: 80 },
    { name: () => tr("Assembler les niveaux", "Putting the levels together"), part: 3 },
    { name: () => tr("Créer le fichier à installer", "Making the file to install"), part: 1 },
];
const kCompile = 4;
const overall = () => kSteps.reduce((a, s, i) => a + (i < app.step ? s.part : i === app.step ? s.part * app.frac : 0), 0) / 100;

function setStep(step, frac, detail = "") {
    if (step !== app.step) app.began = performance.now();
    Object.assign(app, { step, frac, detail });
    refresh();
}
function timeLeft() {
    const t = (performance.now() - app.began) / 1000;
    if (app.step < kCompile) return tr("quelques minutes au total", "a few minutes in all");
    if (app.step > kCompile) return tr("presque fini", "almost done");
    if (app.frac < 0.04 || t < 8) return tr("calcul du temps restant", "working out the time left");
    const left = t * (1 - app.frac) / app.frac + 15;
    return left < 60 ? tr("moins d'une minute", "less than a minute left") : tr(`encore ${Math.round(left / 60)} min environ`, `about ${Math.round(left / 60)} min left`);
}

// --- the disc

const answer = (worker, message) => new Promise(ok => {
    worker.onmessage = ({ data }) => { if (data.step === undefined && data.frac === undefined) ok(data); else worker.onprogress?.(data); };
    worker.onerror = e => ok({ error: "crash", log: e.message ?? "" });
    worker.postMessage(message);
});
const worker = name => new Worker(new URL(`./${name}-worker.js`, import.meta.url), { type: "module" });

async function chooseDisc(file) {
    if (!file || app.page !== "disc" || missing || phone || safari) return;
    app.disc = { file, ok: false, why: "" }, app.ready = null, app.note = "", app.fail = null;
    if (/\.(zip|7z|rar)$/i.test(file.name)) {
        app.disc.why = tr("C'est une archive. Extrayez-la d'abord, puis choisissez le fichier .iso ou .rvz.", "This is an archive. Extract it first, then choose the .iso or .rvz file.");
        return render();
    }
    const w = worker("prepare"), r = await answer(w, { look: file, disc: await discModule() });
    w.terminate();
    if (app.disc?.file !== file) return;
    app.disc.why = r.id === "GSNE8P" ? "" :
        r.id === "GSNP8P" ? tr("C'est la version européenne. Il faut la version USA (GSNE8P).", "This is the European version. The USA version is needed (GSNE8P).") :
        r.id === "GSNJ8P" ? tr("C'est la version japonaise. Il faut la version USA (GSNE8P).", "This is the Japanese version. The USA version is needed (GSNE8P).") :
        r.error === "damaged" || r.error === "truncated" ? tr("Cette image de disque est abîmée ou incomplète.", "This disc image is damaged or incomplete.") :
        tr("Ce fichier n'est pas l'image du disque de Sonic Adventure 2: Battle (USA).", "This file is not a disc image of Sonic Adventure 2: Battle (USA).");
    app.disc.ok = !app.disc.why;
    if (app.disc.ok) {
        const version = (await (await fetch("bin/files.json")).json().catch(() => ({}))).version;
        app.ready = await loadReady(file, version);
    }
    render();
}

// --- the preparation

async function prepare() {
    if (!app.disc?.ok) return;
    const { file } = app.disc, t0 = performance.now();
    let pool, w, lock;
    app.log = [], app.fail = null, app.note = "", app.ready = null, app.step = -1;
    setStep(0, 0);
    go("prepare");
    try {
        lock = await navigator.wakeLock?.request("screen").catch(() => null);  // (a computer asleep doesn't compile)
        log(`${navigator.userAgent}, ${navigator.hardwareConcurrency} threads, ${navigator.deviceMemory ?? "?"} GB`);
        const [tools, disc] = await Promise.all([loadTools((f, got, total) => setStep(0, f, `${mb(got)} / ${mb(total)} ${tr("Mo", "MB")}`)), discModule()]);
        log(`tools ${tools.version}: ${((performance.now() - t0) / 1000).toFixed(1)} s`);
        const { translate, ...programs } = tools.programs;
        const kit = new Map([["kit/kit.txt", tools.kit.get("kit.txt")], ...["names.txt", "patchpoints.txt"].map(n => ["work/cfg/" + n, tools.kit.get("cfg/" + n)])]);
        w = worker("prepare");
        w.onprogress = m => setStep(1 + m.step, m.frac, m.detail);
        const r = await answer(w, { file, disc, translate, kit, french });
        w.terminate();  // (gives its memory back)
        log((r.log ?? "").trim());
        if (r.error) throw r.error === "crash" ? new Error(r.log) : Object.assign(new Error(r.error), { told: true });
        app.note = r.note;
        log(`translated: ${((performance.now() - t0) / 1000).toFixed(1)} s, ${mb(r.memory)} MB`);
        pool = new Pool(programs, tools.kit, poolSize());
        log(`${pool.workers.length} compilers at once`);
        const steps = { compile: 4, modules: 5, package: 6 };
        app.ready = await build({ pool, kit: tools.kit, gen: r.gen, art: r.art, log, on: (s, f, d) => setStep(steps[s], f, d) });
        log(`done: ${((performance.now() - t0) / 1000).toFixed(1)} s`);
        app.kept = await saveReady(file, tools.version, app.ready) ? file.name : null;
        setStep(kSteps.length, 0);
    } catch (e) {
        log(String(e.log ?? "") + "\n" + (e.stack ?? e));
        app.fail = e.told ? e.message : e instanceof LoadError ? tr("Les outils n'ont pas pu être téléchargés. Vérifiez la connexion à Internet, puis réessayez.", "The tools couldn't be downloaded. Check the Internet connection, then try again.") :
            e.crashed || /memory/i.test(e.message) ? tr("Il n'y a plus assez de mémoire sur cet ordinateur. Fermez les autres onglets et programmes, puis réessayez.", "This computer ran out of memory. Close the other tabs and programs, then try again.") :
            tr("Un outil s'est arrêté : ", "A tool stopped: ") + e.message;
    } finally {
        w?.terminate();
        pool?.end();
        lock?.release();
    }
    render();
}

// --- the card

async function looksLikeVita(root) {
    const has = n => root.getDirectoryHandle(n).then(() => true, () => false);
    if (!await has("app")) return false;
    return (await Promise.all(["appmeta", "license", "VitaShell", "user", "patch", "tai"].map(has))).some(Boolean);
}
async function pickCard() {
    let root;
    try {
        root = await showDirectoryPicker({ id: "vita", mode: "readwrite" });
    } catch (e) {
        if (e.name !== "AbortError") app.copy = { error: tr("Le navigateur a refusé ce dossier : ", "The browser refused this folder: ") + e.message }, render();
        return;
    }
    if (await looksLikeVita(root)) return copyTo(root);
    app.copy = { other: root };
    render();
}
async function copyTo(root, plain = false) {
    const w = worker("copy"), lock = await navigator.wakeLock?.request("screen").catch(() => null);
    app.copy = { running: true, frac: 0, what: "", name: "", plain, zip: !root, worker: w, began: performance.now() };
    render();
    w.onprogress = m => { Object.assign(app.copy, m); refresh(); };
    const r = await answer(w, { root, plain, file: app.disc.file, disc: await discModule(), modules: app.ready.modules, vpk: app.ready.vpk });
    w.terminate();
    lock?.release();
    const seconds = (performance.now() - app.copy.began) / 1000;
    log(`copy: ${seconds.toFixed(1)} s ${JSON.stringify({ ...r, log: undefined })}`);
    app.copy = r.done ? { done: true, plain, folder: root?.name, ...r } : r.cancelled ? null : { error: copyError(r, !root) };
    if (r.error) log(r.log);
    if (r.done && r.zip) offerZip();
    render();
}
function copyError(r, zip) {
    if (r.error === "QuotaExceededError") return zip ? tr("Pas assez de place sur cet ordinateur : il faut 3,2 Go libres.", "Not enough room on this computer: 3.2 GB are needed.")
        : tr("Pas assez de place sur la carte : il faut 1,6 Go libres.", "Not enough room on the card: 1.6 GB are needed.");
    if (r.error === "NotAllowedError") return tr("Le navigateur n'a pas le droit d'écrire sur la carte. Recommencez et acceptez sa question.", "The browser isn't allowed to write to the card. Try again and say yes to its question.");
    if (r.message === "different") return r.file + tr(" : le fichier relu sur la carte est différent. La carte est peut-être abîmée.", ": what was read back from the card is different. The card may be damaged.");
    if (r.message === "source" || r.error === "NotReadableError") return tr("Le fichier du disque ne se lit plus. A-t-il été déplacé ?", "The disc file can't be read any more. Was it moved?");
    return tr("La carte ne répond plus. Vérifiez le câble et que VitaShell est toujours en mode USB, puis réessayez.", "The card stopped answering. Check the cable, and that VitaShell is still in USB mode, then try again.");
}
async function offerZip() {
    const h = await (await navigator.storage.getDirectory()).getFileHandle("sa2b_vita.zip");
    const a = Object.assign(document.createElement("a"), { href: URL.createObjectURL(await h.getFile()), download: "sa2b_vita.zip" });
    a.click();
}

// --- what is on screen

const spots = (...on) => { for (const e of document.querySelectorAll("#spots *")) e.classList.toggle("on", on.includes(e.dataset.spot)); };
const bar = (act, text, more = "") => `<button class="bar ${more}" data-act="${act}">${text}</button>`;
const journal = () => app.log.length ? `<details><summary>${tr("Détails pour signaler le problème", "Details to report the problem")}</summary><pre>${esc(app.log.join("\n").slice(-12000))}</pre></details>` : "";
const toCopy = () => bar("connect", canWrite ? tr("Copier sur la Vita", "Copy to the Vita") : tr("Récupérer le jeu", "Get the game"));
const zipNote = () => canWrite ? "" : `<p class="note small">${tr("Ce navigateur ne sait pas écrire sur la carte de la Vita : à la fin, il vous donnera un fichier .zip à y copier vous-même. Avec <b>Chrome</b> ou <b>Edge</b>, la copie est automatique.",
    "This browser can't write to the Vita's card: at the end, it will give you a .zip file to copy there yourself. With <b>Chrome</b> or <b>Edge</b>, the copy is automatic.")}</p>`;

const pages = {
    disc() {
        const d = app.disc, file = d && esc(d.file.name);
        spots();
        const title = `<h1>Sonic Adventure 2 Battle<small>${tr("sur votre PS Vita", "on your PS Vita")}</small></h1>`;
        if (missing || phone || safari) return [`${title}<p class="note">${phone ? tr("Ouvrez cette page sur un ordinateur, avec Chrome ou Edge.", "Open this page on a computer, with Chrome or Edge.") :
            safari ? tr("Safari ne peut pas fabriquer le jeu : il se trompe en exécutant nos outils. Ouvrez cette page avec <b>Chrome</b> ou <b>Edge</b>.", "Safari can't make the game: it makes mistakes when it runs our tools. Open this page with <b>Chrome</b> or <b>Edge</b>.") : tr("Ce navigateur est trop ancien pour cette page. Utilisez une version récente de Chrome ou Edge.", "This browser is too old for this page. Use a recent version of Chrome or Edge.")}</p>`, `<b>${safari && !phone ? tr("Avec Chrome ou Edge", "With Chrome or Edge") : tr("Sur ordinateur", "On a computer")}</b>`];
        const start = !d?.ok ? "" : app.ready
            ? `<p class="good">${tr("Le jeu est déjà prêt pour ce disque.", "The game is already prepared for this disc.")}</p><div class="row">${toCopy()}${bar("prepare", tr("Refaire", "Prepare again"), "quiet")}</div>`
            : `<p class="good">${tr("Bon disque : version USA.", "Right disc: USA version.")}</p>${bar("prepare", tr("Préparer le jeu", "Prepare the game"))}<p class="dim small">${tr("L'ordinateur va travailler plusieurs minutes. Vous pouvez faire autre chose, mais gardez cet onglet ouvert.", "The computer will work for several minutes. You can do something else, but keep this tab open.")}</p>`;
        return [`${title}
            <p>${tr("Cette page fabrique le jeu à partir de votre disque, puis le copie sur la carte de la console. Il n'y a rien à installer sur l'ordinateur.", "This page makes the game from your own disc, then copies it to the console's card. There is nothing to install on the computer.")}</p>
            ${d?.why ? `<p class="note bad">${d.why}</p>` : start || `<div><h3>${tr("Il vous faut", "You need")}</h3><ul class="need">
                <li>${tr("L'image de votre disque du jeu, version USA (.iso ou .rvz)", "The image of your game disc, USA version (.iso or .rvz)")}</li>
                <li>${tr("Une PS Vita avec le homebrew (HENkaku, h-encore) et VitaShell", "A PS Vita with homebrew (HENkaku, h-encore) and VitaShell")}</li>
                <li>${tr("1,6 Go libres sur sa carte", "1.6 GB free on its card")}</li>
                <li>${tr("Le fichier libshacccg.suprx sur la Vita (expliqué à la fin)", "The file libshacccg.suprx on the Vita (explained at the end)")}</li></ul></div>`}
            ${!d && app.kept ? `<p class="note small">${tr(`Le jeu est déjà prêt dans ce navigateur : choisissez à nouveau <b>${esc(app.kept)}</b> pour passer à la copie.`, `The game is already prepared in this browser: choose <b>${esc(app.kept)}</b> again to go on to the copy.`)}</p>` : ""}
            ${zipNote()}`,
        `<button data-act="choose"><b>${d?.ok ? "✓" : tr("Déposez votre disque", "Drop your disc here")}</b><span>${d?.ok ? file : tr("ou cliquez pour choisir le fichier", "or click to choose the file")}</span>${d ? `<span class="dim">${tr("changer de disque", "change the disc")}</span>` : ""}</button>`];
    },
    prepare() {
        const done = !!app.ready, bad = !!app.fail;
        spots();
        return [`<h2 class="${bad ? "bad" : ""}">${bad ? tr("La préparation s'est arrêtée", "The preparation stopped") : done ? tr("Le jeu est prêt", "The game is ready") : tr("Fabrication du jeu à partir de votre disque", "Making the game from your disc")}</h2>
            <ol class="steps">${kSteps.map((s, i) => `<li data-step="${i}"><span>${s.name()}</span><span></span></li>`).join("")}</ol>
            ${bad ? `<p class="note bad">${esc(app.fail)}</p>` : app.note ? `<p class="dim small">${esc(app.note)}</p>` : done ? "" : `<p class="dim small">${tr("Vous pouvez continuer à utiliser l'ordinateur. Gardez cet onglet ouvert.", "You can go on using the computer. Keep this tab open.")}</p>`}
            ${bad ? `<div class="row">${bar("prepare", tr("Réessayer", "Try again"))}${bar("disc", tr("Changer de disque", "Change the disc"), "quiet")}</div>${journal()}` : done ? toCopy() : bar("disc", tr("Annuler", "Cancel"), "quiet")}`,
        done ? `<b>${tr("Prêt !", "Ready!")}</b><span>${tr("Il reste à le copier sur la console.", "Now it goes to the console.")}</span>` : bad ? `<b>${tr("Arrêté", "Stopped")}</b>`
            : `<b class="huge" id="pct"></b><div class="meter"><i></i></div><span id="left"></span>`];
    },
    copy() {
        const c = app.copy, sure = `<p class="gold">${tr("Ne débranchez pas le câble et n'éteignez pas la Vita.", "Do not unplug the cable or turn the Vita off.")}</p>`;
        if (c?.running) {
            spots();
            return [`<h2>${c.zip ? tr("Création du fichier .zip", "Making the .zip file") : c.plain ? tr("Copie dans le dossier", "Copying to the folder") : tr("Copie sur la PS Vita", "Copying to the PS Vita")}</h2>${c.zip || c.plain ? "" : sure}
                <p class="dim small">${c.zip ? "" : tr("Chaque fichier est relu après la copie : cela prend du temps, mais le jeu ne démarrerait pas avec un fichier abîmé.", "Every file is read back after the copy: it takes time, but the game wouldn't start with a damaged file.")}</p>
                <p class="dim small" id="name"></p>${bar("stopcopy", tr("Annuler", "Cancel"), "quiet")}`, `<b class="huge" id="pct"></b><div class="meter"><i></i></div><span id="left"></span>`];
        }
        if (c?.done) {
            spots();
            const next = bar("console", tr("Et maintenant, sur la Vita", "Now, on the Vita"));
            const into = `<ol class="todo"><li>${c.zip ? tr("Le navigateur enregistre « sa2b_vita.zip » (1,5 Go). Extrayez-le.", "The browser is saving \"sa2b_vita.zip\" (1.5 GB). Extract it.") : tr(`Ouvrez le dossier « ${esc(c.folder)} ».`, `Open the folder "${esc(c.folder)}".`)}</li>
                <li>${tr("Branchez la Vita avec son câble USB, ouvrez VitaShell et appuyez sur SELECT.", "Connect the Vita with its USB cable, open VitaShell and press SELECT.")}</li>
                <li>${tr("Copiez les dossiers « data » et « downloads » à la racine de la carte de la Vita, puis éjectez-la.", "Copy the folders \"data\" and \"downloads\" to the root of the Vita's card, then eject it.")}</li></ol>
                <p class="note small">${tr("La carte a déjà un dossier « data » : il faut <b>fusionner</b> les deux. Sur Mac, ne choisissez jamais « Remplacer » : les données de vos autres jeux seraient effacées.", "The card already has a \"data\" folder: the two must be <b>merged</b>. On a Mac, never choose \"Replace\": it would erase your other games' data.")}</p>`;
            return [`<h2>${c.zip ? tr("Votre fichier est prêt", "Your file is ready") : tr("Tout est copié et vérifié", "Everything is copied and checked")}</h2>
                ${c.zip ? `${into}<button class="bar quiet" data-act="zipagain">${tr("L'enregistrer à nouveau", "Save it again")}</button>`
                    : c.plain ? into : `<p class="gold">${tr("Éjectez la carte de la Vita sur l'ordinateur avant de débrancher le câble.", "Eject the Vita's card on this computer before you unplug the cable.")}</p>
                    <p class="dim small">${tr("Windows : clic droit sur le lecteur, puis « Éjecter ». Mac : la flèche à côté de son nom dans le Finder.", "Windows: right-click the drive, then \"Eject\". Mac: the arrow beside its name in the Finder.")}</p>`}${next}`,
            `<b>${c.zip ? tr("Prêt !", "Ready!") : tr("Copié !", "Copied!")}</b><span>${c.zip ? "" : tr(`${c.copied} fichiers copiés, ${c.already} déjà là`, `${c.copied} files copied, ${c.already} already there`)}</span>`];
        }
        const wrong = c?.error ? `<p class="note bad">${esc(c.error)}</p>` : c?.other ? `<div class="note"><p>${tr(`« ${esc(c.other.name)} » n'est pas la carte d'une PS Vita : le dossier « app » n'y est pas.`, `"${esc(c.other.name)}" is not a PS Vita's card: it has no "app" folder.`)}</p><button class="bar quiet" data-act="anyway">${tr("Copier quand même dans ce dossier", "Copy to this folder anyway")}</button></div>` : "";
        if (!canWrite) {
            spots();
            return [`<h2>${tr("Récupérer le jeu", "Get the game")}</h2>${wrong}<p>${tr("Ce navigateur ne sait pas écrire sur la carte de la Vita. Il peut vous donner un fichier .zip à y copier vous-même.", "This browser can't write to the Vita's card. It can give you a .zip file to copy there yourself.")}</p>
                ${bar("zip", tr("Créer le fichier .zip", "Make the .zip file"))}<p class="dim small">${tr("Il faut 3,2 Go libres sur l'ordinateur. Avec Chrome ou Edge, la copie est automatique.", "3.2 GB free are needed on the computer. With Chrome or Edge, the copy is automatic.")}</p>${c?.error ? journal() : ""}`, `<b>.zip</b>`];
        }
        spots("select");
        return [`<h2>${tr("Brancher la Vita", "Connect the Vita")}</h2>${wrong}<ol class="todo">
                <li>${tr("Branchez la PS Vita à l'ordinateur avec son câble USB.", "Connect the PS Vita to this computer with its USB cable.")}</li>
                <li>${tr("Sur la Vita, ouvrez VitaShell, puis appuyez sur SELECT : elle se met en mode USB.", "On the Vita, open VitaShell, then press SELECT: it goes into USB mode.")}</li>
                <li>${tr("Cliquez ci-dessous, choisissez le lecteur de la Vita, puis acceptez que la page y écrive.", "Click below, choose the Vita's drive, then let the page write to it.")}</li></ol>
            ${bar("pick", tr("Choisir la carte de la Vita", "Choose the Vita's card"))}
            <p class="dim small">${tr("Le lecteur ne vient pas ? Si la Vita parle de FTP : START dans VitaShell, réglez « SELECT » sur USB. Avec une carte SD2Vita, choisissez-la aussi dans ces réglages (USB device). Vos sauvegardes sont gardées.",
                "The drive doesn't show up? If the Vita mentions FTP: START in VitaShell, set \"SELECT\" to USB. With an SD2Vita card, choose it there too (USB device). Your saves are kept.")}</p>${c?.error ? journal() : ""}`,
        `<b>USB</b><span>${tr("VitaShell, puis SELECT", "VitaShell, then SELECT")}</span>`];
    },
    console() {
        spots("circle", "cross");
        return [`<h2>${tr("Sur la Vita", "On the Vita")}</h2><ol class="todo">
            <li><div><h3>${tr("Quitter le mode USB", "Leave USB mode")}</h3>${tr("Débranchez le câble, puis appuyez sur ROND dans VitaShell.", "Unplug the cable, then press CIRCLE in VitaShell.")}</div></li>
            <li><div><h3>${tr("Installer le jeu", "Install the game")}</h3>${tr("Ouvrez « ux0: », puis « downloads ». Placez-vous sur « sa2b_vita_play.vpk », appuyez sur CROIX et répondez oui.", "Open \"ux0:\", then \"downloads\". Go to \"sa2b_vita_play.vpk\", press CROSS and say yes.")}</div></li>
            <li><div><h3>${tr("Le fichier de Sony", "Sony's file")}</h3>${tr("Le jeu a besoin de « libshacccg.suprx », que nous n'avons pas le droit de fournir. Regardez s'il est dans « ur0:data ». Sinon, l'application ShaRKF00D le récupère depuis votre console. Sans lui, le jeu se ferme tout de suite.", "The game needs \"libshacccg.suprx\", which we are not allowed to provide. See if it is in \"ur0:data\". If not, the app ShaRKF00D gets it from your own console. Without it, the game closes at once.")}</div></li>
            <li><div><h3>${tr("Jouer !", "Play!")}</h3>${tr("Lancez la bulle Sonic Adventure 2 Battle. La première fois, choisissez les commandes qui vous conviennent. En jeu, SELECT + L ouvre les réglages. Pour plus de fluidité, installez PSVshell et réglez-le sur 500 MHz.", "Start the Sonic Adventure 2 Battle bubble. The first time, choose the controls that suit you. In the game, SELECT + L opens the settings. For a smoother game, install PSVshell and set it to 500 MHz.")}</div></li></ol>
            ${bar("connect", tr("Revenir à la copie", "Back to the copy"), "quiet")}`,
        `<b>${tr("Bon jeu !", "Have fun!")}</b><span>${tr("Tout se passe maintenant sur la console.", "The rest happens on the console.")}</span>`];
    },
};

let shown;
export function render() {
    document.documentElement.lang = french ? "fr" : "en";
    const [text, screen] = pages[app.page]();
    $("#text").innerHTML = text, $("#screen").innerHTML = screen;
    $("#text").classList.toggle("enter", shown !== app.page), shown = app.page;
    const names = [tr("Disque", "Disc"), tr("Préparation", "Preparing"), tr("Copie", "Copying"), tr("Sur la Vita", "On the Vita")], at = Object.keys(pages).indexOf(app.page);
    $("#stages").innerHTML = names.map((n, i) => `<li class="${i < at ? "past" : i === at ? "now" : ""}"${i === at ? ' aria-current="step"' : ""}>${n}</li>`).join("");
    $("#lang").textContent = french ? "English" : "Français";
    $("#foot").innerHTML = `<span>${tr("Votre disque reste sur cet ordinateur : la page n'envoie rien.", "Your disc stays on this computer: the page sends nothing.")}</span>
        <span>${tr("Projet de fan, sans lien avec SEGA ni Sony.", "A fan project, not affiliated with SEGA or Sony.")}</span>
        <a href="https://github.com/shishi09/Sonic-Adventure-2-Battle-Recompiled-PSVita">${tr("Code source", "Source code")}</a><a href="licenses/README.txt">${tr("Licences", "Licences")}</a>
        ${app.kept && app.page === "disc" ? `<button data-act="forget">${tr("Effacer le jeu gardé dans ce navigateur", "Delete the game kept in this browser")}</button>` : ""}`;
    refresh();
}
// The figures alone: called many times a second
function refresh() {
    let f = 0, left = "", title = "Sonic Adventure 2 Battle, PS Vita";
    if (app.page === "prepare" && !app.fail) f = Math.min(1, overall()), left = timeLeft();
    if (app.page === "copy" && app.copy?.running) {
        const c = app.copy, t = (performance.now() - c.began) / 1000, s = t * (1 - c.frac) / (c.frac || 1);
        f = c.frac;
        left = f < 0.03 || t < 5 ? "" : s < 60 ? tr("moins d'une minute", "less than a minute left") : tr(`encore ${Math.round(s / 60)} min environ`, `about ${Math.round(s / 60)} min left`);
        const what = { copy: tr("copie de ", "copying "), check: tr("vérification de ", "checking "), already: tr("déjà sur la carte ? ", "already on the card? "), zip: "" }[c.what] ?? "";
        if ($("#name")) $("#name").textContent = what + c.name;
    }
    if ($("#pct")) {
        $("#pct").textContent = `${Math.floor(f * 100)}%`, $("#left").textContent = left, $("#screen .meter").style.setProperty("--f", f);
        title = `${Math.floor(f * 100)}% ${title}`;
    }
    document.title = title;
    for (const li of document.querySelectorAll("[data-step]")) {
        const i = +li.dataset.step, now = i === app.step;
        li.className = i < app.step ? "past" : now ? (app.fail ? "bad" : "now") : "";
        li.style.setProperty("--f", app.frac);
        li.lastChild.textContent = i < app.step ? tr("fait", "done") : !now ? "" : app.fail ? tr("arrêté", "stopped") : app.detail && i !== 1 && i !== 3 ? app.detail : `${Math.floor(app.frac * 100)}%`;
    }
}
function go(page) { app.page = page; render(); scrollTo(0, 0); }

const acts = {
    choose: () => $("#file").click(),
    prepare,
    connect: () => { if (!app.copy?.done) app.copy = null; go("copy"); },
    pick: pickCard,
    anyway: () => copyTo(app.copy.other, true),
    zip: () => copyTo(null),
    zipagain: offerZip,
    stopcopy: () => app.copy.worker.postMessage("cancel"),
    console: () => go("console"),
    disc: () => app.fail || app.ready ? go("disc") : location.reload(),  // (stops everything that runs)
    forget: async () => { await dropAll(); app.kept = null; render(); },
};
addEventListener("click", e => { const b = e.target.closest?.("[data-act]"); if (b) acts[b.dataset.act](); });
$("#lang").onclick = () => { french = !french; localStorage.setItem("lang", french ? "fr" : "en"); render(); };
$("#file").onchange = e => { chooseDisc(e.target.files[0]); e.target.value = ""; };
addEventListener("dragover", e => { e.preventDefault(); document.body.classList.add("drop"); });
addEventListener("dragleave", e => { if (!e.relatedTarget) document.body.classList.remove("drop"); });
addEventListener("drop", e => { e.preventDefault(); document.body.classList.remove("drop"); chooseDisc(e.dataTransfer.files[0]); });
addEventListener("beforeunload", e => { if ((app.page === "prepare" && !app.ready && !app.fail) || app.copy?.running) e.preventDefault(); });

const colours = ["#4de6ff", "#ff5a8c", "#7380ff"];
$("#lights").innerHTML = Array.from({ length: 16 }, (_, i) => {
    const r = Math.random, d = 40 + r() * r() * 260;
    return `<i style="left:${r() * 100}%;top:${r() * 100}%;width:${d}px;height:${d}px;color:${colours[i % 3]};--dx:${r() * 160 - 80}px;--dy:${-40 - r() * 160}px;animation-duration:${14 + r() * 20}s;animation-delay:-${r() * 20}s"></i>`;
}).join("");
render();
dropZip();
keptFor().then(n => { app.kept = n; if (n && app.page === "disc") render(); });
