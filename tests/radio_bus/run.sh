#!/bin/sh
# The radio driver and the real RadioLib on a simulated shared bus, see radio_bus_test.cpp.
#   tests/radio_bus/run.sh [source tree] [part of a scenario's name]
#   tests/radio_bus/run.sh <source tree> <name> <seconds>
# LIBDEPS: where PlatformIO put RadioLib and LVGL (default: this tree's)
set -e
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "${1:-$here/../..}" && pwd)
deps=${LIBDEPS:-$tree/.pio/libdeps/tdeck}
[ -d "$deps/RadioLib" ] || { echo "no RadioLib in $deps (build the firmware first, or set LIBDEPS)"; exit 2; }
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/inc/freertos" "$out/inc/soc"
for h in SPI Preferences Ed25519 esp_heap_caps esp_random esp_attr esp_timer freertos/FreeRTOS freertos/task soc/spi_struct; do
    echo '#include <Arduino.h>' > "$out/inc/$h.h"
done
R=$deps/RadioLib/src
flags="-g -O1 -w -DARDUINO=10819 -DESP32 -DLZ_TARGET_TDECK -DLV_CONF_INCLUDE_SIMPLE
       -I$here -I$out/inc -I$R -I$tree/src -I$tree/include -I$deps/lvgl"
cd "$out"
more=$(ls "$tree"/src/services/mt_preset.c "$tree"/src/services/mt_route.c "$tree"/src/services/mt_trace.c "$tree"/src/services/mt_position.c 2>/dev/null || true)      # older trees have none
for f in "$here/stubs.c" "$tree"/src/services/mtproto.c $more "$tree"/src/services/mc*.c; do ${CC:-cc} $flags -ULZ_TARGET_TDECK -c "$f" & done
for f in "$here"/*.cpp "$R/Module.cpp" "$R/Hal.cpp" "$R/ArduinoHal.cpp" \
         "$R/modules/SX126x/SX126x.cpp" "$R/modules/SX126x/SX1262.cpp" \
         "$R/protocols/PhysicalLayer/PhysicalLayer.cpp" "$R/utils/CRC.cpp"; do ${CXX:-c++} -std=c++17 $flags -c "$f" & done
wait
${CXX:-c++} *.o -o radio_bus_test
./radio_bus_test ${2:+"$2"} ${3:+"$3"}
