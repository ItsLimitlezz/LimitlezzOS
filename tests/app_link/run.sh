#!/bin/sh
# Channels and settings as the official Meshtastic software sees them, see app_link_test.py
# and app_settings_test.py. APP_LINK_PORT: the first of four TCP ports on this computer that are free (44031)
#   PYTHON=<a python with the packages meshtastic and cryptography> tests/app_link/run.sh
# Needs no device and touches no serial port. KEEP: also copy the test program there. LIBDEPS: where PlatformIO put LVGL
set -e
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../.." && pwd)
deps=${LIBDEPS:-$tree/.pio/libdeps/native}
[ -d "$deps/lvgl" ] || { echo "no LVGL in $deps (build the simulator first, or set LIBDEPS)"; exit 2; }
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/inc" "$out/o"
for h in NimBLEDevice esp_heap_caps Preferences nimble/nimble/host/include/host/ble_hs; do
    mkdir -p "$(dirname "$out/inc/$h")"; echo '#include <Arduino.h>' > "$out/inc/$h.h"
done
sdl=$(sdl2-config --cflags)
flags="-g -O1 -w -I$here -I$out/inc -I$tree/src -I$tree/include -I$tree/sim -I$deps/lvgl -DLV_CONF_INCLUDE_SIMPLE $sdl"
cd "$out/o"
# backend_sim.c has a stand-in for the companion: the real one is here, so those get other names
names=$(sed -n 's/^[a-z].* \**\(lz_mtc_[a-z_]*\)(.*/-D\1=sim_\1/p' "$tree/sim/backend_sim.c")
${CC:-cc} $flags -DLZ_TARGET_SIM $names -c "$tree/sim/backend_sim.c"
rest=$(ls "$tree"/src/services/*.c | grep -v '/app_[^/]*\.c$')           # scripted apps: not needed
for f in $rest "$tree"/sim/sim_radio.c "$tree"/sim/wifi_sim.c "$tree"/sim/card_fault.c "$tree"/sim/sim_fs.c "$tree"/sim/appstore_port_sim.c "$here"/stubs.c; do ${CC:-cc} $flags -DLZ_TARGET_SIM -c "$f" & done
${CXX:-c++} -std=c++17 $flags -DLZ_TARGET_TDECK -c "$tree/src/mt_companion.cpp" &
${CXX:-c++} -std=c++17 $flags -DLZ_TARGET_SIM -c "$here/host.cpp" &
wait
${CXX:-c++} *.o $(sdl2-config --libs) -o ../host
[ -z "$KEEP" ] || cp ../host "$KEEP"
"${PYTHON:-python3}" "$here/app_settings_test.py" "$out/host" > "$out/settings.log" 2>&1 & settings=$!
bad=0
"${PYTHON:-python3}" "$here/app_link_test.py" "$out/host" || bad=1
wait $settings || bad=1
cat "$out/settings.log"
exit $bad
