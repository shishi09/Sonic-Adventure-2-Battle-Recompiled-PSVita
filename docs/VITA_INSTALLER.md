# The easy way: the installer page

**👉 [Open the installer](https://shishi09.github.io/Sonic-Adventure-2-Battle-Recompiled-PSVita/)**, on a computer, with **Edge** or **Chrome**.

It is a web page that does everything in [VITA.md](VITA.md) for you, inside your browser. There is nothing
to install on the computer and nothing to type.

[Français plus bas](#en-français)

**No game data and no game code is provided.** The page makes the game from **your own disc**, on your own
computer, and sends nothing anywhere. What it makes contains code translated from the game: keep it for
yourself, do not share it.

## You need

- a disc image of the **USA** version (`GSNE8P`): `.iso` or `.rvz`;
- a PS Vita that runs homebrew (HENkaku, h-encore), with [VitaShell](https://github.com/TheOfficialFloW/VitaShell),
  and 1.6 GB free on its card;
- `libshacccg.suprx`, a file made by Sony, in `ur0:data/` (many homebrew games use it; if you do not
  have it, the app ShaRKF00D gets it from your console);
- a computer with Edge or Chrome. It works hard for a few minutes: close the big programs first if it has
  8 GB of memory or less.

## Steps

1. **Drop your disc image** on the page.
2. **Prepare the game.** The page translates and compiles it. It takes a few minutes, more on an older
   computer. You can do something else, but keep the tab open.
3. **Copy to the Vita.** Connect the console by USB, open VitaShell and press SELECT. On the page, choose
   the Vita's drive and let the page write to it. Every file is read back to check it. Your saves are kept.
4. **Eject the Vita's card** on the computer, then unplug it.
5. **On the Vita**, the page shows what to press, up to the first launch.

## Good to know

- **Safari does not work:** it makes mistakes when it runs the page's tools. On a Mac, use Edge or Chrome.
- **Firefox was not tested.** It can't write to the Vita's card: the page would give you a `.zip` to copy there
  yourself (3.2 GB free are needed on the computer).
- **The game stays ready in your browser.** If you close the tab before the copy, choose the same disc again:
  there is nothing to do over. A button at the bottom of the first page deletes it.
- **Updating later:** come back to the same page, prepare and copy again. Your saves stay.
- **What was tested:** the whole way on a Windows PC with a real PS Vita. macOS and Linux were not tested with
  a real card yet, nor a computer with 8 GB of memory or less.

## If something goes wrong

The page says what is wrong. Open an [issue](https://github.com/shishi09/Sonic-Adventure-2-Battle-Recompiled-PSVita/issues)
with a picture of it, and the text under **Details to report the problem** when it is there.

- **The Vita's drive doesn't show up:** in VitaShell, press START and set the SELECT button to USB. With an
  SD2Vita card, choose it there too (USB device).
- **The game closes at once:** `libshacccg.suprx` is missing from `ur0:data/`.

---

# En français

**👉 [Ouvrir l'installateur](https://shishi09.github.io/Sonic-Adventure-2-Battle-Recompiled-PSVita/)**, sur un ordinateur, avec **Edge** ou **Chrome**.

C'est une page web qui fait à votre place tout ce qui est dans [VITA.md](VITA.md), dans votre navigateur. Il
n'y a rien à installer sur l'ordinateur et rien à taper.

**Aucune donnée et aucun code du jeu ne sont fournis.** La page fabrique le jeu à partir de **votre propre
disque**, sur votre ordinateur, et n'envoie rien. Le résultat contient du code traduit du jeu : gardez-le
pour vous, ne le partagez pas.

## Il vous faut

- l'image de votre disque, version **USA** (`GSNE8P`) : `.iso` ou `.rvz` ;
- une PS Vita avec le homebrew (HENkaku, h-encore) et [VitaShell](https://github.com/TheOfficialFloW/VitaShell),
  et 1,6 Go libres sur sa carte ;
- `libshacccg.suprx`, un fichier de Sony, dans `ur0:data/` (beaucoup de homebrews l'utilisent ; sinon
  l'application ShaRKF00D le récupère depuis votre console) ;
- un ordinateur avec Edge ou Chrome. Il va beaucoup travailler pendant quelques minutes : fermez d'abord les
  gros programmes s'il a 8 Go de mémoire ou moins.

## Étapes

1. **Déposez votre image de disque** sur la page.
2. **Préparez le jeu.** La page le traduit et le compile. Comptez quelques minutes, plus sur un ordinateur
   ancien. Vous pouvez faire autre chose, mais gardez l'onglet ouvert.
3. **Copiez sur la Vita.** Branchez la console en USB, ouvrez VitaShell et appuyez sur SELECT. Sur la page,
   choisissez le lecteur de la Vita et acceptez que la page y écrive. Chaque fichier est relu pour vérifier.
   Vos sauvegardes sont gardées.
4. **Éjectez la carte de la Vita** sur l'ordinateur, puis débranchez.
5. **Sur la Vita**, la page montre où appuyer, jusqu'au premier lancement.

## Bon à savoir

- **Safari ne marche pas :** il se trompe en exécutant les outils de la page. Sur Mac, utilisez Edge ou Chrome.
- **Firefox n'a pas été testé.** Il ne sait pas écrire sur la carte de la Vita : la page vous donnerait un `.zip`
  à y copier vous-même (il faut 3,2 Go libres sur l'ordinateur).
- **Le jeu reste prêt dans votre navigateur.** Si vous fermez l'onglet avant la copie, choisissez à nouveau le
  même disque : rien n'est à refaire. Un bouton en bas de la première page l'efface.
- **Pour une mise à jour :** revenez sur la même page, préparez et copiez à nouveau. Vos sauvegardes restent.
- **Ce qui a été testé :** tout le parcours sur un PC Windows avec une vraie PS Vita. macOS et Linux n'ont pas
  encore été testés avec une vraie carte, ni un ordinateur avec 8 Go de mémoire ou moins.

## En cas de problème

La page dit ce qui ne va pas. Ouvrez une [issue](https://github.com/shishi09/Sonic-Adventure-2-Battle-Recompiled-PSVita/issues)
avec une photo, et le texte de **Détails pour signaler le problème** quand il est là.

- **Le lecteur de la Vita n'apparaît pas :** dans VitaShell, appuyez sur START et réglez le bouton SELECT sur
  USB. Avec une carte SD2Vita, choisissez-la aussi à cet endroit (USB device).
- **Le jeu se ferme tout de suite :** `libshacccg.suprx` n'est pas dans `ur0:data/`.
