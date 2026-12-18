#!/bin/bash
# Add the edit-journal KiCad 11 build to this desktop: a kicad-ej11 command, menu entries and a
# desktop icon.  Install the build first:
#   cd build/docker11 && DESTDIR=$HOME/.local/opt/kicad-ej11 ninja install/strip   (in the image)

set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
PREFIX=${KICAD_EJ11_PREFIX:-$HOME/.local/opt/kicad-ej11/usr/local}
BIN="$HOME/.local/bin"
APPS="$HOME/.local/share/applications"
ICON="$PREFIX/share/icons/hicolor/scalable/apps"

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

entry kicad-ej11 "KiCad 11 (Edit Journal)" kicad kicad "KiCad 11 with the edit journal and agent API"
entry kicad-ej11-eeschema "Schematic Editor 11 (Edit Journal)" eeschema eeschema "KiCad 11 schematic editor"
entry kicad-ej11-pcbnew "PCB Editor 11 (Edit Journal)" pcbnew pcbnew "KiCad 11 PCB editor"

if [ -d "$HOME/Desktop" ]; then
    install -m 755 "$APPS/kicad-ej11.desktop" "$HOME/Desktop/kicad-ej11.desktop"

    # XFCE runs a desktop launcher without a prompt only once its checksum is recorded.
    gio set -t string "$HOME/Desktop/kicad-ej11.desktop" metadata::xfce-exe-checksum \
        "$(sha256sum "$HOME/Desktop/kicad-ej11.desktop" | cut -d' ' -f1)" 2>/dev/null || true
fi

command -v update-desktop-database >/dev/null && update-desktop-database "$APPS" 2>/dev/null || true

echo "Installed: $BIN/kicad-ej11, menu entries in $APPS"
