#!/usr/bin/env python3
"""Compare sampled GRHSIM P1 stragglers, for example
python3 grhsim_frontier.py --limit 512 phase.tsv tasks.tsv scans.tsv

Each sample contributes the lane finishing last (max t1, lowest lane on a
tie) to each island and to the global summary. Span = max(t1) - min(t0).
Start skew + body + blocked + residual = span. OOO ticks are part of the
residual. These profiled intervals include instrumentation costs.
"""

import argparse
from collections import Counter, namedtuple
from itertools import islice

HEADER = "sample eval r0 r1 lane island t0 t1 t2 t3 t4 t5 body_ticks blocked_ticks waits"
SCAN = "ooo_ticks ooo_scans"
METRICS = ("span", "start_skew", "body", "blocked", "residual", "waits",
           "ooo_ticks", "ooo_scans", "remaining")


def summarize(stream, limit=None):
    magic, *parts = stream.readline().rstrip().split("\t")
    if magic != "#GrhFrontierSamples01":
        raise ValueError("expected #GrhFrontierSamples01")
    meta = dict(part.split("=", 1) for part in parts)
    detail = int(meta.get("detail", 1))
    islands, lanes, threads = (int(meta[k]) for k in ("islands", "lanes", "threads"))
    if detail not in (0, 1, 2) or min(lanes, islands) < 1 or threads != islands * lanes:
        raise ValueError("invalid frontier topology or detail")
    columns = HEADER.split() + (SCAN.split() if detail == 2 else [])
    if stream.readline().rstrip().split("\t") != columns:
        raise ValueError(f"column mismatch for detail {detail}")
    Row = namedtuple("Row", columns)
    sums = {"global": Counter(), **{f"I{i}": Counter() for i in range(islands)}}
    wins = Counter()

    def record(name, rows):
        start = min(row.t0 for row in rows)
        last = max(rows, key=lambda row: row.t1)
        totals = sums[name]
        totals.update(span=last.t1 - start, start_skew=last.t0 - start)
        if detail:
            residual = last.t1 - last.t0 - last.body_ticks - last.blocked_ticks
            totals.update(body=last.body_ticks, blocked=last.blocked_ticks,
                          residual=residual, waits=last.waits)
            if detail == 2:
                totals.update(ooo_ticks=last.ooo_ticks, ooo_scans=last.ooo_scans,
                              remaining=residual - last.ooo_ticks)
        return last.island

    count = 0
    while limit is None or count < limit:
        lines = list(islice(stream, threads))
        if not lines:
            break
        if len(lines) != threads:
            raise ValueError(f"truncated sample {count}")
        batch = []
        for lane, line in enumerate(lines):
            fields = line.rstrip().split("\t")
            if len(fields) != len(columns):
                raise ValueError(f"bad column count at sample {count}, lane {lane}")
            row = Row(*map(int, fields))
            if (row.sample != count or row.lane != lane or row.island != lane // lanes
                    or (batch and row[:4] != batch[0][:4])):
                raise ValueError(f"unexpected sample or lane order at sample {count}, lane {lane}")
            if min(row) < 0 or row.r1 < row.r0 or row.t1 < row.t0:
                raise ValueError(f"invalid counters at sample {count}, lane {lane}")
            if detail and row.body_ticks + row.blocked_ticks + getattr(row, "ooo_ticks", 0) > row.t1 - row.t0:
                raise ValueError(f"timed intervals exceed P1 at sample {count}, lane {lane}")
            batch.append(row)
        wins[f"I{record('global', batch)}"] += 1
        for i in range(islands):
            record(f"I{i}", batch[i * lanes:(i + 1) * lanes])
        count += 1
    if not count:
        raise ValueError("no samples")
    result = {}
    for group, totals in sums.items():
        result[group] = {key: value / count for key, value in totals.items()}
        if group != "global":
            result[group]["win_pct"] = 100 * wins[group] / count
    return detail, count, result


def self_test():
    from io import StringIO

    for detail in range(3):
        meta = "#GrhFrontierSamples01\tthreads=4\tislands=2\tlanes=2"
        if detail != 1:
            meta += f"\tdetail={detail}"
        header = HEADER + (" " + SCAN if detail == 2 else "")
        text = meta + "\n" + header.replace(" ", "\t") + "\n"
        for lane, end in enumerate((20, 30, 40, 40)):
            row = [0, 3, 0, 55, lane, lane // 2, lane, end, 41, 42, 43, 44]
            row.extend([8, 3, 1] if detail else [0, 0, 0])
            if detail == 2:
                row.extend([4, 2])
            text += "\t".join(map(str, row)) + "\n"
        mode, count, report = summarize(StringIO(text))
        g = report["global"]
        assert (mode, count, g["span"], g["start_skew"]) == (detail, 1, 40, 2)
        assert report["I0"]["span"] == 30 and report["I1"]["win_pct"] == 100
        assert g.get("residual") == (27 if detail else None)
        assert g.get("remaining") == (23 if detail == 2 else None)
        for invalid in (text.rsplit("\n", 2)[0], text.replace("\t20\t", "\t1\t", 1) if detail else ""):
            try:
                summarize(StringIO(invalid))
            except ValueError:
                continue
            raise AssertionError("accepted invalid input")
    print("frontier self-test passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="*")
    parser.add_argument("--limit", type=int, help="first N samples per file")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.paths:
        parser.error("provide at least one frontier TSV")
    if args.limit is not None and args.limit < 1:
        parser.error("--limit must be positive")
    runs = []
    for path in args.paths:
        try:
            with open(path) as stream:
                runs.append(summarize(stream, args.limit))
        except (OSError, ValueError, KeyError) as error:
            parser.error(f"{path}: {error}")
    print("Mean ticks except event counts and global-win percentage. n/a = unmeasured.")
    for i, (detail, count, _) in enumerate(runs):
        print(f"R{i} detail={detail} samples={count} {args.paths[i]}")
    print(f"{'group':<10}{'metric':<14}" + "".join(f"{'R'+str(i):>13}" for i in range(len(runs))))
    for group in dict.fromkeys(g for _, _, result in runs for g in result):
        for metric in METRICS + (() if group == "global" else ("win_pct",)):
            cells = [result.get(group, {}).get(metric) for _, _, result in runs]
            print(f"{group:<10}{metric:<14}" + "".join(
                f"{v:13.2f}" if v is not None else f"{'n/a':>13}" for v in cells))


if __name__ == "__main__":
    main()
