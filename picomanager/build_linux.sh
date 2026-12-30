#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$DIR"

VENV="$DIR/.build_venv"
if [ ! -d "$VENV" ]; then
    python3 -m venv "$VENV"
fi

"$VENV/bin/pip" install --quiet --upgrade pip
"$VENV/bin/pip" install --quiet -r requirements.txt

# Remove artefato antigo --onefile para liberar o caminho dist/PicoManager/ (--onedir)
if [ -f "$DIR/dist/PicoManager" ]; then
    rm -f "$DIR/dist/PicoManager"
fi

EXTRA_ARGS=()
if [ -f "$DIR/../sd-forensic/target/release/sd-forensic" ]; then
    EXTRA_ARGS+=(--add-binary "../sd-forensic/target/release/sd-forensic:.")
fi

"$VENV/bin/pyinstaller" \
    --noconfirm \
    --clean \
    --onedir \
    --contents-directory picostation_files \
    --windowed \
    --hidden-import=PIL._tkinter_finder \
    --icon=assets/icon.ico \
    --add-data "assets/icon.png:assets" \
    --add-data "assets/cheats_db.zip:assets" \
    --add-data "assets/redump_psx_dat.zip:assets" \
    ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} \
    --name PicoManager \
    app.py

chmod +x "$DIR/dist/PicoManager/PicoManager"

rm -f "$DIR/dist/PicoManager_linux.zip"
( cd "$DIR/dist" && zip -r -q PicoManager_linux.zip PicoManager )

echo "Linux bundle built: $DIR/dist/PicoManager/PicoManager ($(du -sh "$DIR/dist/PicoManager" | cut -f1))"
echo "Linux zip built: $DIR/dist/PicoManager_linux.zip ($(du -h "$DIR/dist/PicoManager_linux.zip" | cut -f1))"
