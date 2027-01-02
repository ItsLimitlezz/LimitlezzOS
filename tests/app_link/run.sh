#!/bin/sh
# Channels, settings and positions as the official Meshtastic software sees them, and the T-Deck as
# the official MeshCore one does, see the *_test.py named below. PORT: the first of eight TCP ports that are free (44031)
#   PYTHON=<a python with the packages meshtastic, cryptography and meshcore> tests/app_link/run.sh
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
names=$(sed -nE 's/^[a-z][^(]* \**(lz_(mtc|ble|mc_link)_[a-z_]*)\(.*/-D\1=sim_\1/p' "$tree/sim/backend_sim.c")
${CC:-cc} $flags -DLZ_TARGET_SIM $names -c "$tree/sim/backend_sim.c"
rest=$(ls "$tree"/src/services/*.c | grep -v '/app_[^/]*\.c$')           # scripted apps: not needed
for f in $rest "$tree"/sim/sim_radio.c "$tree"/sim/wifi_sim.c "$tree"/sim/gps_sim.c "$tree"/sim/card_fault.c "$tree"/sim/sim_fs.c "$tree"/sim/appstore_port_sim.c "$here"/stubs.c; do ${CC:-cc} $flags -DLZ_TARGET_SIM -c "$f" & done
${CXX:-c++} -std=c++17 $flags -DLZ_TARGET_TDECK -c "$tree/src/mt_companion.cpp" &
${CXX:-c++} -std=c++17 $flags -DLZ_TARGET_SIM -c "$here/host.cpp" &
wait
${CXX:-c++} *.o $(sdl2-config --libs) -o ../host
[ -z "$KEEP" ] || cp ../host "$KEEP"
bad=0
for t in app_link app_settings position bluetooth meshcore_app; do
    ( "${PYTHON:-python3}" "$here/${t}_test.py" "$out/host" > "$out/$t.log" 2>&1 || echo "FAIL: ${t}_test.py ended with an error" >> "$out/$t.log" ) &
done
wait
for t in app_link app_settings position bluetooth meshcore_app; do cat "$out/$t.log"; ! grep -q "^FAIL" "$out/$t.log" || bad=1; done
exit $bad
