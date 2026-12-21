#!/usr/bin/env bash
# 从固定提交导出源码。所有修改和产物都留在新目录，不接触工作内核或启动介质。
set -euo pipefail
cd "$(dirname "$0")/.."
project=$PWD
base=5b622f37c74d893f8a16a9d236fc4152abb6129a
release=5.10.160-rkbench1
version=2025.02.21
br_hash=858c945fd98894e68c0ee92ed70fe3f083eff32776da25c42605394993ac0a07
vendor=${KDIR:-$HOME/linux/orangepi-build/kernel/orange-pi-5.10-rk35xx}
export RK_TOOLCHAIN=${RK_TOOLCHAIN:-$HOME/linux/orangepi-build/toolchains/gcc-arm-11.2-2022.02-x86_64-aarch64-none-linux-gnu}
export CROSS_COMPILE=$RK_TOOLCHAIN/bin/aarch64-none-linux-gnu-
export ARCH=arm64 LOCALVERSION=-rkbench1
export KBUILD_BUILD_USER=rkbench KBUILD_BUILD_HOST=builder KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP='Mon Dec 21 00:00:00 UTC 2026'
jobs=${JOBS:-2}
[[ $jobs =~ ^[1-9][0-9]*$ && $("${CROSS_COMPILE}gcc" -dumpfullversion) == 11.2.1 ]]
out=$(realpath -m "${BSP_OUT:-build/bsp}")
[[ $out != *[[:space:]]* && $project != *[[:space:]]* ]]
mkdir -p "$out"
export RK_MODULE_DIR=$out/kernel/modules
export BR2_DL_DIR=$(realpath -m "${BR2_DL_DIR:-build/bsp-cache/dl}")
src=$out/linux
dt=arch/arm64/boot/dts/rockchip
board=rk3588s-orangepi-5-pro
mods=(robot_motion rk_mpu6500 gpio_button rk_spi_loop rk_pwm_ctrl)

