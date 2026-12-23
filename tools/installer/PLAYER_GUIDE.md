# The PS Vita installer

A window that does everything in [VITA.md](../../docs/VITA.md) for you, on macOS and Linux. Nothing to
type, nothing else to install.

**Windows: coming soon.** Windows 11's Smart App Control blocks some of its unsigned tools; the Windows
steps below are for when it is released.

[Français plus bas](#en-français)

**No game data and no game code is provided.** The installer makes the game from **your own disc**, on
your own computer. What it makes contains code translated from the game: keep it for yourself, do not
share it.

## You need

- a disc image of the **USA** version (`GSNE8P`): `.iso` or `.rvz`;
- a PS Vita that runs homebrew (HENkaku, h-encore), with [VitaShell](https://github.com/TheOfficialFloW/VitaShell),
  and 1.6 GB free on its card;
- `libshacccg.suprx`, a file made by Sony, in `ur0:data/` (many homebrew games use it; if you do not
  have it, the app ShaRKF00D gets it from your console);
- 3 GB free on the computer while it works.

## Steps

1. **Start the installer.** It is not signed by a paid certificate, so your system warns you the first
   time:
   - Windows: extract the whole `.zip` first, then open `SA2B Vita Installer.exe`. On the blue screen,
     **More info**, then **Run anyway**;
   - macOS (15 or later, Apple Silicon): open it once, close the warning, then **System Settings > Privacy &
     Security > Open Anyway**;
   - Linux (64-bit PC; Ubuntu 22.04, Debian 12, SteamOS 3 or later): make the `.AppImage` executable (Properties > Permissions), then open it.
2. **CHOOSE THE DISC**: your `.iso` or `.rvz`.
3. **PREPARE THE GAME**: the installer translates and compiles the game. It takes a few minutes, more
   on an older computer.
4. **COPY TO THE VITA**: connect the console by USB, open VitaShell, press SELECT. The installer finds
   the card, copies everything to the right place, and reads it back to check it. Your saves are kept.
5. **On the Vita**: the installer shows what to press, up to the first launch.

No USB? **TO A FOLDER** makes a folder laid out like the card, to send by FTP.

## If something goes wrong

The installer says what is wrong in its window. The details are in `installer.log`:

- Windows: `%LOCALAPPDATA%\SA2B Vita Installer`
- macOS: `~/Library/Application Support/SA2B Vita Installer`
- Linux: `~/.local/share/SA2B Vita Installer`

That folder also holds the game it made (about 50 MB, and 1.4 GB more if your disc image was an
`.rvz`). You can delete it once the game is on the Vita.

---

# En français

Une fenêtre qui fait à votre place tout ce qui est dans [VITA.md](../../docs/VITA.md), sur macOS et
Linux. Rien à taper, rien d'autre à installer.

**Windows : bientôt.** Le Contrôle intelligent des applications de Windows 11 bloque certains de ses
outils non signés ; les étapes Windows ci-dessous serviront à sa sortie.

**Aucune donnée et aucun code du jeu ne sont fournis.** L'installateur fabrique le jeu à partir de
**votre propre disque**, sur votre ordinateur. Le résultat contient du code traduit du jeu : gardez-le
pour vous, ne le partagez pas.

## Il vous faut

- l'image de votre disque, version **USA** (`GSNE8P`) : `.iso` ou `.rvz` ;
- une PS Vita avec le homebrew (HENkaku, h-encore) et [VitaShell](https://github.com/TheOfficialFloW/VitaShell),
  et 1,6 Go libres sur sa carte ;
- `libshacccg.suprx`, un fichier de Sony, dans `ur0:data/` (beaucoup de homebrews l'utilisent ; sinon
  l'application ShaRKF00D le récupère depuis votre console) ;
- 3 Go libres sur l'ordinateur pendant la préparation.

## Étapes

1. **Lancez l'installateur.** Il n'est pas signé avec un certificat payant, donc votre système vous
   avertit la première fois :
   - Windows : extrayez d'abord tout le `.zip`, puis ouvrez `SA2B Vita Installer.exe`. Sur l'écran
     bleu : **Informations complémentaires**, puis **Exécuter quand même** ;
   - macOS (15 ou plus récent, Apple Silicon) : ouvrez-le une fois, fermez l'avertissement, puis **Réglages Système >
     Confidentialité et sécurité > Ouvrir quand même** ;
   - Linux (PC 64 bits ; Ubuntu 22.04, Debian 12, SteamOS 3 ou plus récent) : rendez le fichier `.AppImage` exécutable (Propriétés > Permissions), puis ouvrez-le.
2. **CHOISIR LE DISQUE** : votre `.iso` ou `.rvz`.
3. **PRÉPARER LE JEU** : l'installateur traduit et compile le jeu. Comptez quelques minutes, plus sur un
   ordinateur ancien.
4. **COPIER SUR LA VITA** : branchez la console en USB, ouvrez VitaShell, appuyez sur SELECT.
   L'installateur trouve la carte, copie tout au bon endroit et relit pour vérifier. Vos sauvegardes
   sont gardées.
5. **Sur la Vita** : l'installateur montre où appuyer, jusqu'au premier lancement.

Pas d'USB ? **DANS UN DOSSIER** crée un dossier rangé comme la carte, à envoyer par FTP.

## En cas de problème

L'installateur dit ce qui ne va pas dans sa fenêtre. Le détail est dans `installer.log` (dossiers
indiqués plus haut). Ce dossier contient aussi le jeu fabriqué : vous pouvez le supprimer une fois le
jeu sur la Vita.
