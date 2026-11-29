#!/bin/bash
set -u
BASE="https://raw.githubusercontent.com/elephone-dev/P9000-Kernel/3d9668876fc728933e4497d336186381d8b7a892/drivers/clk/mediatek"
OUT=/home/yao14/mt6755/clk-v1
mkdir -p "$OUT"
cd "$OUT" || exit 1
for f in clk-mtk-v1.h clk-mtk-v1.c clk-pll-v1.h clk-pll-v1.c clk-gate-v1.h clk-gate-v1.c clk-mux.h clk-mux.c; do
    if curl -sfL --max-time 30 "$BASE/$f" -o "$f"; then
        echo "OK   $f $(wc -l < "$f") lines"
    else
        echo "FAIL $f"
    fi
done
