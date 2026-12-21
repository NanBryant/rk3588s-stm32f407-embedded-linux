#!/usr/bin/env bash
# Build a disposable guest, without access to host disks or physical UARTs.
set -euo pipefail
cd "$(dirname "$0")/.."
case "$*" in
    "") with_mpu=0 ;;
    --with-mpu) with_mpu=1 ;;
    *) echo "Usage: $0 [--with-mpu]" >&2; exit 2 ;;
esac
with_spi=${WITH_SPI:-0}
[[ $with_spi == 0 || $with_spi == 1 ]] || { echo 'WITH_SPI must be 0 or 1' >&2; exit 2; }
: "${KDIR:?set KDIR to the guest kernel build directory}"
arch=${GUEST_ARCH:-x86_64}
case "$arch" in
    x86_64) cc=${HOSTCC:-gcc}; cross= ;;
    arm64)
        : "${BUSYBOX:?provide a static ARM64 busybox}"
        cross=${CROSS_COMPILE:-aarch64-linux-gnu-}
        cc=${cross}gcc
        export LOCALVERSION=${LOCALVERSION:--rockchip-rk3588}
        file -Lb "$BUSYBOX" | grep -Eq 'aarch64.*static' || {
            echo 'Expected a static AArch64 BusyBox' >&2; exit 2;
        }
        ;;
    *) echo "Unsupported guest architecture $arch" >&2; exit 2 ;;
esac
if [[ ${PACK_ONLY:-0} != 1 ]]; then : "${KIMAGE:?provide a matching kernel image}"; fi
qemu=${QEMU_SYSTEM:-qemu-system-x86_64}
busybox=${BUSYBOX:-$(command -v busybox)}
out=${VM_OUT:-$PWD/build/motion-vm}
mkdir -p "$out"
guest=$(mktemp -d "$out/run.XXXXXXXX")
fs=$guest/rootfs
mkdir -p "$fs"/{bin,dev,proc,sys,tmp} "$guest/drivers/motion"
cp -r common include "$guest/"
cp drivers/motion/{Makefile,device.c,wire.c} "$guest/drivers/motion/"
make -s -j2 -C "$KDIR" ARCH="$arch" CROSS_COMPILE="$cross" M="$guest/drivers/motion" modules
cp "$guest/drivers/motion/robot_motion.ko" "$fs/"
cp "$busybox" "$fs/bin/busybox"
ln -s busybox "$fs/bin/sh"
flags=(-O2 -std=gnu11 -static -Wall -Wextra -Werror -Iinclude/uapi -Icommon -Iuserspace/uart)
if [[ -n ${GUEST_SYSROOT:-} ]]; then flags+=("--sysroot=$GUEST_SYSROOT"); fi
"$cc" "${flags[@]}" userspace/robotctl/motionctl.c -o "$fs/bin/motionctl"
"$cc" "${flags[@]}" userspace/robotd/motion_bridge.c userspace/uart/uart_port.c \
    common/uart_frame.c -o "$fs/bin/motion_bridge"
core=firmware/stm32f407/uart_peer/Core
"$cc" "${flags[@]}" -I"$core/Inc" -DMOTION_BENCH tests/functional/robot_motion_test.c \
    common/{uart_frame,motion_protocol}.c "$core"/Src/{uart_peer,motion_control}.c \
    -o "$fs/bin/test" -lutil
