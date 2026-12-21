"""离线核对 test_opi.sh --all 或 --iio-long 保存的实板证据。只读本地结果目录。"""
import argparse
import re
import struct
from pathlib import Path


def require(ok, reason):
    if not ok:
        raise SystemExit(f"FAIL  {reason}")


def irq_count(path):
    lines = path.read_text().splitlines()
    require(len(lines) == 1, path)
    fields = lines[0].split()
    require(fields and fields[0].rstrip(":").isdigit() and fields[-1] == "rk_mpu6500-drdy", path)
    counts = []
    for field in fields[1:]:
        if not field.isdigit():
            break
        counts.append(int(field))
    require(counts, path)
    return fields[0], sum(counts)


def check_iio(folder, long_run=False):
    rows = (folder / "summary.txt").read_text().splitlines()[1:]
    expected = {f"100hz-10s-{n}": (100, 10) for n in (1, 2, 3)}
    expected["100hz-30s"] = (100, 30)
    expected.update({f"{hz}hz-5s": (hz, 5) for hz in (125, 200, 250)})
    if long_run:
        expected = {"100hz-1800s": (100, 1800)}
    total = 0
    for row in rows:
        name, *values = row.split()
        hz, duration, n, size, missing, irqs, calls, errors, full, pushed = map(int, values)
        require(expected.pop(name, None) == (hz, duration), name)
        raw = (folder / (name + ".bin")).read_bytes()
        require(len(raw) == size == 24 * n and n >= 2, f"{name} length")
        stamps = [ts for (ts,) in struct.iter_unpack("<16xq", raw)]
        gaps = [b - a for a, b in zip(stamps, stamps[1:])]
        require(stamps[0] > 0 and min(gaps) > 0, f"{name} timestamps")
        # 按纳秒精确地四舍五入到周期数，避免再次依赖采集工具的浮点实现。
        period = 10**9 // hz
        estimate = sum(max(0, (gap + period // 2) // period - 1) for gap in gaps)
        irq, before = irq_count(folder / (name + ".irq-before"))
        irq_after, after = irq_count(folder / (name + ".irq-after"))
        require(irq == irq_after, f"{name} IRQ changed")
        require(after - before == irqs == calls == pushed == n, f"{name} counts")
        require(estimate == missing == errors == full == 0, f"{name} gaps/errors")
        require(n >= hz * duration, f"{name} low frame count")
        rate = (n - 1) * 1e9 / (stamps[-1] - stamps[0])
        log = (folder / (name + ".log")).read_text()
        for key, count in (("irqs", irqs), ("handlers", calls), ("pushed", pushed),
                           ("read_errors", errors), ("push_errors", full)):
            require(re.findall(rf"^diag_{key}=(\d+)$", log, re.M) == [str(count)],
                    f"{name} diag_{key}")
        require(f"Target: {hz} Hz, duration: {duration} s" in log and
                re.search(rf"^Received frames +: {n}$", log, re.M) and
                re.search(rf"^Estimated missing +: {estimate}$", log, re.M),
                f"{name} capture summary")
        wall = re.findall(r"^Elapsed wall time +: (\d+\.\d+) s$", log, re.M)
        require(len(wall) == 1 and float(wall[0]) >= duration and "(interrupted)" not in log,
                f"{name} incomplete capture")
        if long_run:
            ordered = sorted(gaps)
            print(f"Interval ms: min={ordered[0]/1e6:.3f} "
                  f"P99={ordered[(99*len(gaps)-1)//100]/1e6:.3f} "
                  f"P99.9={ordered[(999*len(gaps)-1)//1000]/1e6:.3f} "
                  f"peak_after={gaps.index(ordered[-1])+1}")
        print(f"{name:14} frames={n} irq_delta={irqs} Hz={rate:.2f} "
              f"max_ms={max(gaps)/1e6:.3f} estimated_missing={estimate}")
        total += n
    require(not expected, f"missing {list(expected)}")
    cleanup = (folder / "cleanup.log").read_text().strip()
    require(cleanup == "loaded_by_test=1 cleanup_failed=0 test_status=0", "IIO cleanup")
    print(f"PASS  IIO: {total} timestamps, IRQ and buffer counts")


def check_motion(folder):
    initial = (folder / "before.txt").read_text().strip()
    first = re.fullmatch(r"bench=1 mode=0 reason=\d+ boot=(\d+) session=(\d+) "
                         r"last=\d+ target=\(0,0\) result=0", initial)
    require(first, "initial OFF query")
    boot, previous = map(int, first.groups())
    log = (folder / "board.log").read_text()
    require(initial in log, "initial query missing in board log")
    for num in range(1, 4):
        lines = (folder / f"bench-{num}.txt").read_text().splitlines()
        replies = [line for line in lines if line.startswith("gen=")]
        require(len(replies) == 6, f"bench {num} reply count")
        require(lines[-1] == "PASS  zero-target bench: peer reported communication timeout"
                and "\n".join(lines) in log, f"bench {num} board log")
        states = []
        for line in replies:
            fields = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}
            require(boot and fields["boot"] == boot, "boot changed")
            require(line.endswith("target=(0,0)"), "nonzero target")
            require(fields["valid"] == fields["link"] == 1, "invalid feedback")
            require(not any(fields[k] for k in ("error", "timeouts", "crc", "result")), line)
            states.append((fields["mode"], fields["owned"], fields["session"], fields["last"]))
        session = previous + 1
        require(states[0][:3] == (0, 0, previous) and
                states[1:] == [(1, 1, session, 0)] +
                [(2, 1, session, seq) for seq in (1, 2, 3)] +
                [(0, 0, session, 3)], f"bench {num} states")
        require(fields["last"] == fields["reason"] == 3, "unexpected stop reason")
        previous = session
    require("PASS  three zero-target sessions, no CRC errors or transaction timeouts" in log
            and "PASS  UART3 settings restored" in log and log.rstrip().endswith("Final status 0"),
            "board cleanup")
    print("PASS  motion: three sessions, zero targets, timeout OFF and UART restore")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iio-long", action="store_true", help="仅核对连续 1800 s 的 100 Hz 采集")
    parser.add_argument("results", type=Path)
    args = parser.parse_args()
    try:
        check_iio(args.results / "iio", args.iio_long)
        if args.iio_long:
            log = (args.results / "board.log").read_text()
            require(log.rstrip().endswith("Final status 0"), "board cleanup")
        else:
            check_motion(args.results)
    except (OSError, ValueError, KeyError, struct.error) as exc:
        raise SystemExit(f"FAIL  invalid or missing evidence: {exc}") from exc
