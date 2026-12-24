#!/usr/bin/env bash
# Material Symbols by Google, Apache License 2.0
set -euo pipefail

TTF="${1:-/home/juan/projects/t3code-Game/node_modules/.pnpm/@expo-google-fonts+material-symbols@0.4.38/node_modules/@expo-google-fonts/material-symbols}/400Regular/MaterialSymbols_400Regular.ttf"
TTF_MEDIUM="${2:-/home/juan/projects/t3code-Game/node_modules/.pnpm/@expo-google-fonts+material-symbols@0.4.38/node_modules/@expo-google-fonts/material-symbols}/500Medium/MaterialSymbols_500Medium.ttf"

# Material Symbols glyph range (standard + extended)
# 0xef7a removed: not present in MaterialSymbols_400Regular
RANGE="0xe000,0xe029,0xe050,0xe0cb,0xe145,0xe15e,0xe163,0xe195,0xe1a3,0xe1a4,0xe1a7,0xe1ac,0xe1b8,0xe2c7,0xe312,0xe328,0xe338,0xe3e7,0xe51c,0xe51e,0xe55b,0xe5c3,0xe5c4,0xe5c5,0xe5ca,0xe5cb,0xe5cc,0xe5cd,0xe5d4,0xe5d5,0xe5d8,0xe63e,0xe73c,0xe7f4,0xe80b,0xe872,0xe873,0xe875,0xe877,0xe889,0xe88e,0xe899,0xe8af,0xe8b6,0xe8b8,0xe9ef,0xe9f4,0xea0b,0xea12,0xea21,0xea5f,0xeacd,0xeb2f,0xeb3a,0xeb8e,0xebba,0xef49,0xefd6,0xf076,0xf097,0xf09a,0xf0d3,0xf190,0xf1db,0xf1fc"

run_icon_font() {
    local name="$1" ttf="$2" size="$3"
    echo "Generating $name (size $size) ..."
    npx -y lv_font_conv@1.5.2 \
        --bpp 4 \
        --format lvgl \
        --no-compress \
        --lv-include lvgl.h \
        --size "$size" \
        --font "$ttf" \
        -r "$RANGE" \
        -o "src/ui/lq/fonts/${name}.c"
}

run_icon_font "lq_icons_12"  "$TTF"  12
run_icon_font "lq_icons_14"  "$TTF"  14
run_icon_font "lq_icons_20"  "$TTF_MEDIUM"  20
# its glyphs come out one row low in the line: one more row at the bottom evens it out
perl -pi -e 's/(\.(?:line_height|base_line) = )(-?\d+)/$1.($2+1)/e' src/ui/lq/fonts/lq_icons_20.c
# the route glyph (U+EACD) is drawn a row low in its square at 12 px, and a row high at 14 px
for sz in 12:1 14:-1; do
    BY=${sz#*:} perl -0777 -pi -e 'my $n = 0; for my $u (/\/\* U\+(\w+)/g) { $n++; last if $u eq "EACD" } my $i = -1;
        s/(\{\.bitmap_index[^}]*\.ofs_y = )(-?\d+)/ $1 . (++$i == $n ? $2 + $ENV{BY} : $2) /ge' "src/ui/lq/fonts/lq_icons_${sz%:*}.c"
done

echo "Done. Generated $(ls src/ui/lq/fonts/lq_icons_*.c 2>/dev/null | wc -l) icon font files."
