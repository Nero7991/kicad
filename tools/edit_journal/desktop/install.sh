#!/bin/bash
# Add the edit-journal KiCad 11 build to this desktop.  Install the build first:
#   cd build/docker11 && DESTDIR=$HOME/.local/opt/kicad-ej11 ninja install/strip   (in the image)
#
# Usage: install.sh [--default | --remove-default]
#   (no option)       a kicad-ej11 command, menu entries and a desktop icon
#   --default         also make this build the user's default KiCad: kicad, eeschema, pcbnew,
#                     gerbview, pl_editor, pcb_calculator and kicad-cli in ~/.local/bin run it,
#                     the KiCad menu entries and file associations open it, and a system KiCad
#                     stays available as kicad10 / kicad10-cli and a "KiCad 10" menu entry
#   --remove-default  undo --default

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=${KICAD_EJ11_PREFIX:-$HOME/.local/opt/kicad-ej11/usr/local}
BIN="$HOME/.local/bin"
APPS="$HOME/.local/share/applications"
ICON="$PREFIX/share/icons/hicolor/scalable/apps"
SYSAPPS=/usr/share/applications
MODE=${1:-}

PROGRAMS="kicad eeschema pcbnew gerbview pl_editor pcb_calculator kicad-cli"

# Menu entries this build takes over: desktop file id, program, icon, name.
OVERRIDES=(
    "org.kicad.kicad kicad kicad KiCad 11"
    "org.kicad.eeschema eeschema eeschema KiCad 11 Schematic Editor (Standalone)"
    "org.kicad.pcbnew pcbnew pcbnew KiCad 11 PCB Editor (Standalone)"
    "org.kicad.gerbview gerbview gerbview KiCad 11 Gerber Viewer"
    "org.kicad.pcbcalculator pcb_calculator pcbcalculator KiCad 11 PCB Calculator"
)

refresh()
{
    command -v update-desktop-database >/dev/null && update-desktop-database "$APPS" 2>/dev/null || true
}

remove_default()
{
    for program in $PROGRAMS; do
        if [ -L "$BIN/$program" ] && [ "$(readlink "$BIN/$program")" = "$BIN/kicad-ej11" ]; then
            rm "$BIN/$program"
        fi
    done

    rm -f "$BIN/kicad10" "$BIN/kicad10-cli" "$APPS/kicad10.desktop"

    for line in "${OVERRIDES[@]}"; do
        read -r id _ <<< "$line"

        if grep -q '^X-KiCad-EJ11=true' "$APPS/$id.desktop" 2>/dev/null; then
            rm "$APPS/$id.desktop"
        fi
    done
}

if [ "$MODE" = --remove-default ]; then
    remove_default
    refresh
    echo "Removed the default-KiCad links and menu overrides; the kicad-ej11 command remains."
    exit 0
fi

if [ -n "$MODE" ] && [ "$MODE" != --default ]; then
    echo "usage: $0 [--default | --remove-default]" >&2
    exit 2
fi

mkdir -p "$BIN" "$APPS"
install -m 755 "$HERE/kicad-ej11" "$BIN/kicad-ej11"

entry()
{
    local id=$1 name=$2 program=$3 icon=$4 comment=$5

    cat > "$APPS/$id.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=$name
Comment=$comment
Exec=$BIN/kicad-ej11 $program %f
Icon=$ICON/$icon.svg
Terminal=false
Categories=Development;Electronics;
StartupNotify=true
DESKTOP
}

if [ "$MODE" = --default ]; then
    # The overrides below replace these entries, so drop them to avoid duplicates in the menu.
    rm -f "$APPS/kicad-ej11.desktop" "$APPS/kicad-ej11-eeschema.desktop" "$APPS/kicad-ej11-pcbnew.desktop"

    for program in $PROGRAMS; do
        if [ -e "$BIN/$program" ] && [ ! -L "$BIN/$program" ]; then
            echo "install.sh: $BIN/$program exists and is not a link; left alone" >&2
            continue
        fi

        ln -sfn "$BIN/kicad-ej11" "$BIN/$program"
    done

    # The system KiCad, by an unambiguous name.
    if [ -x /usr/bin/kicad ]; then
        ln -sfn /usr/bin/kicad "$BIN/kicad10"
        ln -sfn /usr/bin/kicad-cli "$BIN/kicad10-cli"

        cat > "$APPS/kicad10.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=KiCad 10
Comment=The packaged KiCad from /usr/bin
Exec=/usr/bin/kicad %f
Icon=kicad
Terminal=false
Categories=Development;Electronics;
StartupNotify=true
DESKTOP
    fi

    # Same desktop file ids as the system entries, so these win in the menu and for file types.
    for line in "${OVERRIDES[@]}"; do
        read -r id program icon name <<< "$line"
        sys="$SYSAPPS/$id.desktop"
        mime=""

        if [ -f "$sys" ]; then
            mime=$(grep -m1 '^MimeType=' "$sys" || true)
        fi

        {
            echo "[Desktop Entry]"
            echo "Type=Application"
            echo "Name=$name"
            echo "Comment=KiCad 11 with the edit journal and agent API"
            echo "Exec=$BIN/kicad-ej11 $program %f"
            echo "Icon=$ICON/$icon.svg"
            echo "Terminal=false"
            echo "Categories=Development;Electronics;"
            echo "StartupNotify=true"
            [ -n "$mime" ] && echo "$mime"
            echo "X-KiCad-EJ11=true"
        } > "$APPS/$id.desktop"
    done
else
    entry kicad-ej11 "KiCad 11 (Edit Journal)" kicad kicad "KiCad 11 with the edit journal and agent API"
    entry kicad-ej11-eeschema "Schematic Editor 11 (Edit Journal)" eeschema eeschema "KiCad 11 schematic editor"
    entry kicad-ej11-pcbnew "PCB Editor 11 (Edit Journal)" pcbnew pcbnew "KiCad 11 PCB editor"
fi

if [ -d "$HOME/Desktop" ]; then
    entry kicad-ej11-desktop "KiCad 11" kicad kicad "KiCad 11 with the edit journal and agent API"
    install -m 755 "$APPS/kicad-ej11-desktop.desktop" "$HOME/Desktop/kicad-ej11.desktop"
    rm "$APPS/kicad-ej11-desktop.desktop"

    # XFCE runs a desktop launcher without a prompt only once its checksum is recorded.
    gio set -t string "$HOME/Desktop/kicad-ej11.desktop" metadata::xfce-exe-checksum \
        "$(sha256sum "$HOME/Desktop/kicad-ej11.desktop" | cut -d' ' -f1)" 2>/dev/null || true
fi

refresh

echo "Installed: $BIN/kicad-ej11, menu entries in $APPS"

if [ "$MODE" = --default ]; then
    echo "Default KiCad is now this build; the system KiCad is kicad10 / kicad10-cli."
fi
