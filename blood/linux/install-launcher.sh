#!/bin/sh
# Adds Bloody Teams with its logo to the app menu of the current user. The desktop finds the
# window's symbol through this entry too. Build the program first.
set -eu

here=$(cd -- "$(dirname -- "$0")/.." && pwd)
program="$here/out/bloody-teams"
data="${XDG_DATA_HOME:-$HOME/.local/share}"

if [ ! -x "$program" ]; then
    echo "Build out/bloody-teams first, see README.md" >&2
    exit 1
fi

mkdir -p "$data/applications" "$data/icons/hicolor/256x256/apps" "$data/icons/hicolor/scalable/apps"
cp "$here/assets/bloody-teams-256.png" "$data/icons/hicolor/256x256/apps/bloody-teams.png"
cp "$here/assets/bloody-teams.svg" "$data/icons/hicolor/scalable/apps/bloody-teams.svg"
cat > "$data/applications/bloody-teams.desktop" <<ENTRY
[Desktop Entry]
Type=Application
Name=Bloody Teams
Comment=Teams client written in Blood, with demo data
Exec="$program"
Icon=bloody-teams
StartupNotify=false
StartupWMClass=bloody-teams
Categories=Network;InstantMessaging;
ENTRY
echo "Bloody Teams is in the app menu"
