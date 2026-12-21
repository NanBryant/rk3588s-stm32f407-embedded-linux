#!/usr/bin/env bash
# 从厂商基线重放到独立目录，不修改正在使用的内核源码或启动介质。
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
kernel=$(realpath -e "${KDIR:-$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx}")
base=5b622f37c74d893f8a16a9d236fc4152abb6129a
dts=arch/arm64/boot/dts/rockchip/rk3588s-orangepi-5-pro.dts
src=$kernel/${dts%/*}
inc=$kernel/scripts/dtc/include-prefixes
dtc=$kernel/scripts/dtc/dtc
command -v fdtget >/dev/null || { echo '需要 device-tree-compiler (fdtget)' >&2; exit 1; }
test -x "$dtc" || { echo "请先构建 $dtc" >&2; exit 1; }
test "$(git -C "$kernel" rev-parse HEAD)" = "$base" || {
    echo "需要厂商内核基线 $base" >&2; exit 1;
}

mkdir -p build/uart
work=$(mktemp -d "$root/build/uart/dts.XXXXXXXX")
echo "DTS check: $work"
mkdir -p "$work/${dts%/*}"
git -C "$kernel" show "$base:$dts" > "$work/$dts"
# 0002 使用 -dts.patch 后缀。逐项列出，避免漏补丁或误用其他内核补丁。
for name in 0001-add-oled-and-gpio-button.dts.patch \
            0002-add-mpu6500-iio-dts.patch \
            0003-add-pwm13-control.dts.patch \
            0004-enable-uart3-m2.dts.patch; do
    echo "Applying $name"
    patch -d "$work" --batch --forward --fuzz=0 -p1 "$dts" < "$root/bsp/patches/$name"
done

# 对应厂商内核的 .dtb.cmd。DTS 在临时目录中，保留原来的 .dtsi 搜索路径。
dtb=$work/rk3588s-orangepi-5-pro.dtb
gcc -E -nostdinc -I"$src" -I"$inc" -undef -D__DTS__ -x assembler-with-cpp \
    -o "$work/board.dts.tmp" "$work/$dts"
"$dtc" -O dtb -b 0 -@ -i "$src" -i "$inc" -Wno-interrupt_provider \
    -Wno-unit_address_format -Wno-simple_bus_reg -Wno-unit_address_vs_reg \
    -Wno-avoid_unnecessary_addr_size -Wno-alias_paths -Wno-graph_child_address \
    -Wno-unique_unit_address -Wno-pci_device_reg -o "$dtb" "$work/board.dts.tmp"

expect() {
    local actual
    actual=$(fdtget -t "$1" "$dtb" "$2" "$3")
    if [[ $actual != "$4" ]]; then
        echo "$2/$3: expected [$4], got [$actual]" >&2
        exit 1
    fi
}
uart=/serial@feb60000
pins=/pinctrl/uart3/uart3m2-xfer
expect s /aliases serial3 "$uart"
expect s "$uart" status okay
expect s "$uart" pinctrl-names default
expect u "$uart" pinctrl-0 "$(fdtget -t u "$dtb" "$pins" phandle)"
pull=$(fdtget -t u "$dtb" "$(fdtget -t s "$dtb" /__symbols__ pcfg_pull_up)" phandle)
expect u "$pins" rockchip,pins "4 6 10 $pull 4 5 10 $pull"
sha256sum "$dtb"
if [[ ${COMPARE_DTS:-0} == 1 ]]; then
    cmp "$work/$dts" "$kernel/$dts"
    cmp "$dtb" "$kernel/${dts%.dts}.dtb"
    echo 'PASS  rebuilt DTS and DTB match the kernel working tree'
fi
echo "PASS  UART3_M2: serial3, pinctrl, RX=GPIO4_A6, TX=GPIO4_A5"

# 板上 SPI0 由 U-Boot 叠加启用，保留原始四个补丁及其 DTB 的独立校验。
[[ ${CHECK_SPI:-0} == 1 ]] || exit 0
command -v fdtoverlay >/dev/null || { echo '需要 fdtoverlay' >&2; exit 1; }
expect s /spi@feb00000 status disabled
overlays=()
for name in rk3588-disable-led rk3588-spi0-m2-cs0-spidev; do
    git -C "$kernel" show "$base:${dts%/*}/overlay/$name.dts" > "$work/$name.dts"
    "$dtc" -O dtbo -@ -b 0 -Wno-unit_address_vs_reg -o "$work/$name.dtbo" "$work/$name.dts"
    if [[ ${COMPARE_DTS:-0} == 1 ]]; then
        cmp "$work/$name.dtbo" "$src/overlay/$name.dtbo"
    fi
    overlays+=("$work/$name.dtbo")
done
fdtoverlay -i "$dtb" -o "$work/merged.dtb" "${overlays[@]}"
dtb=$work/merged.dtb
spi=/spi@feb00000
cs=/pinctrl/spi0/spi0m2-cs0
bus=/pinctrl/spi0/spi0m2-pins
drive=$(fdtget -t u "$dtb" "$(fdtget -t s "$dtb" /__symbols__ pcfg_pull_up_drv_level_6)" phandle)
expect s /aliases spi0 "$spi"
expect s "$spi" status okay
expect s "$spi" pinctrl-names default
expect u "$spi" pinctrl-0 "$(fdtget -t u "$dtb" "$cs" phandle) $(fdtget -t u "$dtb" "$bus" phandle)"
expect u "$cs" rockchip,pins "1 12 8 $drive"
expect u "$bus" rockchip,pins "1 11 8 $drive 1 9 8 $drive 1 10 8 $drive"
expect s "$spi/spidev@0" compatible rockchip,spidev
expect s "$spi/spidev@0" status okay
expect u "$spi/spidev@0" reg 0
expect u "$spi/spidev@0" spi-max-frequency 50000000
expect s "$uart" status okay
expect u "$uart" pinctrl-0 "$(fdtget -t u "$dtb" "$pins" phandle)"
sha256sum "${overlays[@]}" "$dtb"
echo "PASS  SPI0_M2: CS0, CLK, MISO, MOSI, spidev@0 and UART3_M2"
