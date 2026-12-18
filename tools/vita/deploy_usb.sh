#!/usr/bin/env bash
# Script de déploiement USB en un clic vers PS Vita (VitaShell mode USB)
# Usage : bash tools/vita/deploy_usb.sh [chemin_montage_vita]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

VITA="${1:-${VITA_MOUNT:-/Volumes/Untitled}}"
VPK_SRC="build/sa2b_vita.vpk"
SUPRX_DIR="build/vita_modules/suprx"
VPK_NAME="sa2b_vita.vpk"
MOD_DST="modules"
# Wave 64: SA2B_PLAY=1 deploys the play build (bubble SA2BVITA2, modules in ux0:data/sa2b/modules_play)
if [ "${SA2B_PLAY:-0}" = 1 ]; then
    VPK_SRC="build/sa2b_vita_play.vpk"
    SUPRX_DIR="build/vita_modules_play/suprx"
    VPK_NAME="sa2b_vita_play.vpk"
    MOD_DST="modules_play"
fi
ISO_SRC="disc/sa2b_usa.iso"

# 1. Vérifier que la PS Vita est bien montée via VitaShell USB
if [ ! -d "$VITA" ] || { [ ! -d "$VITA/VitaShell" ] && [ ! -d "$VITA/app" ]; }; then
    echo "Erreur : PS Vita introuvable dans '$VITA'." >&2
    echo "  -> Ouvrez VitaShell sur votre PS Vita, appuyez sur SELECT (mode USB)" >&2
    echo "     et vérifiez que le volume est monté dans /Volumes/Untitled." >&2
    exit 1
fi

# Vérifier la présence des artefacts locaux
if [ ! -f "$VPK_SRC" ]; then
    echo "Erreur : '$VPK_SRC' introuvable. Compilez d'abord le VPK (tools/vita/build_vita.sh)." >&2
    exit 1
fi

