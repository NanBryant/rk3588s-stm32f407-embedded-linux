"""从 uart_periodic 的 CSV 和终端记录复算 100 Hz 周期，可对齐同一次启动的服务重试时间。"""
import argparse
import csv
import re
from bisect import bisect_left
from decimal import Decimal, InvalidOperation
from pathlib import Path

PERIOD = 10_000_000
TIMEOUT = 200_000_000
WINDOW = 15_000_000
COLUMNS = "slot,due_ns,start_ns,submit_ns,finish_ns,status".split(",")


def require(test, message):
    if not test:
        raise ValueError(message)


def numbers(log, pattern):
    matches = re.findall("^" + pattern + "$", log, re.M)
    require(len(matches) == 1, f"missing or duplicate log field {pattern}")
    return tuple(map(int, matches[0]))


def read_restarts(path):
    times = []
    for line in path.read_text().splitlines():
        require(re.fullmatch(r"\d+\.\d{1,9}", line), "expected monotonic seconds, one per line")
        value = int(Decimal(line) * 10**9)
        require(not times or times[-1] < value, "unordered restart events")
        times.append(value)
    require(times, "empty restart list")
    return times


def near_restart(due, times):
    i = bisect_left(times, due - WINDOW)
    return i < len(times) and times[i] <= due + WINDOW


