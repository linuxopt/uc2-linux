#!/usr/bin/env bash
# Installs game art the user supplies (never shipped in the AppImage or the
# repository) and a local desktop entry that uses it.
#
#   scripts/install-art.sh ICON.png [PATH/TO/UC2-Native-x86_64.AppImage]
#
# The icon goes to $XDG_DATA_HOME/uc2-native/art/icon.png, where the launcher
# picks it up as its window icon and Play-tab logo. With an AppImage path, a
# desktop entry is written to $XDG_DATA_HOME/applications/uc2-native.desktop
# so the app menu shows the game with that icon.
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 ]]; then
  echo "usage: $0 ICON.png [APPIMAGE]" >&2
  exit 2
fi
icon="$1"
if [[ ! -f "$icon" ]]; then
  echo "error: $icon: no such file" >&2
  exit 1
fi
if ! file --brief --mime-type -- "$icon" | grep -qx 'image/png'; then
  echo "error: $icon is not a PNG image" >&2
  exit 1
fi

data="${XDG_DATA_HOME:-$HOME/.local/share}"
art="$data/uc2-native/art"
mkdir -p -- "$art"
if [[ -e "$art/icon.png" && "$(realpath -- "$icon")" == "$(realpath -- "$art/icon.png")" ]]; then
  echo "icon already installed at $art/icon.png"
else
  install -m 0644 -- "$icon" "$art/icon.png"
  echo "installed $art/icon.png"
fi

if [[ $# -eq 2 ]]; then
  appimage="$(realpath -- "$2")"
  if [[ ! -x "$appimage" ]]; then
    echo "error: $appimage is not an executable AppImage" >&2
    exit 1
  fi
  apps="$data/applications"
  mkdir -p -- "$apps"
  # Desktop-entry Exec quoting: wrap in double quotes, escape \ " ` $.
  exec_q="$(printf '%s' "$appimage" | sed -e 's/[\\"`$]/\\&/g')"
  cat >"$apps/uc2-native.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Unreal Championship 2
GenericName=UC2 Native
Comment=Unreal Championship 2, recompiled for Linux from your own disc
Exec="$exec_q"
Icon=$art/icon.png
Terminal=false
Categories=Game;
StartupWMClass=uc2-launcher
EOF
  chmod 0644 "$apps/uc2-native.desktop"
  command -v update-desktop-database >/dev/null && update-desktop-database "$apps" >/dev/null 2>&1 || true
  echo "installed $apps/uc2-native.desktop"
fi