if ((with_mpu)); then
    for mod in industrialio buffer/kfifo_buf buffer/industrialio-triggered-buffer; do
        case "$mod" in
            industrialio) config=CONFIG_IIO ;;
            buffer/kfifo_buf) config=CONFIG_IIO_KFIFO_BUF ;;
            buffer/industrialio-triggered-buffer) config=CONFIG_IIO_TRIGGERED_BUFFER ;;
        esac
        if grep -qx "$config=y" "$KDIR/.config"; then continue; fi
        : "${IIO_MODULES:?set IIO_MODULES to the guest kernel/drivers/iio directory}"
        source_ko="$IIO_MODULES/$mod.ko"
        target="$fs/${mod##*/}.ko"
        if [[ -f $source_ko ]]; then cp "$source_ko" "$target"
        elif [[ -f $source_ko.zst ]]; then zstd -dc "$source_ko.zst" > "$target"
        elif [[ -f $source_ko.xz ]]; then xz -dc "$source_ko.xz" > "$target"
        else echo "Missing $source_ko" >&2; exit 1
        fi
    done
    for dir in drivers/iio/mpu6500 tests/functional/mpu6500_sim; do
        build="$guest/$dir"
        mkdir -p "$build"
        cp "$dir"/{Makefile,*.c} "$build/"
        make -s -j2 -C "$KDIR" ARCH="$arch" CROSS_COMPILE="$cross" M="$build" modules
        cp "$build"/*.ko "$fs/"
    done
    "$cc" "${flags[@]}" tests/benchmark/mpu6500_buffer_test.c -o "$fs/bin/mpu_capture" -lm
    cp tests/functional/mpu6500_guest.sh "$fs/"
fi
if ((with_spi)); then
    grep -qx 'CONFIG_SPI=y' "$KDIR/.config" || { echo 'Require CONFIG_SPI=y' >&2; exit 2; }
    for dir in drivers/spi tests/functional/spi_sim; do
        build="$guest/$dir"
        mkdir -p "$build"
        cp "$dir"/{Makefile,*.c} "$build/"
        make -s -j2 -C "$KDIR" ARCH="$arch" CROSS_COMPILE="$cross" M="$build" modules
        cp "$build"/*.ko "$fs/"
    done
    cp tests/functional/spi_guest.sh "$fs/"
fi
cat > "$fs/init" <<'INIT'
#!/bin/sh
export PATH=/bin
bb=/bin/busybox
set -e
trap 'echo "FAIL guest"; $bb dmesg | $bb tail -35; $bb poweroff -f' EXIT
$bb mount -t devtmpfs devtmpfs /dev
if [ -f /arm64-guest ]; then
    exec </dev/null >/dev/kmsg 2>&1
    echo "BEGIN ARM64 guest"
fi
$bb mkdir -p /dev/pts
$bb mount -t devpts devpts /dev/pts
$bb mount -t proc proc /proc
$bb mount -t sysfs sysfs /sys
$bb uname -r
$bb insmod /robot_motion.ko
/bin/test
$bb rmmod robot_motion
[ ! -e /dev/robot_motion ] && [ ! -e /dev/robot_motion_link ] || exit 1
$bb insmod /robot_motion.ko
/bin/motionctl status
$bb rmmod robot_motion
if [ -f /mpu6500_guest.sh ]; then /bin/sh /mpu6500_guest.sh; fi
if [ -f /spi_guest.sh ]; then /bin/sh /spi_guest.sh; fi
if $bb dmesg | $bb grep -E 'BUG:|Oops:|WARNING: CPU:|KASAN:|kernel panic'; then exit 1; fi
trap - EXIT
echo 'PASS  robot_motion guest: unload and reload'
$bb poweroff -f
INIT
chmod +x "$fs/init"
if [[ $arch == arm64 ]]; then touch "$fs/arm64-guest"; fi
(cd "$fs" && find . -print0 | cpio --null -o --format=newc --quiet | gzip -1 > "$guest/initrd.gz")
echo "Guest initramfs: $guest/initrd.gz"
if [[ ${PACK_ONLY:-0} == 1 ]]; then exit 0; fi
if [[ $arch == arm64 ]]; then
    bash scripts/run_arm64_guest.sh "$guest/initrd.gz"
    if ((with_spi)); then grep -q 'PASS  SPI guest' "$guest/serial.log"; fi
    if ((with_mpu)); then grep -q 'PASS  MPU6500 guest' "$guest/serial.log"; fi
    exit 0
fi
args=()
if [[ -n ${QEMU_BIOS:-} ]]; then args+=(-bios "$QEMU_BIOS"); fi
if [[ -n ${QEMU_DATA:-} ]]; then args+=(-L "$QEMU_DATA"); fi
echo "Guest log: $guest/serial.log"
timeout 100 "$qemu" "${args[@]}" -machine pc,accel=tcg -cpu max -smp 2 -m 768M \
    -nodefaults -nic none -display none -serial stdio -no-reboot \
    -kernel "$KIMAGE" -initrd "$guest/initrd.gz" \
    -append 'console=ttyS0 rdinit=/init panic=1 quiet' | tee "$guest/serial.log"
grep -q 'PASS  robot_motion guest: unload and reload' "$guest/serial.log"
if ((with_spi)); then grep -q 'PASS  SPI guest' "$guest/serial.log"; fi
if ((with_mpu)); then grep -q 'PASS  MPU6500 guest' "$guest/serial.log"; fi
