#!/bin/sh
# Invoked by /init in our disposable, diskless test guest only.
set -eu
bb=/bin/busybox
[ "$PPID" -eq 1 ] && [ -f /mpu6500_sim.ko ] || exit 2
for mod in industrialio kfifo_buf industrialio-triggered-buffer; do
    if [ -f "/$mod.ko" ]; then $bb insmod "/$mod.ko"; fi
done
$bb insmod /rk_mpu6500.ko
$bb insmod /mpu6500_sim.ko bad_id=1
[ ! -e /sys/bus/i2c/devices/1-0068/driver ]
$bb dmesg | $bb grep -q 'unexpected ID 0xff'
$bb rmmod mpu6500_sim
echo "PASS  IIO: wrong WHO_AM_I rejected"
$bb insmod /mpu6500_sim.ko
[ -e /sys/bus/i2c/devices/1-0068/driver ]
params=/sys/module/mpu6500_sim/parameters
dev=/sys/bus/iio/devices/iio:device0
cd "$dev"
read_value() { $bb cat "$1"; }
[ "$(read_value name)" = rk_mpu6500 ]
[ "$(read_value in_accel_x_raw)" = 16384 ]
[ "$(read_value in_accel_y_raw)" = -16384 ]
[ "$(read_value in_anglvel_x_raw)" = -1 ]
[ "$(read_value in_anglvel_z_raw)" = -32768 ]
for hz in 125 200 250 100; do
    echo "$hz" > sampling_frequency
    [ "$(read_value sampling_frequency)" = "$hz" ]
done
if echo 123 > sampling_frequency 2>/dev/null; then exit 1; fi
echo rk_mpu6500-1-0068 > trigger/current_trigger
echo monotonic > current_timestamp_clock
for ch in accel_x accel_y accel_z anglvel_x anglvel_y anglvel_z timestamp; do
    echo 1 > "scan_elements/in_${ch}_en"
done
echo 128 > buffer/length
echo 1 > buffer/enable
if echo 250 > sampling_frequency 2>/dev/null; then exit 1; fi
if read_value in_accel_x_raw >/dev/null 2>&1; then exit 1; fi
echo 0 > buffer/enable
echo "PASS  IIO: signed raw data, frequency table and direct-mode exclusion"

snapshot() {
    [ "$(read_value buffer/enable)" = 0 ]
    irqs=$(read_value diag_irqs)
    calls=$(read_value diag_handlers)
    errors=$(read_value diag_read_errors)
    full=$(read_value diag_push_errors)
    pushed=$(read_value diag_pushed)
    gap=$(read_value diag_max_irq_gap_ns)
    lag=$(read_value diag_max_thread_lag_ns)
    bus=$(read_value diag_max_read_ns)
    echo "irqs=$irqs handlers=$calls errors=$errors full=$full pushed=$pushed gap_ns=$gap lag_ns=$lag read_ns=$bus"
    [ "$irqs" -ge "$calls" ]
    [ "$calls" -eq $((errors + full + pushed)) ]
    [ "$pushed" -gt 0 ] && [ "$gap" -gt 0 ] && [ "$lag" -gt 0 ] && [ "$bus" -gt 0 ] || exit 1
}

# Stall the consumer to deliberately fill a 2-sample kfifo.
echo 2 > buffer/length
echo 1 > buffer/enable
$bb usleep 350000
echo 0 > buffer/enable
snapshot
[ "$full" -gt 0 ]
[ "$errors" -eq 0 ]
echo "PASS  IIO: kfifo full reported separately"

# A read now takes several DRDY periods. Every third read fails.
echo 128 > buffer/length
echo 3 > "$params/fail_every"
echo 32 > "$params/delay_ms"
/bin/mpu_capture iio:device0 1
snapshot
[ "$errors" -gt 0 ]
[ "$full" -eq 0 ]
[ "$bus" -ge 30000000 ]
[ "$irqs" -gt "$calls" ]
echo "PASS  IIO: delayed I2C, coalesced triggers and injected read errors"

echo 0 > "$params/fail_every"
echo 0 > "$params/delay_ms"
/bin/mpu_capture iio:device0 1 /tmp/scans.bin > /tmp/normal
$bb cat /tmp/normal
$bb grep -q 'acc=(9.807, -9.807, 0.000)' /tmp/normal
$bb grep -q 'gyro=(-0.000, 4.366, -4.366)' /tmp/normal
$bb grep -q '^diag_read_errors=0$' /tmp/normal
/bin/mpu_capture --replay 100 < /tmp/scans.bin > /tmp/replay
while read -r line; do
    $bb grep -Fqx "$line" /tmp/normal
done < /tmp/replay
if /bin/mpu_capture iio:device0 1 /tmp/scans.bin 2>/dev/null; then exit 1; fi
echo "PASS  IIO: binary capture, exact statistics replay and no overwrite"
snapshot
[ "$errors" -eq 0 ]
[ "$full" -eq 0 ]

# Real signal delivery during capture. Wait for fresh samples before killing.
check_interrupt() {
    sig=$1
    expected=$2
    /bin/mpu_capture iio:device0 5 "/tmp/$sig.bin" > "/tmp/$sig.log" &
    capture_pid=$!
    for attempt in $($bb seq 1 100); do
        if [ "$(read_value buffer/enable)" = 1 ] &&
           [ "$(read_value diag_pushed)" -ge 4 ]; then
            break
        fi
        $bb usleep 10000
    done
    [ "$(read_value buffer/enable)" = 1 ]
    [ "$(read_value diag_pushed)" -ge 4 ]
    kill "-$sig" "$capture_pid"
    rc=0
    wait "$capture_pid" || rc=$?
    [ "$rc" -eq "$expected" ]
    [ "$(read_value buffer/enable)" = 0 ]
    $bb grep -q 'Capture result (interrupted)' "/tmp/$sig.log"
    $bb grep -q '^diag_pushed=' "/tmp/$sig.log"
    /bin/mpu_capture --replay 100 < "/tmp/$sig.bin" > /dev/null
}
check_interrupt INT 130
check_interrupt TERM 143
check_interrupt HUP 129

# The reader exits after the header. The next write generates a real SIGPIPE.
$bb mkfifo /tmp/capture-out
/bin/mpu_capture iio:device0 4 > /tmp/capture-out 2> /tmp/pipe-err &
capture_pid=$!
$bb head -n 1 < /tmp/capture-out > /tmp/header
$bb grep -q '^Target:' /tmp/header
rc=0
wait "$capture_pid" || rc=$?
[ "$rc" -eq 141 ]
[ "$(read_value buffer/enable)" = 0 ]
echo "PASS  IIO: INT, TERM, HUP and broken pipe stop capture and leave buffer disabled"

# Selecting the module's own trigger holds a reference beyond buffer disable.
if $bb rmmod rk_mpu6500 2>/dev/null; then exit 1; fi
echo "" > trigger/current_trigger
[ -z "$(read_value trigger/current_trigger)" ]
cd /
$bb rmmod rk_mpu6500
[ ! -e "$dev" ]
$bb insmod /rk_mpu6500.ko
[ "$(read_value "$dev/diag_irqs")" -eq 0 ]
$bb rmmod rk_mpu6500
$bb rmmod mpu6500_sim
echo "PASS  MPU6500 guest: 24-byte scans, stats reset, trigger pin, unbind and reload"
