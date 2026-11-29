#!/bin/bash
# Build a minimal arm64 defconfig kernel (no project config, no custom
# drivers) purely to test whether the LK -> kernel handover works at all.
set -e
SRC=/home/yao14/mt6755/linux-6.12.115
OUT=/home/yao14/mt6755/out-defconfig
CROSS=aarch64-linux-gnu-

rm -rf "$OUT"
mkdir -p "$OUT"
cd "$SRC"
make ARCH=arm64 CROSS_COMPILE="$CROSS" O="$OUT" defconfig
scripts/config --file "$OUT/.config" \
	-e SERIAL_8250 \
	-e SERIAL_8250_CONSOLE \
	-e SERIAL_EARLYCON \
	-e EARLY_PRINTK \
	-d DEBUG_INFO
make ARCH=arm64 CROSS_COMPILE="$CROSS" O="$OUT" olddefconfig
make ARCH=arm64 CROSS_COMPILE="$CROSS" O="$OUT" -j8 Image.gz
ls -l "$OUT/arch/arm64/boot/Image.gz"
cp "$OUT/arch/arm64/boot/Image.gz" /mnt/f/BF61/mainline/out/Image-defconfig.gz
echo DONE
