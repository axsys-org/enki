#!/usr/bin/env python3
"""Summarize --profile CSV or a still-running CLIM test log (milliseconds)."""
import csv
import math
from pathlib import Path
import re
import sys
from collections import defaultdict

path = Path(sys.argv[1])
if path.suffix == '.csv':
    rows = [(r['phase'], int(r['nanoseconds'])) for r in csv.DictReader(path.open())]
else:
    rows = [(name, int(ns)) for name, ns in re.findall(
        r'CLIM_PROFILE,([^,\n]+),(\d+)', path.read_text(errors='replace'))]
groups = defaultdict(list)
for name, ns in rows:
    groups[name].append(ns / 1_000_000)
print(f'{"phase":28} {"n":>5} {"p50 ms":>10} {"p95 ms":>10} {"max ms":>10}')
for name, samples in sorted(groups.items()):
    samples.sort()
    percentile = lambda p: samples[max(0, math.ceil(p * len(samples)) - 1)]
    print(f'{name:28} {len(samples):5} {percentile(.5):10.3f} {percentile(.95):10.3f} {samples[-1]:10.3f}')
