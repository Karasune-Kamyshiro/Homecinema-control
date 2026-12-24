#!/bin/bash
# Erzeugt nach dem Bauen die Datei zum ersten Aufspielen per Kabel (Adresse 0x0).
# Fuer spaetere Updates ueber die Weboberflaeche reicht firmware/build/heimkino-esp.bin.
set -e
cd "$(dirname "$0")/../firmware/build"
python -m esptool --chip esp32s3 merge_bin -o heimkino-esp-komplett.bin \
    --flash_mode dio --flash_size 8MB @flash_args
ls -l heimkino-esp.bin heimkino-esp-komplett.bin
