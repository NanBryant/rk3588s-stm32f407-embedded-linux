#!/usr/bin/env bash
# 单次 100 Hz ECHO 台架测试。只查询 Motion_Bench 状态，不发送运动指令。
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
export LC_ALL=C
cd "$(dirname "$0")"
if [[ $# -lt 1 || $# -gt 2 || ! $1 =~ ^[1-9][0-9]{0,3}$ || $1 -gt 1800 ||
      ( $# -gt 1 && ! $2 =~ ^[0-7]$ ) ]]; then
    echo "Usage: bash $0 SECONDS(1..1800) [CPU(0..7)]" >&2
    exit 64
fi
seconds=$1
runner=()
if (( $# == 2 )); then runner=(taskset -c "$2"); fi
sha256sum --quiet -c SHA256SUMS
tty=/dev/ttyS3
[[ $(tr -d '\0' </proc/device-tree/model) == 'RK3588S OPi 5 Pro' ]]
[[ $(readlink -f /sys/class/tty/ttyS3/device) == /sys/devices/platform/feb60000.serial ]]
[[ $(stat -c %t:%T "$tty") == 4:43 ]]
[[ ! -e /sys/module/robot_motion && ! -e /dev/robot_motion_link ]]
if grep -qw ttyS3 /sys/class/tty/console/active || grep -q 'console=ttyS3\b' /proc/cmdline; then
    echo "UART3 is a console" >&2
    exit 1
fi
command -v fuser >/dev/null
if fuser "$tty"; then echo "UART3 busy" >&2; exit 1; fi
[[ $(df -Pk . | awk 'END {print $4}') -ge $((1024 + seconds * 12)) ]]
out=$(mktemp -d "$PWD/timing.XXXXXXXX")
echo "Results: $out"
irq=$(cat /sys/class/tty/ttyS3/irq)
[[ $irq =~ ^[0-9]+$ ]]
snapshot() {
    date '+%FT%T%z'
    "${runner[@]}" grep '^Cpus_allowed_list:' /proc/self/status
    grep -E "^ *$irq:" /proc/interrupts
    if ! systemctl show hostapd.service -p UnitFileState -p ActiveState -p SubState -p NRestarts; then
        echo "Service status unavailable"
    fi
}
saved=$(stty -F "$tty" -g)
# 在两个 QUERY 外侧读取 Linux serial_icounter_struct，周期循环内不增加 ioctl。
counts() {
    if ! command -v python3 >/dev/null; then return 0; fi
    python3 - "$tty" > "$out/count-$1.txt" <<'PY'
import array
import fcntl
import os
import sys
import termios

fd = os.open(sys.argv[1], os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
try:
    data = array.array("I", [0] * 20)
    if data.itemsize != 4 or os.fstat(fd).st_rdev != os.makedev(4, 67):
        raise SystemExit("Unexpected serial counter ABI or device")
    fcntl.ioctl(fd, termios.TIOCGICOUNT, data, True)
    names = ("rx", "tx", "frame", "overrun", "parity", "brk", "buf_overrun")
    print(" ".join(f"{key}={value}" for key, value in zip(names, data[4:])))
finally:
    os.close(fd)
PY
}
verify_idle() {
    ./motion_status "$tty" | tee "$1"
    grep -Eq '^bench=1 mode=0 .* boot=[1-9][0-9]* .* target=\(0,0\) result=0$' "$1"
}
counts start
verify_idle "$out/before.txt"
snapshot | tee "$out/start.txt"
rc=0
"${runner[@]}" ./uart_periodic "$tty" 921600 72 "$seconds" --samples "$out/events.csv" \
    >"$out/uart.txt" 2>&1 || rc=$?
cat "$out/uart.txt"
snapshot | tee "$out/end.txt"
echo "Exit status $rc"
[[ $(stty -F "$tty" -g) == "$saved" ]] || { echo "UART3 restore failed" >&2; exit 1; }
echo "PASS  UART3 settings restored"
if [[ $rc == 0 || $rc == 2 ]]; then
    verify_idle "$out/after.txt"
    cmp "$out/before.txt" "$out/after.txt"
    [[ $(stty -F "$tty" -g) == "$saved" ]]
    echo "PASS  same idle session after ECHO"
fi
counts end
printf 'exit=%s\n' "$rc" > "$out/status.txt"
(cd "$out" && sha256sum ./*.txt ./*.csv > SHA256SUMS)
exit "$rc"
