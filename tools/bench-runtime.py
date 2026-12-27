"""Compare Reaver boot and steady-state GC on pinned Linux CPUs."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import resource
from statistics import median
import subprocess
import tempfile
import time


def cpu_ticks(cpu):
    with open("/proc/stat") as stats:
        for line in stats:
            name, *values = line.split()
            if name == f"cpu{cpu}":
                ticks = list(map(int, values[:8]))
                return sum(ticks), ticks[3]
    raise ValueError(f"CPU {cpu} is offline")


def wait_for_idle(cpu):
    # Bound the wait. Keep and flag busy blocks, never select by elapsed time.
    total, idle = cpu_ticks(cpu)
    for _ in range(10):
        time.sleep(0.15)
        end, free = cpu_ticks(cpu)
        if end > total and free - idle >= 0.85 * (end - total):
            return True
        total, idle = end, free
    return False


def measure(command, env, boot):
    # A pipe wakes a reader on every burst of Wisp diagnostics. File creation,
    # reading, validation and deletion all stay outside the timed section.
    with (tempfile.TemporaryDirectory() as cwd, tempfile.TemporaryFile() as out,
          tempfile.TemporaryFile() as err):
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
        start = time.perf_counter_ns()
        result = subprocess.run(command, env=env, cwd=cwd, stdin=subprocess.DEVNULL,
                                stdout=out, stderr=err)
        wall = time.perf_counter_ns() - start
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        out.seek(0)
        err.seek(0)
        if result.returncode:
            raise RuntimeError(f"{command} exited {result.returncode}: {err.read()[-2000:]!r}")
        row = {"wall_ns": wall}
        for key in ("ru_utime", "ru_stime", "ru_nvcsw", "ru_nivcsw", "ru_majflt", "ru_minflt"):
            row[key] = getattr(after, key) - getattr(before, key)
        if boot:
            size = (Path(cwd) / "snap/arena.dat").stat().st_size
            if not size:
                raise ValueError("Empty Reaver snapshot")
            row.update(snapshot_bytes=size, ns=wall,
                       hashes=[hashlib.sha256(f.read()).hexdigest() for f in (out, err)])
        else:
            rounds = [json.loads(line) for line in out]
            if len(rounds) != int(command[-1]) or any(
                (r["round"], r["objects"], r["live_percent"]) != (i, 500000, 10)
                or not r["retained_bytes"] or not r["cycle_ns"]
                for i, r in enumerate(rounds)
            ):
                raise ValueError("Invalid bench_gc2 output")
            # First map the heap, then grow it around the previous live chain.
            # cycle_ns already includes mark_ns and waits for sweep completion.
            row.update(rounds=rounds, ns=median(r["alloc_ns"] + r["cycle_ns"]
                                               for r in rounds[2:]))
        return row


def summarize(rows, phase=None):
    def elapsed(row):
        if phase is None:
            return row["ns"]
        return median(r[phase] for r in row["rounds"][2:])

    # Each block contributes one log ratio. Symmetric order cancels linear
    # drift in log time. Use order statistics for a two-sided median interval.
    ratios = sorted(math.exp(sum((1 if r["build"] == "B" else -1) * math.log(elapsed(r))
                                 for r in rows[i:i+4]) / 2)
                    for i in range(0, len(rows), 4))
    n = len(ratios)
    k = 0
    while 2 * sum(math.comb(n, j) for j in range(k + 1)) <= 0.05 * 2**n:
        k += 1
    ratio = median(ratios)
    return {"ms": {b: median(elapsed(r) for r in rows if r["build"] == b) / 1e6
                   for b in "AB"},
            "ratio": ratio, "relative_mad": median(abs(r - ratio) for r in ratios) / ratio,
            "interval": [ratios[k-1], ratios[-k]],
            "block_ratios": ratios}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after"):
        parser.add_argument("--" + name, nargs=2, type=Path, metavar=("WISP", "BENCH_GC2"),
                            required=True)
    parser.add_argument("--cpu", type=int, action="append", required=True)
    parser.add_argument("--reaver-src", type=Path, default=Path("reaver/src"))
    parser.add_argument("--blocks", type=int, default=12)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if not 6 <= args.blocks <= 1000:
        parser.error("use 6 to 1000 blocks for the median interval")
    cpus = list(dict.fromkeys(args.cpu))
    if not set(cpus) <= os.sched_getaffinity(0):
        parser.error("requested CPU outside allowed affinity")
    src = args.reaver_src.resolve(strict=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("ENKI_", "PL_"))}
    samples = {(cpu, case): [] for cpu in cpus for case in ("boot", "gc")}
    hashes = set()
    retained = set()
    with args.output.open("x") as log, tempfile.TemporaryDirectory() as tmp:
        commands = {}
        for build, (wisp, gc) in zip("AB", (args.before, args.after)):
            commands[build] = {
                "boot": [str(wisp.resolve(strict=True)), "--file-root", str(src),
                         str(src / "plan"), "reaver", "main"],
                "gc": [str(gc.resolve(strict=True)), "500000", "10", "17"],
            }
            (Path(tmp) / build).mkdir()
        print(json.dumps({"commands": commands, "blocks": args.blocks, "cpus": cpus}), file=log)
        for block in range(args.blocks + 1):
            order = "AB" if block == 0 else ("ABBA" if block % 2 else "BAAB")
            for cpu in (cpus if block % 2 else cpus[::-1]):
                os.sched_setaffinity(0, {cpu})
                for case in ("boot", "gc"):
                    idle = wait_for_idle(cpu)
                    for build in order:
                        settings = (dict(PL_CODECACHE_DIR=str(Path(tmp) / build)) if case == "boot"
                                    else dict(PL_JIT="1", PL_JIT_THRESHOLD="1", PL_BATCH="1",
                                              PL_JIT_STATS="1"))
                        row = measure(commands[build][case], dict(env, **settings), case == "boot")
                        row.update(cpu=cpu, case=case, build=build, block=block, idle=idle)
                        print(json.dumps(row), file=log, flush=True)
                        if case == "boot":
                            hashes.add(tuple(row["hashes"]))
                        else:
                            retained.update(r["retained_bytes"] for r in row["rounds"])
                        if len(hashes) > 1 or len(retained) > 1:
                            raise ValueError("Boot output or live heap differs across runs")
                        if block:
                            samples[cpu, case].append(row)
        for (cpu, case), rows in samples.items():
            busy = len({r["block"] for r in rows if not r["idle"]})
            metrics = {"boot": None} if case == "boot" else {
                "alloc+gc": None, "alloc": "alloc_ns", "gc": "cycle_ns"
            }
            for label, phase in metrics.items():
                result = summarize(rows, phase)
                print(json.dumps(dict(cpu=cpu, case=case, metric=label, summary=result,
                                      busy_blocks=busy)), file=log)
                low, high = result["interval"]
                delta = result["ratio"] - 1
                ms = result["ms"]
                print(f'CPU {cpu} {label}: {ms["A"]:.3f} -> {ms["B"]:.3f} ms, '
                      f'paired {delta:+.2%} [95% {low-1:+.2%}, {high-1:+.2%}], '
                      f'MAD {result["relative_mad"]:.2%}, {busy} busy blocks'
                      + (' (inconclusive)' if low <= 1 <= high else ''))


if __name__ == "__main__":
    main()
