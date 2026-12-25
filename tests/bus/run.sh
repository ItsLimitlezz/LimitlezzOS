#!/bin/bash
# Builds the bus test from the working tree, or from a revision, and runs it.
#   tests/bus/run.sh [-r <rev>] [-b <build dir>] <arguments of bus_test>
# Needs what `pio run -e tdeck-meshcore` has downloaded: RadioLib and the Arduino core.
set -e
cd "$(dirname "$0")/../.."
here=$PWD/tests/bus rev= out=
while getopts r:b: o; do case $o in r) rev=$OPTARG;; b) out=$OPTARG;; *) exit 2;; esac; done
shift $((OPTIND - 1))
out=${out:-${TMPDIR:-/tmp}/lz-bus-${rev:-tree}}
ard=${ARDUINO:-$HOME/.platformio/packages/framework-arduinoespressif32}
rl=${RADIOLIB:-.pio/libdeps/tdeck-meshcore/RadioLib/src}
mkdir -p "$out/src/services" "$out/stub/freertos" "$out/stub/soc" "$out/cut"
for f in main_tdeck.cpp disp_send.h disp_lock.h services/disp_phase.h backend_sx1262.cpp lz_radio_hal.h lz_radio.h sd_bus.cpp sd_bus.h sd_write.h sd_speed.h ui/scroller.c ui/scroller.h; do
    to=$out/src/${f#ui/}
    if [ -n "$rev" ]; then git show "$rev:src/$f" > "$to" 2>/dev/null || rm -f "$to"
    else cp "src/$f" "$to"; fi
done
# DRIVER=<rev>: the radio code of that revision
for f in backend_sx1262.cpp lz_radio_hal.h lz_radio.h; do [ -z "$DRIVER" ] || git show "$DRIVER:src/$f" > "$out/src/$f" 2>/dev/null || rm -f "$out/src/$f"; done
# CARD=library: the card with the SD library alone, as in revisions without sd_write.h
[ "$CARD" != library ] || rm -f "$out/src/sd_write.h"
python3 "$here/cut.py" "$out/src" "$out/cut"
for h in SD.h Preferences.h esp_heap_caps.h Arduino.h pins_arduino.h sdkconfig.h io_pin_remap.h esp32-hal-log.h esp_system.h esp_timer.h esp_rom_gpio.h soc/{gpio_struct,gpio_sig_map,spi_struct}.h freertos/{FreeRTOS,task,queue,semphr}.h; do echo '#include "sim.h"' > "$out/stub/$h"; done
for h in ff.h diskio.h diskio_impl.h esp_vfs_fat.h; do echo '#include "fat.h"' > "$out/stub/$h"; done
echo 'typedef union { uint16_t full; } lv_color_t;' > "$out/stub/lvgl.h"
cp "$ard/cores/esp32/esp32-hal-spi.h" "$out/stub/"
cxx="${CXX:-clang++} -std=c++20 -funsigned-char -g -O1 -fsanitize=address,undefined -fno-sanitize=alignment -w -DARDUINO=10812 -DESP32 -DRADIOLIB_LOW_LEVEL=0 $DEFS"
inc="-I$out/stub -I$here -I$out/cut -I$out/src -Isrc -I$ard/libraries/SPI/src -I$ard/libraries/SD/src -I$rl"
lib=$out/lib.o
if [ ! -f "$lib" ] || [ "$here/sim.h" -nt "$lib" ]; then
    i=0; objs=
    for f in "$rl"/{Module,Hal,ArduinoHal}.cpp "$rl"/modules/SX126x/{SX126x,SX1262,SX1261,SX1268}.cpp "$rl"/protocols/PhysicalLayer/PhysicalLayer.cpp "$rl"/utils/{CRC,Cryptography,FEC}.cpp "$ard"/libraries/SPI/src/SPI.cpp "$ard"/libraries/SD/src/sd_diskio.cpp; do
        i=$((i + 1)); $cxx $inc $( [ "${f##*/}" = sd_diskio.cpp ] && echo -Dfree=late_free ) -c "$f" -o "$out/l$i.o" & objs="$objs $out/l$i.o"
    done
    wait
    ${CC:-clang} -funsigned-char -g -O1 -w -c "$ard/libraries/SD/src/sd_diskio_crc.c" -o "$out/crc.o"
    ld -r $objs "$out/crc.o" -o "$lib"
fi
[ ! -f "$out/src/sd_write.h" ] || card=$here/card.cpp
$cxx $inc "$here/sim.cpp" "$here/bus_test.cpp" $card "$lib" -o "$out/bus_test"
[ $# = 0 ] || "$out/bus_test" "$@"