def inspect(rows, total, restarts=(), examples=None):
    """一个 CSV 行代表一次调度决策。跳过的周期由绝对时间推导，不能当作已发送。"""
    require(next(rows, None) == COLUMNS, "CSV header")
    slot = base = previous = 0
    on_time = late = skipped = timeout = 0
    expired = guard = busy = timeout_busy = 0
    near = near_bad = bad = 0
    delays = {k: [] for k in ("wake", "submit", "after_submit", "rtt", "total")}
    for line, row in enumerate(rows, 2):
        require(len(row) == 6, f"row {line}: number of fields")
        index, due, start, submit, end = map(int, row[:5])
        status = row[5]
        if line == 2:
            base = due
        require(index == slot < total and due == base + slot * PERIOD and
                0 < due <= start <= end and previous <= due, f"row {line}: order or schedule")
        delays["wake"].append(start - due)
        # 完成时刻恰好是下一次发起时刻时，下一周期仍可用。
        span = min(total - slot, max(1, (end - due + PERIOD - 1) // PERIOD))
        if status == "expired":
            require(submit == 0 and end == start >= due + PERIOD, f"row {line}: expiry")
            full = min(span, (end - due) // PERIOD)
            expired += full
            guard += span - full
            skipped += span
        else:
            require(start < due + PERIOD and start <= submit <= end, f"row {line}: submission")
            skipped += span - 1
            if status == "timeout":
                require(end >= start + TIMEOUT, f"row {line}: premature timeout")
                timeout += 1
                timeout_busy += span - 1
            else:
                require(status == "matched" and end < start + TIMEOUT, f"row {line}: match")
                busy += span - 1
                delays["submit"].append(submit - start)
                delays["after_submit"].append(end - submit)
                delays["rtt"].append(end - start)
                delays["total"].append(end - due)
                if end <= due + PERIOD:
                    on_time += 1
                else:
                    late += 1
        abnormal = status != "matched" or end > due + PERIOD
        bad += abnormal
        if abnormal and examples is not None and len(examples) < 5:
            result = "late" if status == "matched" else status
            examples.append(f"slot={index} {result} wake_ms={(start-due)/1e6:.3f} "
                            f"elapsed_ms={(end-due)/1e6:.3f} "
                            f"skipped={span if status == 'expired' else span - 1}")
        if restarts and near_restart(due, restarts):
            near += 1
            near_bad += abnormal
        previous = end
        slot += span
    require(slot == total and total == on_time + late + skipped + timeout, "incomplete trace")
    if restarts:
        require(restarts[0] <= base and restarts[-1] >= base + total * PERIOD,
                "restart list does not bracket the test")
    return ((total, on_time, late, skipped, timeout), (expired, guard, busy, timeout_busy),
            delays, (bad, near_bad, near))


def check_counts(folder, frames):
    """专用于 test_uart_timing.sh 的两次 QUERY 与 72 字节 ECHO。"""
    before = (folder / "before.txt").read_text().strip()
    after = (folder / "after.txt").read_text().strip()
    require(before == after and re.fullmatch(
        r"bench=1 mode=0 reason=\d+ boot=[1-9]\d* session=\d+ last=\d+ target=\(0,0\) result=0",
        before), "expected two identical idle queries")
    pattern = (r"rx=(\d+) tx=(\d+) frame=(\d+) overrun=(\d+) "
               r"parity=(\d+) brk=(\d+) buf_overrun=(\d+)")
    begin, end = (numbers((folder / f"count-{name}.txt").read_text(), pattern)
                  for name in ("start", "end"))
    require(max(begin + end) < 2**32, "invalid serial counter")
    rx, tx, *errors = [(y - x) % 2**32 for x, y in zip(begin, end)]
    print(f"TIOCGICOUNT rx={rx} tx={tx} errors={sum(errors)}")
    require((rx, tx) == (frames * 72 + 80, frames * 72 + 40) and not any(errors),
            "unexpected UART byte or error counters")


def check(path, log, restarts=(), counts=None):
    seconds, total = numbers(log, r"UART \d+ 8N1 \| 100 Hz \| \d+ bytes/frame \| (\d+) s \| (\d+) slots")
    require(0 < total == 100 * seconds, "duration")
    examples = []
    with path.open(newline="") as file:
        slots, skip, delays, hits = inspect(csv.reader(file), total, restarts, examples)
    require(slots == numbers(log, r"Slots: planned=(\d+) on_time=(\d+) late=(\d+) skipped=(\d+) timeout=(\d+)"),
            "slot counts disagree")
    require(skip == numbers(log, r"Skip: pre_expired=(\d+) pre_guard=(\d+) reply_busy=(\d+) timeout_busy=(\d+)"),
            "skip counts disagree")
    _, on_time, late, skipped, timeout = slots
    tx, matched, lost, other = numbers(log, r"TX=(\d+) matched=(\d+) timeout=(\d+) unexpected=(\d+)")
    require((tx, matched, lost) == (total - skipped, on_time + late, timeout), "transaction counts")
    errors = numbers(log, r"CRC=(\d+) length=(\d+) version=(\d+) expired=(\d+) pending=(\d+)")
    link = matched > 0 and not (lost or other or any(errors))
    missed = total - on_time
    allowed = total // 10000
    deadline = "MISS" if missed else "PASS"
    budget = "PASS" if missed <= allowed else "MISS"
    expected = (f"On-time={100.0 * on_time / total:.5f}% missed={missed} allowed={allowed} "
                f"target(99.99%)={budget}")
    require(expected in log.splitlines() and
            f"Link={'PASS' if link else 'FAIL'} 10ms={deadline}" in log.splitlines(),
            "incomplete or contradictory verdict")
    print(f"{path.name} planned={total} tx={tx} matched={matched} on_time={on_time} "
          f"late={late} skipped={skipped} timeout={timeout}")
    print(f"accounting=OK link={'PASS' if link else 'FAIL'} 10ms={deadline} {expected}")
    for name, values in delays.items():
        if values:
            values.sort()
            n = len(values)
            print(f"{name:12} ms P99={values[(99*n-1)//100]/1e6:.3f} "
                  f"P99.9={values[(999*n-1)//1000]/1e6:.3f} max={values[-1]/1e6:.3f}")
    for event in examples:
        print(event)
    if restarts:
        bad, near_bad, near = hits
        print(f"within +/-15ms: abnormal={near_bad}/{bad} all={near}/{len(delays['wake'])}")
    if counts is not None:
        require(link and "UART 921600 8N1 | 100 Hz | 72 bytes/frame" in log, "expected clean 72-byte test")
        check_counts(counts, matched)
    return link, missed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path)
    parser.add_argument("log", type=Path)
    parser.add_argument("--restarts", type=Path, help="同一次启动、覆盖测试的单调秒时间戳")
    parser.add_argument("--counts", type=Path, help="包含两次查询与 TIOCGICOUNT 记录的板测目录")
    parser.add_argument("--strict", action="store_true", help="有任一未准时周期时返回 2")
    args = parser.parse_args()
    try:
        events = read_restarts(args.restarts) if args.restarts else ()
        link, missed = check(args.samples, args.log.read_text(), events, args.counts)
    except (OSError, ValueError, InvalidOperation, csv.Error) as exc:
        raise SystemExit(f"FAIL  {exc}") from exc
    return 1 if not link else 2 if args.strict and missed else 0


if __name__ == "__main__":
    raise SystemExit(main())
