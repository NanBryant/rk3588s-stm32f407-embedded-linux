#!/usr/bin/env bash
# 由已校验板型、内核和构建产物的调用方，在专用目录以 root 运行。
set -euo pipefail
die() { echo "IIO: $*" >&2; exit 1; }
[[ $# -ge 1 && $# -le 2 && $1 == /* && -d $1 ]] || die "usage: $0 /absolute/log-directory [--iio|--iio-long|--all]"
mode=${2:---iio}
case "$mode" in
    --iio|--all) ;;
    --iio-long) [[ $(df -Pk "$1" | awk 'END {print $4}') -ge 16384 ]] || die "need 16 MiB free" ;;
    *) die "unknown capture mode" ;;
esac
[[ $EUID == 0 && -f ./rk_mpu6500.ko && -x ./mpu6500_buffer_test ]] || die "check root and artifacts"
client=/sys/bus/i2c/devices/1-0068
[[ -r $client/name && $(<"$client/name") == rk-mpu6500 ]] || die "unexpected I2C client"
[[ ! -L $client/driver && ! -d /sys/module/rk_mpu6500 ]] || die "device or module already in use"
out=$1/iio
mkdir -- "$out"  # 拒绝覆盖旧记录
dev= pid= owned=0 pending=0 anomalies=0

cleanup() {
    local rc=$? failed=0
    trap - EXIT
    trap '' INT TERM HUP PIPE
    set +e
    if [[ -n $pid ]]; then
        kill -TERM "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    fi
    if [[ -n $dev ]]; then
        if [[ $(<"$dev/buffer/enable") != 0 ]]; then
            echo 0 > "$dev/buffer/enable" || failed=1
        fi
        [[ $(<"$dev/buffer/enable") == 0 ]] || failed=1
        printf '\n' > "$dev/trigger/current_trigger" || failed=1
        [[ -r $dev/trigger/current_trigger && -z $(<"$dev/trigger/current_trigger") ]] || failed=1
    fi
    if ((owned)); then
        rmmod rk_mpu6500 || failed=1
        [[ ! -L $client/driver && ! -d /sys/module/rk_mpu6500 ]] || failed=1
    fi
    printf 'loaded_by_test=%s cleanup_failed=%s test_status=%s\n' "$owned" "$failed" "$rc" > "$out/cleanup.log" || failed=1
    ((failed == 0)) || die "cleanup failed, inspect module and buffer state"
    exit "$rc"
}
trap cleanup EXIT
# insmod 成功后先记录所有权，再处理等待中的终止信号。
trap 'pending=129' HUP
trap 'pending=130' INT
trap 'pending=143' TERM
insmod ./rk_mpu6500.ko
owned=1
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 141' PIPE
((pending == 0)) || exit "$pending"
[[ $client/driver -ef /sys/bus/i2c/drivers/rk_mpu6500 ]] || die "driver probe failed"
shopt -s nullglob
nodes=("$client"/iio:device[0-9]*)
(( ${#nodes[@]} == 1 )) || die "expected one IIO device below 1-0068"
node=${nodes[0]}
[[ $(<"$node/name") == rk_mpu6500 && $(<"$node/buffer/enable") == 0 ]] || die "wrong or active IIO device"
[[ -r $node/trigger/current_trigger && -z $(<"$node/trigger/current_trigger") ]] || die "trigger unavailable or already selected"
dev=$node
echo rk_mpu6500-1-0068 > "$dev/trigger/current_trigger"
echo monotonic > "$dev/current_timestamp_clock"
for ch in accel_x accel_y accel_z anglvel_x anglvel_y anglvel_z timestamp; do
    echo 1 > "$dev/scan_elements/in_${ch}_en"
done
echo 128 > "$dev/buffer/length"
printf 'run hz seconds frames bytes estimated_missing irqs handlers read_errors push_errors pushed\n' > "$out/summary.txt"

capture() {
    local run=$1 hz=$2 sec=$3 base=$out/$1 rc=0 frames missed bytes
    local irqs calls errors full pushed
    echo "$hz" > "$dev/sampling_frequency"
    [[ $(<"$dev/sampling_frequency") == "$hz" ]] || die "$run rate mismatch"
    grep -F rk_mpu6500-drdy /proc/interrupts > "$base.irq-before"
    echo "Capture $run ($hz Hz, $sec s)"
    ./mpu6500_buffer_test "${dev##*/}" "$sec" "$base.bin" > "$base.log" 2>&1 &
    pid=$!
    wait "$pid" || rc=$?
    pid=
    grep -F rk_mpu6500-drdy /proc/interrupts > "$base.irq-after"
    [[ $rc == 0 && $(<"$dev/buffer/enable") == 0 ]] || die "$run capture failed ($rc)"
    read -r frames missed < <(awk '/^Received frames / {n=$4} /^Estimated missing / {m=$4} END {print n,m}' "$base.log")
    [[ $frames =~ ^[0-9]+$ && $missed =~ ^[0-9]+$ ]] || die "$run missing statistics"
    bytes=$(stat -c %s "$base.bin")
    irqs=$(<"$dev/diag_irqs")
    calls=$(<"$dev/diag_handlers")
    errors=$(<"$dev/diag_read_errors")
    full=$(<"$dev/diag_push_errors")
    pushed=$(<"$dev/diag_pushed")
    echo "$run $hz $sec $frames $bytes $missed $irqs $calls $errors $full $pushed" >> "$out/summary.txt"
    ((frames >= 2 && bytes == frames * 24 && calls == errors + full + pushed)) || die "$run inconsistent counters"
    # 时间戳间隔无法发现采集尾部失联。低于标称帧数须复核，不能直接判为丢帧。
    if ((frames < hz * sec || missed || errors || full || irqs != calls || frames != pushed)); then
        echo "$run nominal=$((hz * sec)) frames=$frames estimated_missing=$missed read_errors=$errors push_errors=$full irqs=$irqs handlers=$calls pushed=$pushed" >&2
        anomalies=1
    fi
}
if [[ $mode == --iio-long ]]; then
    capture 100hz-1800s 100 1800
else
    for i in 1 2 3; do capture "100hz-10s-$i" 100 10; done
    capture 100hz-30s 100 30
    for hz in 125 200 250; do capture "${hz}hz-5s" "$hz" 5; done
fi
cat "$out/summary.txt"
((anomalies == 0)) || exit 2
