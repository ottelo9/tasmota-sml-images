#!/usr/bin/env bash
# Sets up a fresh Tasmota base folder and copies this repo's overlay over it.
#   ./setup_base_vm.sh /path/to/tasmota-sml-images
# Base = arendst/Tasmota development at the commit gemu merged last (see CLAUDE.md).
set -euo pipefail

SHA=f65945e255232c164fb843a9f5e5d0e24e08bb49   # Tasmota 16.1.0.1
NAME=Tasmota-16.1.0.1
OVL="${1:?Pfad zur tasmota-sml-images Repo angeben}"
DEST="$HOME/$NAME"

[ -f "$OVL/platformio_tasmota_cenv.ini" ] || { echo "Kein Overlay in $OVL"; exit 1; }
[ -e "$DEST" ] && { echo "$DEST gibt es schon - umbenennen oder loeschen, dann neu starten"; exit 1; }

cd "$HOME"
echo "== Lade Tasmota ${SHA:0:9}"
wget -q -O "$NAME.zip" "https://github.com/arendst/Tasmota/archive/$SHA.zip"
unzip -q "$NAME.zip"
mv "Tasmota-$SHA" "$NAME"
rm "$NAME.zip"

echo "== Kopiere Overlay"
cp -r "$OVL/tasmota/." "$DEST/tasmota/"
cp -r "$OVL/lib/." "$DEST/lib/"
cp "$OVL/platformio_tasmota_cenv.ini" "$OVL/safeboot_alias.py" "$OVL/sort_firmware.py" "$OVL/ccache_wrapper.py" "$DEST/"

grep -q "image_name\[64\]" "$DEST/tasmota/tasmota.ino" && echo "   tasmota.ino ok (image_name[64])"
grep -q "TASMOTA_VERSION = 0x10010001" "$DEST/tasmota/include/tasmota_version.h" && echo "   Version 16.1.0.1 ok"
echo "== Fertig: $DEST"
echo "   cd $DEST && pio run -e tasmota32c3_ottelo_tc"
