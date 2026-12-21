#!/usr/bin/env bash
# 仅在已核对的 Orange Pi 临时测试目录中运行。所有模式都不写启动文件。
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
cd "$(dirname "$0")"
case "${1:-}" in
    --probe|--iio|--iio-long|--zero-bench|--all) mode=$1 ;;
    *) echo "Usage: $0 --probe | --iio | --iio-long | --zero-bench | --all" >&2; exit 2 ;;
esac
sha256sum -c --quiet SHA256SUMS
release=$(uname -r)
model=$(tr -d '\0' </proc/device-tree/model)
echo "$model, $release"
[[ $model == 'RK3588S OPi 5 Pro' && $release == 5.10.160-rockchip-rk3588 ]]
[[ $(uname -m) == aarch64 ]]
[[ $(zcat /proc/config.gz | sha256sum | cut -d' ' -f1) == "$(cat config.sha256)" ]]
for module in robot_motion rk_mpu6500; do
    [[ $(modinfo -F vermagic "./$module.ko") == "$release "* ]]
done
echo "PASS  board model, config, release and module files"
[[ $mode != --probe ]] || exit 0
[[ $EUID == 0 && $(cat /proc/sys/kernel/modules_disabled) == 0 ]]
umask 022
exec 8<.
flock -n 8 || { echo "Test directory already in use" >&2; exit 1; }
out=$(mktemp -d "$PWD/results.XXXXXXXX")
chmod 755 "$out"
echo "Results: $out"
exec > >(tee "$out/board.log") 2>&1

bridge=
loaded=0
saved=
sensor_rc=0
tty=/dev/ttyS3
finish() {
    local rc=$?
    trap - EXIT
    trap '' HUP INT TERM
    set +e
    if [[ -n $bridge ]]; then
        kill -TERM "$bridge" 2>/dev/null
        wait "$bridge" || rc=1
    fi
    if [[ -n $saved ]]; then
        if [[ $(stty -F "$tty" -g) == "$saved" ]]; then
            echo "PASS  UART3 settings restored"
        else
            echo "FAIL  UART3 settings changed" >&2
            rc=1
        fi
    fi
    if ((loaded)); then
        rmmod robot_motion || rc=1
        [[ ! -e /sys/module/robot_motion ]] || rc=1
    fi
    dmesg | grep -E 'rk_mpu6500|robot_motion|sample read failed|buffer push failed' | tail -40 > "$out/kernel.txt"
    echo "Final status $rc"
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
if [[ $mode == --iio || $mode == --iio-long || $mode == --all ]]; then
    bash ./test_opi_iio.sh "$out" "$mode" || sensor_rc=$?
    if ((sensor_rc)); then
        echo "IIO status $sensor_rc, inspect $out/iio/ before accepting results"
        [[ ! -e /sys/module/rk_mpu6500 ]] || exit 1
    fi
fi
if [[ $mode == --zero-bench || $mode == --all ]]; then
    [[ ! -e /sys/module/robot_motion && ! -e /dev/robot_motion_link && ! -e /dev/robot_motion ]]
    [[ $(readlink -f /sys/class/tty/ttyS3/device) == /sys/devices/platform/feb60000.serial ]]
    [[ $(stat -c %t:%T "$tty") == 4:43 ]]
    if grep -qw ttyS3 /sys/class/tty/console/active || grep -q 'console=ttyS3\b' /proc/cmdline; then exit 1; fi
    command -v fuser >/dev/null
    if fuser "$tty"; then echo "UART3 busy" >&2; exit 1; fi
    saved=$(stty -F "$tty" -g)
    ./uart_link_test "$tty" 921600 peer 1
    ./motion_status "$tty" | tee "$out/before.txt"
    grep -q '^bench=1 mode=0 .* target=(0,0) result=0$' "$out/before.txt"
    insmod ./robot_motion.ko
    loaded=1
    ./motionctl status
    ./motion_bridge "$tty" &
    bridge=$!
    for ((i=0; i<100; i++)); do
        kill -0 "$bridge"
        [[ $(cat /sys/class/misc/robot_motion/link_online) == 1 ]] && break
        sleep 0.02
    done
    ./motionctl query
    for run in 1 2 3; do ./motionctl bench | tee "$out/bench-$run.txt"; done
    ./motionctl query
    [[ $(cat /sys/class/misc/robot_motion/timeouts) == 0 ]]
    [[ $(cat /sys/class/misc/robot_motion/bad_crc) == 0 ]]
    echo "PASS  three zero-target sessions, no CRC errors or transaction timeouts"
fi
exit "$sensor_rc"
