#!/bin/sh
# Installs the plugin and the camera library into Bambu Studio (Flatpak by
# default; pass Studio's data folder for another install), then start Studio.
# Bambu's own files there are kept once, in plugins-bambu-original/.
set -e
cd "$(dirname "$0")"
[ -f build/libbambu_networking.so ] || ./build.sh
D="${1:-$HOME/.var/app/com.bambulab.BambuStudio/config/BambuStudio}"
P="$D/plugins"
mkdir -p "$P/backup"
if [ ! -d "$D/plugins-bambu-original" ] && ls "$P"/*.so >/dev/null 2>&1; then
    cp -a "$P" "$D/plugins-bambu-original"
    echo "Bambu's files kept in $D/plugins-bambu-original"
fi
for d in "$P" "$P/backup"; do
    install -m 755 build/libbambu_networking.so "$d/libbambu_networking.so"
    install -m 755 build/libBambuSource.so "$d/libBambuSource.so"
done
echo "Installed in $P; (re)start Bambu Studio."
