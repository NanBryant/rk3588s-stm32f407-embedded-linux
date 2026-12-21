"""Exercise timing logs using the existing firmware PTY harness and exact ns boundaries."""
import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile

from check_uart_timing import COLUMNS, PERIOD as P, TIMEOUT, WINDOW, check, check_counts, inspect, near_restart


def expect(value):
    if not value:
        raise SystemExit("unexpected timing test result")


def reject(fn, *args):
    try:
        fn(*args)
    except ValueError:
        return
    raise SystemExit("invalid trace accepted")


def verify_pty():
    harness, program = [str(Path(arg).resolve()) for arg in sys.argv[1:]]
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        subprocess.run([harness, program, "--record"], cwd=tmp, timeout=15, check=True)
        with contextlib.redirect_stdout(io.StringIO()):
            for name in ("normal", "loss"):
                csv = folder / f"{name}.csv"
                log = (folder / f"{name}.txt").read_text()
                link, missed = check(csv, log)
                expect(link == (name == "normal"))
                if name == "loss":
                    expect(missed >= 1)
                reject(check, csv, log.replace("Slots: planned=100", "Slots: planned=101"))
                reject(check, csv, log.replace("Link=", "Partial="))
                original = csv.read_bytes()
                attempt = subprocess.run([program, "/dev/null", "921600", "72", "1",
                                          "--samples", str(csv)], capture_output=True, timeout=3)
                expect(attempt.returncode == 1 and original == csv.read_bytes())
        for options in (["--rr", "0"], ["--samples"], ["--samples", "x", "--samples", "y"]):
            attempt = subprocess.run([program, "/dev/null", "921600", "72", "1", *options],
                                     cwd=tmp, capture_output=True, timeout=3)
            expect(attempt.returncode == 64)


def boundaries():
    base = P
    rows = [COLUMNS,
            [0, base, base, base + 1, base + P, "matched"],
            [1, 2*P, 2*P, 2*P + 1, 3*P + 1, "matched"],
            [3, 4*P, 5*P + 1, 0, 5*P + 1, "expired"],
            [5, 6*P, 6*P, 6*P + 1, 6*P + TIMEOUT, "timeout"],
            [25, 26*P, 26*P, 26*P + 1, 26*P + 2, "matched"]]
    slots, skip, _, _ = inspect(iter(rows), 26)
    expect(slots == (26, 2, 1, 22, 1) and skip == (1, 1, 1, 19))
    reject(inspect, iter(rows[:-1]), 26)
    reject(inspect, iter(rows), 26, [base, base + P])
    for index, column, wrong in ((1, 3, 0), (1, 4, base - 1), (2, 0, 2),
                                 (3, 3, 42), (4, 4, 6*P + TIMEOUT - 1), (5, 5, "bad")):
        broken = [row.copy() for row in rows]
        broken[index][column] = wrong
        reject(inspect, iter(broken), 26)
    expect(near_restart(WINDOW, [2*WINDOW]))
    expect(not near_restart(WINDOW - 1, [2*WINDOW]))


def counter_wrap():
    with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
        d = Path(tmp)
        for name in ("before", "after"):
            (d / f"{name}.txt").write_text(
                "bench=1 mode=0 reason=0 boot=5 session=0 last=0 target=(0,0) result=0\n")
        for label, rx, tx in (("start", 2**32 - 20, 42), ("end", 132, 154)):
            (d / f"count-{label}.txt").write_text(
                f"rx={rx} tx={tx} frame=0 overrun=0 parity=0 brk=0 buf_overrun=0\n")
        check_counts(d, 1)
        reject(check_counts, d, 2)
        f = d / "count-end.txt"
        f.write_text(f.read_text().replace("frame=0", "frame=1"))
        reject(check_counts, d, 1)


if __name__ == "__main__":
    verify_pty()
    boundaries()
    counter_wrap()
    print("PASS  UART recording: replay, timeout, no overwrite, boundaries, counter wrap and malformed logs")
