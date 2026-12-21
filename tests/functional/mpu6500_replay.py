"""Exercise the real capture binary using deterministic, synthetic IIO scans."""
import struct
import subprocess
import sys


def scan(ns):
    axes = struct.pack(">6h", -32768, 32767, -1, 0, 1, 2)
    return axes + b"\xaa" * 4 + struct.pack("<q", ns)


def check(rate, times, *expected, reject=False, tail=b""):
    result = subprocess.run([*sys.argv[1:], "--replay", str(rate)],
                            input=b"".join(map(scan, times)) + tail,
                            capture_output=True, timeout=10)
    if result.returncode != int(reject):
        raise SystemExit(f"unexpected result {result}")
    output = result.stdout.decode()
    for field in expected:
        if field not in output.splitlines():
            raise SystemExit(f"missing {field!r} in {output!r}")


for hz in (100, 125, 200, 250):
    check(hz, [1 + i * (10**9 // hz) for i in range(4)],
          f"Timestamp rate    : {hz:.2f} Hz", "Received frames   : 4",
          "Interval stddev   : 0.000 ms", "Estimated missing : 0")

# One 159.753 ms gap at 100 Hz contributes 15 suspected missing frames.
# This is a synthetic input, not the historical capture.
check(100, [1, 10000001, 169753001, 179753001],
      "Min / Max interval: 10.000 / 159.753 ms", "Peak after frame  : 2",
      "Mean interval     : 59.918 ms", "Estimated missing : 15")
check(100, [1, 15000001], "Estimated missing : 1")
for stamps in ([], [1], [0, 1], [-1, 1], [2, 2], [2, 1]):
    check(100, stamps, reject=True)
check(100, [1, 2], reject=True, tail=b"\xff")
check(101, [1, 2], reject=True)
for duration in ("0", "1801", "300s"):
    proc = subprocess.run([*sys.argv[1:], "iio:device999999", duration],
                          capture_output=True, timeout=10)
    if proc.returncode != 1 or b"seconds must be 1..1800" not in proc.stderr:
        raise SystemExit(f"invalid duration accepted: {duration}")
print("PASS  MPU6500 replay: four rates, gaps, rounding, invalid timestamps, truncated input")
