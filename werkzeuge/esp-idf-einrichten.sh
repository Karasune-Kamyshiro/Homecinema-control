#!/bin/bash
# Richtet die Build-Umgebung fuer die Firmware ein (Linux):
#   ESP-IDF 5.4.1 + die beiden fremden Komponenten in genau den getesteten Staenden.
# Aufruf: werkzeuge/esp-idf-einrichten.sh [Zielordner, Standard ~/esp]
# Danach bauen:  . ~/esp/env.sh && cd firmware && idf.py set-target esp32s3 build
set -e
ZIEL=${1:-$HOME/esp}
REPO=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$ZIEL" && cd "$ZIEL"

if [ ! -d esp-idf ]; then
    git clone --depth 1 -b v5.4.1 --recurse-submodules --shallow-submodules \
        https://github.com/espressif/esp-idf.git
fi
export IDF_TOOLS_PATH="$ZIEL/tools"
mkdir -p "$IDF_TOOLS_PATH"
python3 esp-idf/tools/idf_tools.py install --targets=esp32s3
# --no-constraints: falls dl.espressif.com nicht erreichbar ist
touch "$IDF_TOOLS_PATH/espidf.constraints.v5.4.txt"
python3 esp-idf/tools/idf_tools.py install-python-env --no-constraints

cat > env.sh <<EOT
export IDF_TOOLS_PATH=$ZIEL/tools
export IDF_PATH=$ZIEL/esp-idf
export IDF_COMPONENT_MANAGER=0   # Komponenten liegen in firmware/components
. \$IDF_PATH/export.sh >/dev/null 2>&1
EOT

# esp_tinyusb 3.0.1 (mit TinyUSB 0.21.0~6) aus espressif/esp-usb
KOMP="$REPO/firmware/components"
mkdir -p "$KOMP"
if [ ! -d "$KOMP/esp_tinyusb" ]; then
    rm -rf /tmp/esp-usb
    git clone -q https://github.com/espressif/esp-usb.git /tmp/esp-usb
    git -C /tmp/esp-usb checkout -q 20e7eed267766602fd7bf9026044dce4aab9ee8d
    git -C /tmp/esp-usb submodule update --init --depth 1 device/esp_tinyusb/tinyusb
    cp -r /tmp/esp-usb/device/esp_tinyusb "$KOMP/"
    rm -rf "$KOMP/esp_tinyusb/test_apps" "$KOMP"/esp_tinyusb/tinyusb/{docs,examples,hw,test,tools}
fi
# mdns 1.9.1 aus espressif/esp-protocols
if [ ! -d "$KOMP/mdns" ]; then
    rm -rf /tmp/esp-protocols
    git clone -q --depth 1 -b mdns-v1.9.1 --filter=blob:none --sparse \
        https://github.com/espressif/esp-protocols.git /tmp/esp-protocols
    git -C /tmp/esp-protocols sparse-checkout set components/mdns
    cp -r /tmp/esp-protocols/components/mdns "$KOMP/"
    rm -rf "$KOMP"/mdns/{examples,tests,test_afl_fuzz_host}
    sed -i '/^dependencies:/,$d' "$KOMP/mdns/idf_component.yml"
fi
echo "Fertig. Bauen:  . $ZIEL/env.sh && cd $REPO/firmware && idf.py set-target esp32s3 build"
