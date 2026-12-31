#!/usr/bin/env python3
"""Run five interleaved rounds. Hold the shared host's measurement lock externally."""
import argparse
from collections import defaultdict
import random
import subprocess
import sys
from pathlib import Path
from statistics import median

PATHS = [(2, 20, 0), (10, 20, 0), (10, 50, 0), (10, 20, 1)]
BULK = ["0", "2", "8", "20", "sat"]


def measure(build):
    rng = random.Random(1004)
    conditions = [(path, bulk) for path in PATHS for bulk in BULK]
    for round_no in range(1, 6):
        print(f"round={round_no} start load={Path('/proc/loadavg').read_text().strip()}"
              if Path('/proc/loadavg').exists() else f"round={round_no} start", file=sys.stderr)
        rng.shuffle(conditions)
        for i, (path, bulk) in enumerate(conditions):
            # Same initial loss seed within each pair (different segmentation
            # and packet counts mean it does not target the same stream bytes).
            seed = rng.randrange(1, 2**32)
            for nagle in (("on", "off") if (round_no + i) % 2 else ("off", "on")):
                cmd = [str(build / "fipsd" / "tests" / f"fipsd_ustack_queue_{nagle}"),
                       *map(str, path), bulk, str(seed)]
                run = subprocess.run(cmd, capture_output=True, text=True, timeout=40)
                row = run.stdout.strip()
                if run.returncode or not row.startswith("sndbuf=") or "\n" in row or "link_late_us=" not in row:
                    raise RuntimeError(f"{cmd}: exit {run.returncode}\n{run.stdout}\n{run.stderr}")
                rate, rtt, loss = path
                print(f"round={round_no},path={rate},rtt={rtt},loss={loss},bulk={bulk},nagle={nagle},seed={seed},{row}",
                      flush=True)


def summarize(log):
    cells = defaultdict(dict)
    for line in log.read_text().splitlines():
        row = dict(item.split("=", 1) for item in line.split(","))
        key = (tuple(int(row[k]) for k in ("path", "rtt", "loss")), row["bulk"], row["nagle"])
        round_no = int(row["round"])
        if round_no in cells[key] or int(row["small"]) != 200:
            raise ValueError(f"bad round {round_no}: {key}")
        cells[key][round_no] = row
    keys = [(p, b, n) for p in PATHS for b in BULK for n in ("on", "off")]
    if set(keys) != set(cells) or any(set(v) != set(range(1, 6)) for v in cells.values()):
        raise ValueError("incomplete matrix")

    def stats(rows, name, factor, decimals):
        """Median of each run's quantiles, and worst single sample."""
        values = [r[name].split("/") for r in rows if r[name] != "NA"]
        if not values:
            return "NA"
        cols = list(zip(*(map(int, v) for v in values)))
        quantiles = [median(v) for v in cols[:-1]] + [max(cols[-1])]
        return "/".join(f"{v / factor:.{decimals}f}" for v in quantiles)

    def table(headers):
        print("| " + " | ".join(headers) + " |")
        print("|" + "|".join("---" for _ in headers) + "|")

    def label(key):
        (rate, rtt, loss), bulk, nagle = key
        return f"| {rate}/{rtt}/{loss} | {bulk} | {nagle} |"

    def p95(rows, name):
        return median(int(r[name].split("/")[1]) for r in rows) / 1000

    table(["Path", "Bulk", "Nagle", "Goodput", "One-way", "Internal", "Pre p95", "Bridge p95", "lwIP p95", "Post p95"])
    for key in keys:
        rows = cells[key].values()
        goodput = median(float(r["bulk_mbps"]) for r in rows)
        times = [stats(rows, k, 1000, 1) for k in ("total_us", "internal_us")]
        phases = [f"{p95(rows, k):.1f}" for k in ("pre_us", "bridge_us", "lwip_us", "post_us")]
        print(label(key), " | ".join([f"{goodput:.2f}", *times, *phases]), "|")
    print()
    table(["Path", "Bulk", "Nagle", "Socket (partial)", "Bridge", "Unsent", "Unacked", "RX bridge", "RX ooseq", "Internal",
           "Messages (count)", "Credits (count)"])
    for key in keys:
        rows = cells[key].values()
        stages = ("socket_partial", "bridge", "unsent", "unacked", "rx_bridge", "rx_ooseq", "internal")
        values = [stats(rows, name, 1024, 1) for name in stages]
        values.extend(stats(rows, name, 1, 0) for name in ("messages", "credits"))
        print(label(key), " | ".join(values), "|")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, nargs="?")
    parser.add_argument("--summarize", type=Path)
    args = parser.parse_args()
    if bool(args.build) == bool(args.summarize):
        parser.error("give a build directory or --summarize LOG")
    if args.build:
        measure(args.build)
    else:
        summarize(args.summarize)


if __name__ == "__main__":
    main()
