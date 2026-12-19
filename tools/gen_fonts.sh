#!/usr/bin/env bash
# Inter by Rasmus Andersson, SIL OFL 1.1
set -euo pipefail

TTF_DIR="${1:-/tmp/claude-1000/inter/extras/ttf}"

# Text range for all fonts except the clock
RANGE="0x20-0x7E,0xA0-0xFF,0x2013,0x2014,0x2018,0x2019,0x201C,0x201D,0x2022,0x2026,0x2190-0x2193,0x2212"

# Clock range (digits, colon, space only)
RANGE_CLOCK="0x20,0x30-0x3A"

run_font() {
    local name="$1" ttf="$2" size="$3" is_clock="$4"
    local range
    if [ "$is_clock" = "yes" ]; then
        range="$RANGE_CLOCK"
    else
        range="$RANGE"
    fi
    echo "Generating $name (size $size) ..."
    npx -y lv_font_conv@1.5.2 \
        --bpp 4 \
        --format lvgl \
        --no-compress \
        --lv-include lvgl.h \
        --size "$size" \
        --font "$ttf" \
        -r "$range" \
        -o "src/ui/lq/fonts/${name}.c"
}

run_font "lq_inter_56_light"  "$TTF_DIR/Inter-Light.ttf"    56 yes
run_font "lq_inter_22_bold"   "$TTF_DIR/Inter-Bold.ttf"     22 no
run_font "lq_inter_13_semibold" "$TTF_DIR/Inter-SemiBold.ttf" 13 no
run_font "lq_inter_11_semibold" "$TTF_DIR/Inter-SemiBold.ttf" 11 no
run_font "lq_inter_11_regular"  "$TTF_DIR/Inter-Regular.ttf"  11 no
run_font "lq_inter_9_medium"    "$TTF_DIR/Inter-Medium.ttf"   9  no
run_font "lq_inter_8_regular"   "$TTF_DIR/Inter-Regular.ttf"  8  no
run_font "lq_inter_8_bold"      "$TTF_DIR/Inter-Bold.ttf"     8  no

echo "Done. Generated $(ls src/ui/lq/fonts/*.c | wc -l) font files."
