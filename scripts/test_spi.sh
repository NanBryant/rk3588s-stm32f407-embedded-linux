#!/usr/bin/env bash
# 仅适用于 5 Pro 的 SPI0_M2 CS0 回环，物理 19 接 21，23 和 24 空闲。
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
export LC_ALL=C
cd "$(dirname "$0")"
[[ $# == 1 && ($1 == --probe || $1 == --opi5pro-19-21) ]] || {
    echo "Usage: $0 --probe | --opi5pro-19-21" >&2
    exit 2
}
sha256sum -c --quiet SHA256SUMS
name=spi0.0
dev=/sys/bus/spi/devices/$name
drivers=/sys/bus/spi/drivers
node=/dev/spidev0.0
module=rk_spi_loop
[[ $(uname -r) == 5.10.160-rockchip-rk3588 && $(uname -m) == aarch64 ]]
[[ $(zcat /proc/config.gz | sha256sum | cut -d' ' -f1) == "$(cat config.sha256)" ]]
[[ $(modinfo -F vermagic "./$module.ko") == "$(uname -r) "* ]]
[[ $(readlink -f /sys/class/spi_master/spi0/device) == /sys/devices/platform/feb00000.spi ]]
[[ ! -e /sys/module/$module && ! -e $drivers/$module ]]
[[ -z $(cat "$dev/driver_override") && -c $node ]]
[[ $(cat /sys/module/spidev/parameters/bufsiz) -ge 4096 ]]
[[ $(cat /proc/sys/kernel/modules_disabled) == 0 ]]
command -v fuser >/dev/null
./spi_loop_test --selftest
./spi_loop_test --probe
echo "PASS  board, SPI0_M2 CS0, spidev, config, module and bundle"
[[ $1 != --probe ]] || exit 0
[[ $EUID == 0 ]] || { echo 'Need root for spi0.0 and temporary module' >&2; exit 1; }

# 在同一个 sysfs 目录上加锁，即使来自不同的测试包也不能同时接管。
exec 8<"$dev"
flock -n 8 || { echo "Test already running" >&2; exit 1; }
umask 022
out=$(mktemp -d "$PWD/results.XXXXXXXX")
chmod 755 "$out"
echo "Results: $out"
exec > >(tee "$out/board.log") 2>&1
loaded=0
changed=0
finish() {
    local rc=$?
    trap - EXIT
    trap '' HUP INT TERM
    set +e
    if ((changed)); then
        if [[ $dev/driver -ef $drivers/$module ]]; then
            echo "$name" > "$drivers/$module/unbind" || rc=1
        fi
        if [[ $(cat "$dev/driver_override") == "$module" ]]; then
            echo > "$dev/driver_override" || rc=1
        fi
        if [[ ! -L $dev/driver && -z $(cat "$dev/driver_override") ]]; then
            echo "$name" > "$drivers/spidev/bind" || rc=1
        fi
    fi
    if ((loaded)); then rmmod "$module" || rc=1; fi
    if [[ ! -e /sys/module/$module && -z $(cat "$dev/driver_override") ]] &&
       ./spi_loop_test --probe; then
        echo "PASS  spidev restored, override empty, module absent"
    else
        echo "FAIL  check spi0.0 driver and override"
        rc=1
    fi
    echo "Final status $rc"
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
trap 'echo "Failure at line $LINENO" >&2' ERR

idle() {
    ./spi_loop_test --probe
    [[ -z $(cat "$dev/driver_override") ]]
    if fuser -s "$node"; then echo "Device busy" >&2; exit 1; fi
}
keys=(messages transfers bytes bytes_tx bytes_rx errors timedout)
declare -A previous
snapshot() {
    local key value
    for key in "${keys[@]}"; do
        value=$(cat "$dev/statistics/$key")
        [[ $value =~ ^[0-9]+$ ]]
        previous[$key]=$value
    done
    grep -F 'feb00000.spi' /proc/interrupts || :
}
delta() {
    local key value n expected
    printf '%s' "$1"
    for key in "${keys[@]}"; do
        value=$(cat "$dev/statistics/$key")
        [[ $value =~ ^[0-9]+$ ]]
        n=$((value - previous[$key]))
        case "$key" in
            messages|transfers) expected=$2 ;;
            bytes*) expected=$3 ;;
            *) expected=0 ;;
        esac
        printf ' %s=%d' "$key" "$n"
        [[ $n == "$expected" ]] || { echo " expected $expected"; return 1; }
    done
    echo
}

date --iso-8601=seconds
uname -r
idle
snapshot
./spi_loop_test --opi5pro-19-21
delta spidev 2176 797440

# 先检查用户态回环和独占条件，之后才对唯一的设备设置 driver_override。
idle
snapshot
insmod "./$module.ko"
loaded=1
changed=1
echo "$module" > "$dev/driver_override"
echo "$name" > "$drivers/spidev/unbind"
echo "$name" > "$drivers/$module/bind"
[[ $dev/driver -ef $drivers/$module && ! -e $node ]]
[[ $(cat "$dev/result") == "runs=0 status=-61 passed=0 bytes=0 len=0 actual=0 mismatch=-1" ]]
for i in 1 2 3; do
    if ! echo 1 > "$dev/run"; then cat "$dev/result"; exit 1; fi
    result=$(cat "$dev/result")
    echo "$result"
    [[ $result == "runs=$i status=0 passed=17 bytes=6230 len=4096 actual=4096 mismatch=-1" ]]
done
delta rk_spi_loop 51 18690
grep -F 'feb00000.spi' /proc/interrupts || :
echo "PASS  SPI0 external loop and kernel counters"
