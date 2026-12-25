#!/bin/sh
# Traceroutes among devices with the official Meshtastic firmware, see trace_test.py.
#   PYTHON=<a python with the package meshtastic> tests/trace/run.sh <meshtasticd> [first port]
# meshtasticd: as for tests/app_link/stock_firmware_test.py. Nothing is sent on the air, no device is needed.
# LIBDEPS: where PlatformIO put RadioLib and LVGL. KEEP: leave the test program there.
set -e
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../.." && pwd)
deps=${LIBDEPS:-$tree/.pio/libdeps/tdeck}
[ -d "$deps/RadioLib" ] || { echo "no RadioLib in $deps (build the firmware first, or set LIBDEPS)"; exit 2; }
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/inc/freertos" "$out/inc/soc" "$out/app" "$out/o"
for h in SPI Preferences Ed25519 esp_heap_caps esp_random esp_attr esp_timer freertos/FreeRTOS freertos/task soc/spi_struct; do
    echo '#include <Arduino.h>' > "$out/inc/$h.h"
done
mkdir -p "$out/app/nimble/nimble/host/include/host"
for h in NimBLEDevice esp_heap_caps Preferences nimble/nimble/host/include/host/ble_hs; do echo '#include <Arduino.h>' > "$out/app/$h.h"; done
R=$deps/RadioLib/src
bus=$tree/tests/radio_bus
base="-g -O1 -w -I$tree/src -I$tree/include -I$tree/sim -I$deps/lvgl -DLV_CONF_INCLUDE_SIMPLE $(sdl2-config --cflags)"
board="-std=c++17 $base -DARDUINO=10819 -DESP32 -DLZ_TARGET_TDECK -I$bus -I$out/inc -I$R"
app="-std=c++17 $base -DLZ_TARGET_TDECK -DSerial=Phone -DSerialPort=PhonePort -I$tree/tests/app_link -I$out/app"
cd "$out/o"
n=0
job() { "$@" & n=$((n + 1)); [ $((n % 4)) != 0 ] || wait; }
for f in $(ls "$tree"/src/services/*.c | grep -v '/app_[^/]*\.c$') "$tree"/sim/wifi_sim.c "$tree"/sim/gps_sim.c "$tree"/sim/card_fault.c "$tree"/sim/sim_fs.c \
         "$tree"/sim/appstore_port_sim.c "$tree"/tests/app_link/stubs.c "$here/stubs.c"; do job ${CC:-cc} $base -DLZ_TARGET_SIM -c "$f" -o "$(basename "$(dirname "$f")")_$(basename "$f").o"; done
for f in "$here/host.cpp" "$bus/board.cpp" "$R/Module.cpp" "$R/Hal.cpp" "$R/ArduinoHal.cpp" "$R/modules/SX126x/SX126x.cpp" \
         "$R/modules/SX126x/SX1262.cpp" "$R/protocols/PhysicalLayer/PhysicalLayer.cpp" "$R/utils/CRC.cpp"; do job ${CXX:-c++} $board -c "$f"; done
for f in "$here/phone.cpp" "$tree/src/mt_companion.cpp"; do job ${CXX:-c++} $app -c "$f"; done
wait
${CXX:-c++} *.o $(sdl2-config --libs) -o ../host
[ -z "$KEEP" ] || cp ../host "$KEEP"
[ -z "$1" ] || "${PYTHON:-python3}" "$here/trace_test.py" "$out/host" "$1" "${2:-44300}"
