#!/usr/bin/env bash
# Inter by Rasmus Andersson, SIL OFL 1.1. From the 4.0 release (extras/ttf in
# Inter-4.0.zip): 4.1 has other digits.
set -euo pipefail

TTF_DIR="${1:-/tmp/claude-1000/inter/extras/ttf}"

# Text range for all fonts except the clock
RANGE="0x20-0x7E,0xA0-0xFF,0x2013,0x2014,0x2018,0x2019,0x201C,0x201D,0x2022,0x2026,0x2190-0x2193,0x2212"

# Clock range (digits, colon, space, and - for "--:--")
RANGE_CLOCK="0x20,0x2D,0x30-0x3A"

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

# The converter leaves one row more above the capitals than below the baseline,
# so a centred text sits a pixel low. One more row at the bottom evens it out.
center_line() {
    local f="src/ui/lq/fonts/$1.c"
    perl -pi -e 's/(\.(?:line_height|base_line) = )(-?\d+)/$1.($2+1)/e' "$f"
}

# What Inter does not have comes from the emoji font (src/ui/lq/lz_emoji.h).
emoji_behind() {
    local f="src/ui/lq/fonts/$1.c"
    perl -0pi -e 's/(\.dsc = &font_dsc) ( +\/\*[^\n]*\n)/$1,$2    .fallback = &lz_emoji_font\n/; s/(#include "lvgl.h"\n#endif\n)/$1#include "..\/lz_emoji.h"\n/' "$f"
}

run_font "lq_inter_56_light"  "$TTF_DIR/Inter-Light.ttf"    56 yes
run_font "lq_inter_22_bold"   "$TTF_DIR/Inter-Bold.ttf"     22 no
run_font "lq_inter_13_semibold" "$TTF_DIR/Inter-SemiBold.ttf" 13 no
run_font "lq_inter_11_semibold" "$TTF_DIR/Inter-SemiBold.ttf" 11 no
run_font "lq_inter_11_regular"  "$TTF_DIR/Inter-Regular.ttf"  11 no
run_font "lq_inter_9_medium"    "$TTF_DIR/Inter-Medium.ttf"   9  no
run_font "lq_inter_8_regular"   "$TTF_DIR/Inter-Regular.ttf"  8  no
run_font "lq_inter_8_bold"      "$TTF_DIR/Inter-Bold.ttf"     8  no

for f in lq_inter_13_semibold lq_inter_9_medium lq_inter_8_regular lq_inter_8_bold; do
    center_line "$f"      # 11 px and the clock come out even; the 22 px digits are centred where used
done

for f in 22_bold 13_semibold 11_semibold 11_regular 9_medium 8_regular 8_bold; do
    emoji_behind "lq_inter_$f"
done

echo "Done. Generated $(ls src/ui/lq/fonts/*.c | wc -l) font files."