shopt -s nullglob
SUPRX_FILES=("$SUPRX_DIR"/*.suprx)
shopt -u nullglob
if [ "${#SUPRX_FILES[@]}" -eq 0 ]; then
    echo "Erreur : aucun module .suprx trouvé dans '$SUPRX_DIR'." >&2
    echo "  -> Lancez d'abord : bash tools/vita/build_suprx.sh --all" >&2
    exit 1
fi

echo "=== Déploiement SA2B Recompiled vers PS Vita ($VITA) ==="

# 2. Créer l'arborescence sur ux0:
mkdir -p "$VITA/downloads" \
         "$VITA/data/sa2b/$MOD_DST" \
         "$VITA/data/sa2b/saves"

# 3. Copier le VPK
echo "[1/3] Copie du VPK -> ux0:downloads/$VPK_NAME ..."
python3 tools/vita/card_copy.py copy "$VPK_SRC" "$VITA/downloads/$VPK_NAME"
VPK_SIZE="$(du -h "$VITA/downloads/$VPK_NAME" | awk '{print $1}')"

# 4. Synchroniser tous les modules .suprx
echo "[2/3] Synchronisation de ${#SUPRX_FILES[@]} modules .suprx -> ux0:data/sa2b/$MOD_DST/ ..."
rsync -rt --modify-window=2 --delete \
    --include='*.suprx' --exclude='*' \
    "$SUPRX_DIR/" "$VITA/data/sa2b/$MOD_DST/"
DST_SUPRX_COUNT="$(find "$VITA/data/sa2b/$MOD_DST" -maxdepth 1 -name '*.suprx' | wc -l | tr -d ' ')"
DST_SUPRX_SIZE="$(du -sh "$VITA/data/sa2b/$MOD_DST" | awk '{print $1}')"

# 5. Copier l'ISO uniquement si absent ou de taille différente
ISO_DST="$VITA/data/sa2b/sa2b_usa.iso"
ISO_STATUS=""
if [ ! -f "$ISO_SRC" ]; then
    echo "[3/3] Avertissement : '$ISO_SRC' introuvable localement, copie ISO ignorée."
    ISO_STATUS="Absent localement (non copié)"
else
    SRC_BYTES="$(stat -f%z "$ISO_SRC")"
    DST_BYTES=0
    if [ -f "$ISO_DST" ]; then
        DST_BYTES="$(stat -f%z "$ISO_DST")"
    fi
    if [ "$SRC_BYTES" -eq "$DST_BYTES" ]; then
        ISO_SIZE="$(ls -lh "$ISO_DST" | awk '{print $5}')"
        echo "[3/3] ISO déjà présent et identique ($ISO_SIZE), copie ignorée."
        ISO_STATUS="Déjà à jour ($ISO_SIZE, non recopié)"
    else
        echo "[3/3] Copie de l'ISO (~1,4 Go) -> ux0:data/sa2b/sa2b_usa.iso ..."
        cp -f "$ISO_SRC" "$ISO_DST"
        ISO_SIZE="$(ls -lh "$ISO_DST" | awk '{print $5}')"
        ISO_STATUS="Copié ($ISO_SIZE)"
    fi
fi

# 6. Vider les buffers disque avant déconnexion USB
echo "Synchronisation des tampons disque (sync)..."
find "$VITA/downloads" "$VITA/data/sa2b" "$VITA/data/sa2b/$MOD_DST" -maxdepth 1 -name '._*' -delete 2>/dev/null || true
sync

# 7. Wave 64 : vérifier ce qui est vraiment sur la carte. Un cmp juste après la copie lit le cache de
#    macOS, pas la carte (un VPK tronqué à 32 Ko l'a passé le 2026-12-11) : démonter, remonter, comparer.
echo "Vérification sur la carte (démontage/remontage du volume)..."
DEV="$(diskutil info "$VITA" | awk -F': *' '/Device Identifier/{print $2}')"
# (macOS sometimes refuses at first, e.g. "Simulators are still shutting down": retry)
for try_n in 1 2 3 4 5 6; do
    diskutil unmount "$VITA" >/dev/null 2>&1 && break
    # (Never "diskutil unmount force": VitaShell then closes its USB connection and the card is gone.)
    [ "$try_n" -eq 6 ] && { echo "ERREUR : impossible de démonter $VITA pour vérifier la carte (fermez les fenêtres Finder sur la carte, puis relancez)" >&2; exit 1; }
    sleep 5
done
diskutil mount "$DEV" >/dev/null
BAD=0
python3 tools/vita/card_copy.py cmp "$VPK_SRC" "$VITA/downloads/$VPK_NAME" || { echo "ERREUR : le VPK sur la carte diffère de $VPK_SRC" >&2; BAD=1; }
for f in "${SUPRX_FILES[@]}"; do
    python3 tools/vita/card_copy.py cmp "$f" "$VITA/data/sa2b/$MOD_DST/$(basename "$f")" || { echo "ERREUR : $(basename "$f") diffère sur la carte" >&2; BAD=1; }
done
if [ "$BAD" -ne 0 ]; then
    echo "Déploiement INCOMPLET : relancez le script." >&2
    exit 1
fi
echo "Carte vérifiée : VPK et ${#SUPRX_FILES[@]} modules identiques."

# Wave 71 : le 2026-12-12, un VPK vérifié ici était tronqué à 288 Ko une fois la Vita rebranchée.
# SA2B_EJECT=1 (dernier déploiement de la série) démonte la carte pour que tout soit écrit avant ROND.
if [ "${SA2B_EJECT:-0}" = 1 ]; then
    sync
    for try_n in 1 2 3 4 5 6; do
        diskutil unmount "$VITA" >/dev/null 2>&1 && break
        [ "$try_n" -eq 6 ] && { echo "ERREUR : carte non éjectée, éjectez-la dans le Finder avant ROND" >&2; exit 1; }
        sleep 5
    done
    echo "Carte éjectée."
fi

echo ""
echo "================================================================"
echo "  Déploiement terminé avec succès !"
echo "================================================================"
echo "  VPK        : ux0:downloads/$VPK_NAME ($VPK_SIZE)"
echo "  Modules    : ux0:data/sa2b/$MOD_DST/ ($DST_SUPRX_COUNT fichiers .suprx, $DST_SUPRX_SIZE)"
echo "  Sauvegardes: ux0:data/sa2b/saves/ (prêt)"
echo "  ISO disque : ux0:data/sa2b/sa2b_usa.iso -> $ISO_STATUS"
echo "================================================================"
echo "  Prochaine étape sur la PS Vita :"
echo "    1. Appuyez sur ROND dans VitaShell pour déconnecter l'USB"
echo "    2. Installez ux0:downloads/$VPK_NAME puis lancez la bulle !"
echo "================================================================"
