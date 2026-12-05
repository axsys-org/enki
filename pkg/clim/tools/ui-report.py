#!/usr/bin/env python3
"""Archive M10 counters and host timings without claiming GPU timestamp data."""
import argparse
import collections
import csv
import json
from pathlib import Path
import shutil
import statistics

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('session', type=Path)
p.add_argument('--output', type=Path, default=Path('pkg/clim/perf/m10'))
p.add_argument('--machine', required=True)
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)
phases = collections.defaultdict(list)
for row in csv.DictReader((a.session / 'profile.csv').open()):
    phases[row['phase']].append(int(row['nanoseconds']) / 1_000_000)
counters = collections.defaultdict(list)
for row in csv.DictReader((a.session / 'counters.csv').open()):
    counters[row['counter']].append(int(row['count']))
def summarize(values):
    return {'samples': len(values), 'median_ms': round(statistics.median(values), 3),
            'p95_ms': round(sorted(values)[int(.95 * (len(values) - 1))], 3)}
report = {'machine': a.machine, 'gpu_timestamps': 'not exposed by no-gfx',
          'input_to_display': 'not measured',
          'host_phases': {k: summarize(v) for k, v in phases.items()},
          'counters': {k: {'sum': sum(v), 'maximum': max(v),
                          'after_first_values': sorted(set(v[1:]))}
                       for k, v in counters.items()}}
memory = a.session / 'memory.csv'
if memory.exists():
    values = [int(row['resident_kib']) for row in csv.DictReader(memory.open())]
    report['peak_process_mib'] = round(max(values) / 1024, 2)
for name in ('profile.csv', 'counters.csv', 'memory.csv'):
    if (a.session / name).exists():
        shutil.copyfile(a.session / name, a.output / name)
(a.output / 'summary.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report, indent=2))
