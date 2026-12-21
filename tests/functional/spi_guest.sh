#!/bin/sh
# 仅在隔离的 initramfs 中运行。定位虚拟控制器创建的单个客户端。
set -eu
bb=/bin/busybox
[ "$PPID" -eq 1 ] && [ -f /rk_spi_sim.ko ] || exit 2
$bb insmod /rk_spi_loop.ko
$bb insmod /rk_spi_sim.ko
set -- /sys/bus/spi/drivers/rk_spi_loop/spi*.0
[ "$#" -eq 1 ] && [ -f "$1/result" ] || exit 1
dev=$1
param=/sys/module/rk_spi_sim/parameters
check() {
    actual=$($bb cat "$dev/result")
    echo "$actual"
    [ "$actual" = "runs=$1 status=$2 passed=$3 bytes=$4 len=$5 actual=$6 mismatch=$7" ]
}
success() {
    echo 1 > "$dev/run"
    check "$1" 0 17 6230 4096 4096 -1
}
reject() {
    echo "$1" > "$param/fault"
    if echo 1 > "$dev/run" 2>/dev/null; then exit 1; fi
    check "$2" "$3" 8 117 33 "$4" "$5"
}
if echo 2 > "$dev/run" 2>/dev/null; then exit 1; fi
check 0 -61 0 0 0 0 -1
success 1
reject 1 2 -74 33 32
reject 2 3 -90 32 -1
reject 3 4 -110 0 -1
reject 4 5 -5 0 -1
echo 0 > "$param/fault"
success 6
echo 'PASS  SPI: idle probe, exact echo, corruption, short transfer, timeout, I/O error, recovery'

# 等到传输实际进入延迟窗口，避免凭固定 sleep 猜测两个进程的运行顺序。
echo 5 > "$param/fault"
echo 1 > "$dev/run" &
pid=$!
while read -r state < "$param/delaying" && [ "$state" = 0 ]; do
    kill -0 "$pid" || exit 1
done
if echo 1 > "$dev/run" 2>/dev/null; then exit 1; fi
wait "$pid"
check 7 0 17 6230 4096 4096 -1
$bb rmmod rk_spi_loop
[ ! -e "$dev/result" ]
$bb insmod /rk_spi_loop.ko
check 0 -61 0 0 0 0 -1
echo 0 > "$param/fault"
success 1
$bb rmmod rk_spi_sim
[ ! -e "$dev/run" ]
$bb rmmod rk_spi_loop
echo 'PASS  SPI guest: concurrent request rejected, client reload and controller removal'