kernel() {
    # 固定厂商驱动中 __DATE__ / __TIME__ 的取值，与上面的 Kbuild 时间一致。
    local -x SOURCE_DATE_EPOCH=1797811200
    git -C "$vendor" cat-file -e "$base^{commit}"
    # 不复用历史 .config、Module.symvers 或旧目标文件。
    mkdir "$src" "$out/kernel"
    git -C "$vendor" archive "$base" | tar -C "$src" -xf -
    for item in 0001-add-oled-and-gpio-button.dts.patch 0002-add-mpu6500-iio-dts.patch \
                0003-add-pwm13-control.dts.patch 0004-enable-uart3-m2.dts.patch \
                0005-driver-build-metadata.patch; do
        patch -d "$src" --batch --forward --fuzz=0 -p1 < "bsp/patches/$item"
    done
    local target=$src/drivers/rkbench dir
    mkdir -p "$target/include/uapi" "$target/common" "$RK_MODULE_DIR"
    cp bsp/kernel/{Kconfig,Makefile} "$target/"
    cp common/{uart_frame,motion_protocol}.{c,h} common/spi_loop.h "$target/common/"
    cp include/uapi/robot_motion.h "$target/include/uapi/"
    for dir in motion iio/mpu6500 gpio_button spi pwm_control; do
        mkdir -p "$target/drivers/$dir"
        cp "drivers/$dir/Makefile" "$target/drivers/$dir/"
        find "drivers/$dir" -maxdepth 1 -name '*.c' ! -name '*.mod.c' \
            -exec cp -t "$target/drivers/$dir" {} +
    done
    sed -i '/^source "drivers\/rknpu\/Kconfig"$/a source "drivers/rkbench/Kconfig"' "$src/drivers/Kconfig"
    echo 'obj-y += rkbench/' >> "$src/drivers/Makefile"
    cp bsp/configs/rkbench_defconfig "$src/arch/arm64/configs/"
    (
        cd "$src"
        make -s rkbench_defconfig
        [[ $(make -s kernelrelease) == "$release" ]]
        make -s savedefconfig
        cmp defconfig arch/arm64/configs/rkbench_defconfig
        make -s -j"$jobs" Image "rockchip/$board.dtb"
        # 从 Kbuild 获取选中的模块。只编译本项目，避免把其他厂商模块打入台架。
        make -s -j"$jobs" drivers/rkbench/
        mapfile -t selected < drivers/rkbench/modules.order
        [[ ${#selected[@]} == ${#mods[@]} ]]
        make -s -j"$jobs" "${selected[@]}"
        for path in "${selected[@]}"; do
            [[ $(modinfo -F vermagic "$path") == "$release "* ]]
            modprobe --show-modversions "$path" | awk '
                NR == FNR { crc[$2] = tolower($1); next }
                NF == 2 { if (tolower($1) != crc[$2]) bad++; n++; if ($2=="module_layout") layout=1 }
                END { if (bad || !layout) exit 1; print "CRC matched", n }
            ' vmlinux.symvers -
            cp "$path" "$RK_MODULE_DIR/"
            echo "PASS  ${path##*/} $release"
        done
        for name in "${mods[@]}"; do test -s "$RK_MODULE_DIR/$name.ko"; done
        cp arch/arm64/boot/Image "$dt/$board.dtb" "$out/kernel/"
        cp .config "$out/kernel/kernel.config"
        for name in disable-led spi0-m2-cs0-spidev; do
            scripts/dtc/dtc -@ -b 0 -O dtbo -Wno-unit_address_vs_reg \
                -o "$out/kernel/rk3588-$name.dtbo" "$dt/overlay/rk3588-$name.dts"
        done
    )
    (
        cd "$out/kernel"
        fdtoverlay -i "$board.dtb" -o "$board-spi.dtb" rk3588-{disable-led,spi0-m2-cs0-spidev}.dtbo
        [[ $(fdtget -ts "$board-spi.dtb" /spi@feb00000/spidev@0 compatible) == rockchip,spidev ]]
        [[ $(fdtget -ts "$board-spi.dtb" /serial@feb60000 status) == okay ]]
        sha256sum Image *.dtb *.dtbo kernel.config modules/*.ko > SHA256SUMS
    )
}

rootfs() {
    (cd "$out/kernel" && sha256sum --quiet -c SHA256SUMS)
    local cache tarball br
    cache=$(realpath -m "${BSP_CACHE:-build/bsp-cache}")
    tarball=$cache/buildroot-$version.tar.xz
    br=$out/buildroot-$version
    mkdir -p "$cache" "$BR2_DL_DIR"
    if [[ ! -f $tarball ]]; then
        local tmp
        tmp=$(mktemp "$cache/br.XXXXXXXX")
        curl -fL --retry 2 "https://buildroot.org/downloads/${tarball##*/}" -o "$tmp"
        echo "$br_hash  $tmp" | sha256sum -c -
        mv "$tmp" "$tarball"
    fi
    echo "$br_hash  $tarball" | sha256sum -c -
    # 每次根文件系统构建用独立的 Buildroot 源码和输出，防止增量构建夹带老模块。
    mkdir "$out/br" "$br"
    tar -xJf "$tarball" -C "$br" --strip-components=1
    unset CROSS_COMPILE ARCH LOCALVERSION
    make -C "$br" O="$out/br" BR2_EXTERNAL="$project/bsp/buildroot-external" rkbench_defconfig
    make -C "$out/br" BR2_JLEVEL="$jobs" BR2_LOCALVERSION=
    mkdir "$out/images"
    cp "$out/kernel/"{Image,*.dtb,*.dtbo,kernel.config} "$out/images/"
    cp "$out/br/images/rootfs.cpio.gz" "$out/images/"
    # 导出无主机路径的配置，完整 .config 保存在本地输出目录。
    cp bsp/buildroot-external/configs/rkbench_defconfig "$out/images/buildroot.config"
    (
        cd "$out/images"
        # 原板的 booti 使用带 64 字节头的 ramdisk。QEMU 直接使用原始压缩 cpio。
        mkimage -A arm64 -O linux -T ramdisk -C gzip -n rkbench -d rootfs.cpio.gz uInitrd
        tail -c +65 uInitrd | cmp - rootfs.cpio.gz
        sha256sum Image *.dtb *.dtbo *.config rootfs.cpio.gz uInitrd > SHA256SUMS
    )
    echo "BSP images: $out/images"
}

case "${1:---all}" in
    --kernel) kernel ;;
    --rootfs) rootfs ;;
    --all) kernel; rootfs ;;
    *) echo "Usage: $0 [--kernel|--rootfs|--all]" >&2; exit 2 ;;
esac
