#!/usr/bin/env bash
# Builds Greyvox and installs it for this user only. No root. ./install.sh --remove takes it out (your saved voices stay).
set -eu; cd "$(dirname "$(readlink -f "$0")")"
D="$HOME/.local/share/greyvox"; B="$HOME/.local/bin/greyvox"; A="$HOME/.local/share/applications/io.github.synthalorian.Greyvox.desktop"
I="$HOME/.local/share/icons/hicolor/scalable/apps/greyvox.svg"
if [ "${1:-}" = --remove ]; then
  rm -f "$B" "$A" "$I" "$D"/{greyvox,greyvox-engine,presets.json}; rmdir "$D" 2>/dev/null || true; echo "Removed."; exit
fi
make
mkdir -p "$D" "$(dirname "$B")" "$(dirname "$A")" "$(dirname "$I")"
install -m755 greyvox greyvox-engine "$D/"; install -m644 presets.json "$D/"; install -m644 greyvox.svg "$I"
ln -sfn "$D/greyvox" "$B"
cat > "$A" <<D
[Desktop Entry]
Type=Application
Name=Greyvox
Comment=Character voices for roleplay
Exec=$B
Icon=greyvox
Categories=AudioVideo;Audio;
Keywords=voice;changer;microphone;
D
echo "Installed. Open Greyvox from the menu, or run: greyvox"
