#!/usr/bin/env python3
"""离线核对 test_spi.sh 的完整成功日志，可附带首次测试后的零基线计数。"""
import argparse
from collections import Counter
from datetime import datetime
from pathlib import Path
import re

LENGTHS = (1, 2, 3, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 256, 257, 1024, 4096)
RATES = (500000, 1000000, 4000000, 8000000)
MODES = (0, 3)
USER = len(RATES) * len(MODES) * 16
KERNEL = 3


def require(ok, detail):
    if not ok:
        raise ValueError(detail)


def totals(rounds):
    count = rounds * len(LENGTHS)
    size = rounds * sum(LENGTHS)
    return dict(messages=count, transfers=count, bytes=size, bytes_tx=size,
                bytes_rx=size, errors=0, timedout=0)


def check_log(path):
    lines = iter(path.read_text(encoding="utf-8").splitlines())

    def expect(line):
        seen = next(lines, None)
        require(seen == line, f"expected {line!r}, got {seen!r}")

    def irq():
        line = next(lines, "")
        match = re.fullmatch(r"\s*\d+:\s+((?:\d+\s+)+)GICv3\s+\d+\s+Level\s+feb00000\.spi\s*", line)
        require(match, f"unexpected IRQ row {line!r}")
        return sum(map(int, match[1].split()))

    def delta(name, rounds):
        expect(name + "".join(f" {k}={v}" for k, v in totals(rounds).items()))

    datetime.fromisoformat(next(lines, ""))
    expect("5.10.160-rockchip-rk3588")
    start = irq()
    expect("spi0.0 original_mode=0 bpw=8 limit_hz=50000000")
    usec = 0
    for mode in MODES:
        for hz in RATES:
            prefix = (f"mode={mode} requested_hz={hz} frames={16 * len(LENGTHS)} "
                      f"bytes={16 * sum(LENGTHS)} ")
            line = next(lines, "")
            m = re.fullmatch(re.escape(prefix) + r"elapsed_us=(\d+) max_ioctl_us=(\d+)", line)
            require(m and int(m[1]) >= int(m[2]) > 0, f"bad series {line!r}")
            usec += int(m[1])
    expect(f"PASS  spidev external loop: frames={USER * len(LENGTHS)} restored_mode=0")
    delta("spidev", USER)
    mid = irq()
    for i in range(1, KERNEL + 1):
        expect(f"runs={i} status=0 passed={len(LENGTHS)} bytes={sum(LENGTHS)} "
               f"len={LENGTHS[-1]} actual={LENGTHS[-1]} mismatch=-1")
    delta("rk_spi_loop", KERNEL)
    end = irq()
    require(start <= mid <= end, "IRQ counter decreased")
    expect("PASS  SPI0 external loop and kernel counters")
    expect("PASS  spidev restored, override empty, module absent")
    expect("Final status 0")
    require(next(lines, None) is None, "extra data after final status")
    return start, mid, end, usec


def check_stats(path, first, last):
    # 仅当本次为开机后第一轮时，才能用累计直方图与本次增量直接比较。
    require(first == 0, "need a zero baseline")
    stats = {}
    for row in path.read_text(encoding="utf-8").splitlines():
        key, sep, value = row.partition("=")
        require(key and sep and key not in stats, f"duplicate or invalid row {row!r}")
        stats[key] = value
    count = USER + KERNEL
    wanted = totals(count)
    wanted.update(driver="spidev", driver_override="", spidev_node="present",
                  rk_spi_loop="absent", spi0_irq=last, spi_sync=wanted["messages"],
                  spi_async=0, transfers_split_maxsize=0)
    hist = Counter(n.bit_length() - 1 for n in LENGTHS)
    for i in range(17):
        bucket = ("0-1" if not i else "65536+" if i == 16
                  else f"{1 << i}-{(2 << i) - 1}")
        wanted[f"transfer_bytes_histo_{bucket}"] = hist[i] * count
    for key, value in wanted.items():
        require(stats.get(key) == str(value), f"{key}: need {value}, got {stats.get(key)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--from-zero", type=Path, metavar="STATS")
    args = parser.parse_args()
    try:
        first, middle, last, us = check_log(args.log)
        if args.from_zero:
            check_stats(args.from_zero, first, last)
            print("PASS  SPI counters, 17 histogram bins and restored driver")
        print(f"PASS  SPI log: frames={(USER + KERNEL) * len(LENGTHS)} "
              f"bytes_each={(USER + KERNEL) * sum(LENGTHS)} user_us={us} "
              f"irq_delta={middle - first}+{last - middle}")
    except (ValueError, OSError) as exc:
        raise SystemExit(f"FAIL  {exc}") from exc
