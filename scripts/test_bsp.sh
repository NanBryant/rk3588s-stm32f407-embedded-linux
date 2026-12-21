#!/usr/bin/env bash
# 从发布目录验收真实的内核和 Buildroot initramfs。无磁盘、无网卡、无串口直通。
set -euo pipefail
images=$(realpath -e "${1:?pass the images directory}")
qemu=${QEMU_ARM64:-qemu-system-aarch64}
log=$(mktemp "${TMPDIR:-/tmp}/rkbench-boot.XXXXXXXX")
echo "Boot log: $log"
cd "$images"
sha256sum --quiet -c SHA256SUMS
gzip -t rootfs.cpio.gz
tail -c +65 uInitrd | cmp - rootfs.cpio.gz
timeout 120 "$qemu" -machine virt,virtualization=on,gic-version=3,accel=tcg \
    -cpu cortex-a72 -smp 2 -m 768M -nodefaults -nic none -display none \
    -serial stdio -no-reboot -kernel Image -initrd rootfs.cpio.gz \
    -append 'console=ttyAMA0,115200 rdinit=/init panic=1 loglevel=5 rkbench.test=1' \
    </dev/null 2>&1 | tr -d '\r' | tee "$log"

# QEMU 正常退出不保证用户态测试成功。逐组核对实际驱动、错误注入和重载标记。
for marker in 'rkbench kernel=5.10.160-rkbench1' 'PASS  SPI selftest' \
    'PASS  GPIO IIO SPI module load and unload' 'Timestamp rate    : 100.00 Hz' \
    'Received frames   : 2' 'Estimated missing : 0' 'BEGIN  rkbench PTY' \
    'PASS  zero-target bench' 'PASS  misc: contradictory heartbeat' \
    'PASS  misc: exclusivity' 'PASS  misc: no stale ENABLE' \
    'PASS  motionctl: valid reply with zero boot ID rejected' \
    'PASS  misc: expired fragment' 'PASS  rkbench restart' 'reboot: Power down'; do
    grep -Fq "$marker" "$log" || { echo "Missing: $marker" >&2; exit 1; }
done
[[ $(grep -Fxc 'PASS  rkbench status' "$log") == 2 ]]
if grep -E 'BUG:|Oops:|KASAN:|WARNING: CPU:|Kernel panic|FAIL |degraded|Unknown symbol|invalid module format|WRITEABLE clk' "$log"; then
    exit 1
fi
echo "PASS  Buildroot boot, 5.10.160-rkbench1 and service restart"
