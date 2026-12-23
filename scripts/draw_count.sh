#!/bin/sh
# Counts what the UI draws per frame (see sim/draw_count.c). Needs one
# `pio run -e native` before it, for the LVGL sources. Args: extra -D flags.
set -eu
cd "$(dirname "$0")/.."
B=.pio/build/drawcount; L=.pio/libdeps/native/lvgl
mkdir -p $B
# these LVGL functions get another name where they are defined; sim/draw_count.c
# counts the calls and passes them on
{ find $L/src -name '*.c'; find src sim lib -name '*.c'; } | while read -r f; do
    r=
    case $f in
        */lv_obj_style.c)  r=lv_obj_get_style_prop ;;
        */lv_draw_mask.c)  r=lv_draw_mask_add ;;
        */lv_obj_draw.c)   r=_lv_obj_get_layer_type ;;
        */lv_txt.c)        r=_lv_txt_get_next_line ;;
        */lv_event.c)      r=lv_event_send ;;
    esac
    o=$B/o$(echo "$f" | tr / _).o
    echo "$f $o -DLZ_DRAW_COUNT${r:+ -D$r=${r}_real}"
done > $B/list
xargs -P 8 -L 1 sh -c 'f=$1 o=$2; shift 2
    cc -O1 -w -DLV_CONF_INCLUDE_SIMPLE -DLZ_TARGET_SIM -DLZ_MESHCORE_ENABLED=1 '"$*"' \
       -Iinclude -Isrc -Ilib/lua/src -Ilib/tlsf/src -I'$L' -I'$L'/src $(sdl2-config --cflags) "$@" -c "$f" -o "$o"' _ < $B/list
cc $B/*.o $(sdl2-config --libs) -lm -o $B/program
$B/program --drawcount 2>/dev/null | grep -v "^\["
