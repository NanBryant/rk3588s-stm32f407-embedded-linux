#!/usr/bin/env bash
# 使用原厂 ARM64 Image 和虚拟硬件启动一次。只读取这次启动专用的 ramoops 区域。
set -euo pipefail
: "${KIMAGE:?provide the unmodified Orange Pi ARM64 kernel Image}"
initrd=${1:?provide the test initrd.gz}
guest=$(dirname "$initrd")
dtb="$guest/virt.dtb"
log="$guest/serial.log"
qemu=${QEMU_ARM64:-qemu-system-aarch64}
args=(-machine virt,virtualization=on,gic-version=3,accel=tcg -cpu cortex-a76
      -smp 2 -m 768M -nodefaults -nic none -display none -serial none
      -no-reboot -kernel "$KIMAGE")
"$qemu" "${args[@]}" -machine "dumpdtb=$dtb"
# 此 BSP 未启用 PL011。为测试内核预留 1 MiB 崩溃记录和 1 MiB 控制台。
[[ $(fdtget -tx "$dtb" /memory@40000000 reg) == "0 40000000 0 30000000" ]]
[[ $(fdtget -ts "$dtb" /psci method) == smc ]]
fdtput -c "$dtb" /reserved-memory
fdtput -t i "$dtb" /reserved-memory '#address-cells' 2
fdtput -t i "$dtb" /reserved-memory '#size-cells' 2
fdtput "$dtb" /reserved-memory ranges
node=/reserved-memory/ramoops@6f000000
fdtput -c "$dtb" "$node"
fdtput -t s "$dtb" "$node" compatible ramoops
fdtput -t x "$dtb" "$node" reg 0 6f000000 0 200000
fdtput -t x "$dtb" "$node" console-size 100000
fdtput -t x "$dtb" "$node" record-size 100000

ram=$(mktemp "${TMPDIR:-/tmp}/rk-guest.XXXXXXXX")
trap 'rm -f -- "$ram"' EXIT
rc=0
timeout 120 "$qemu" "${args[@]}" -object "memory-backend-file,id=mem,size=768M,mem-path=$ram,share=on" \
    -machine memory-backend=mem -dtb "$dtb" -initrd "$initrd" \
    -append 'rdinit=/init panic=1 loglevel=7 printk.devkmsg=on' || rc=$?
echo "Guest log: $log"
python3 - "$ram" "$log" <<'PY'
from pathlib import Path
import struct
import sys

with open(sys.argv[1], "rb") as ram:
    ram.seek(0x6f100000 - 0x40000000)
    buf = ram.read(1 << 20)
magic, pos, size = struct.unpack_from("<4sII", buf)
if magic != b"DBGC" or not (0 <= pos <= size <= len(buf) - 12):
    raise SystemExit("invalid ramoops console")
log = buf[12 + pos:12 + size] + buf[12:12 + pos]
Path(sys.argv[2]).write_bytes(log)
PY
sed -n '/BEGIN ARM64 guest/,$p' "$log"
if grep -E 'BUG:|Oops:|WARNING: CPU:|Kernel panic|FAIL guest' "$log"; then exit 1; fi
[[ $rc == 0 ]]
grep -Fq 'BEGIN ARM64 guest' "$log"
grep -Fq '5.10.160-rockchip-rk3588' "$log"
grep -Fq 'PASS  robot_motion guest: unload and reload' "$log"
grep -Fq 'reboot: Power down' "$log"
