#!/usr/bin/env python3
"""Validate saved sbpipe evidence without root or a running module."""
import re
import sys
from pathlib import Path


def require(ok, message):
    if not ok:
        raise SystemExit("FAIL: " + message)


base = Path(sys.argv[1] if len(sys.argv) == 2 else "results")
suite = (base / "tests.log").read_text()
kernel = (base / "dmesg.log").read_bytes()
window = (base / "dmesg-test.log").read_bytes()
lines = window.splitlines()
require(lines and window in kernel, "dmesg window not present verbatim")
markers = [re.search(rb"(sbpipe-test-\d+-\d+) " + label + rb"$", line)
           for line, label in [(lines[0], b"BEGIN"), (lines[-1], b"END")]]
require(all(markers) and markers[0][1] == markers[1][1], "marker mismatch")
require(not re.search(rb"\b(?:oops|BUG|WARNING)\b", window, re.I), "kernel diagnostic")
passed = set(re.findall(r"^PASS (T\d+)\b", suite, re.M))
require(passed == {f"T{i:02}" for i in range(1, 22)}, "missing or unknown test")
require(suite.rstrip().endswith("Unexpected failures: 0"), "suite errors")
require("expected failure of T02, exit=1" in suite and
        "errno=110" in (base / "negative.log").read_text(), "negative test missing")
print(f"{len(passed)} test IDs passed; {len(lines)} kernel lines between matching markers")
total = 0
for node in range(2):
    log = (base / f"node{node}.log").read_text()
    require(f"T13 /dev/sbpipe{node}\n" + log in suite, "stress log mismatch")
    result = re.search(r"elapsed=([\d.]+)s written=(\d+) read=(\d+) invalid_or_duplicate=0\nPASS T13", log)
    require(result and float(result[1]) >= 60 and result[2] == result[3], "stress mismatch")
    for role in ("writer", "reader"):
        counts = dict(re.findall(rf"^{role}\[(\d+)\]=(\d+)$", log, re.M))
        require(set(counts) == set("0123") and min(map(int, counts.values())) > 0 and
                sum(map(int, counts.values())) == int(result[2]), "worker totals")
    total += int(result[2])
    print(f"sbpipe{node}: {result[1]} s, {result[2]} records, 4 writers, 4 readers")
    for cap in (97, 257, 1021):
        require(f"model /dev/sbpipe{node} cap={cap} steps=4096 " in suite, "missing model")
    for pattern in ("race", "dup"):
        require(suite.count(f"{pattern} /dev/sbpipe{node}:") == 3, pattern)
for t in ("T19", "T20", "T21"):
    require(suite.count("PASS " + t + "\n") == 6, t)
print(f"Total: {total} records. Linear reference: {6 * 4096} operations.")
