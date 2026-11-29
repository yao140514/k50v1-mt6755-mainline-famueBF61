#!/bin/bash
# Prepare the MT6755 v1 clock framework for the 6.12 tree:
#  - copy as *-v1.* names so nothing collides with mainline
#  - rename include guards
#  - add clk_readl/clk_writel shims where mainline dropped them
set -u
SRC=/home/yao14/mt6755/clk-v1
DST=/home/yao14/mt6755/linux-6.12.115/drivers/clk/mediatek
cd "$SRC" || exit 1

cp -f clk-mtk-v1.h   "$DST/clk-mtk-v1.h"
cp -f clk-mtk-v1.c   "$DST/clk-mtk-v1.c"
cp -f clk-pll-v1.h   "$DST/clk-pll-v1.h"
cp -f clk-pll-v1.c   "$DST/clk-pll-v1.c"
cp -f clk-gate-v1.h  "$DST/clk-gate-v1.h"
cp -f clk-gate-v1.c  "$DST/clk-gate-v1.c"
cp -f clk-mux.h      "$DST/clk-mux-v1.h"
cp -f clk-mux.c      "$DST/clk-mux-v1.c"

cd "$DST" || exit 1

# include guards: avoid clashing with mainline headers
sed -i 's/__DRV_CLK_MTK_H/__DRV_CLK_MTK_V1_H/g'   clk-mtk-v1.h
sed -i 's/__DRV_CLK_GATE_H/__DRV_CLK_GATE_V1_H/g' clk-gate-v1.h
sed -i 's/__DRV_CLK_MUX_H/__DRV_CLK_MUX_V1_H/g'   clk-mux-v1.h
sed -i 's/__DRV_CLK_PLL_H/__DRV_CLK_PLL_V1_H/g'   clk-pll-v1.h

# declare the lock helpers the v1 code expects
sed -i 's/#define MAX_MUX_GATE_BIT/static DEFINE_SPINLOCK(mtk_clk_v1_lock);\n#define MAX_MUX_GATE_BIT/' clk-mtk-v1.h

# clk-mux-v1.c needs the old accessors
grep -q 'define clk_readl' clk-mux-v1.c || sed -i '1i #define clk_readl(addr)          readl_relaxed(addr)\n#define clk_writel(val, addr)    writel_relaxed((val), (addr))' clk-mux-v1.c

# point the internal includes at the -v1 names
for f in clk-mtk-v1.c clk-pll-v1.c clk-gate-v1.c clk-mux-v1.c; do
    [ -f "$f" ] || continue
    sed -i 's/"clk-mux\.h"/"clk-mux-v1.h"/g; s/"clk-mtk\.h"/"clk-mtk-v1.h"/g; s/"clk-gate\.h"/"clk-gate-v1.h"/g; s/"clk-pll\.h"/"clk-pll-v1.h"/g' "$f"
done

echo "prepared:"; ls -1 clk-*-v1.* | tr '\n' ' '; echo
