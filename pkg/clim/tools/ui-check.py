#!/usr/bin/env python3
"""Run M10 acceptance serially in one isolated compiler session."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--wisp', default='build/nogfx-release-sljit/bin/wisp')
p.add_argument('--reaver', default='../reaver-two/src')
p.add_argument('--session', type=Path)
p.add_argument('--timeout', type=int, default=600)
p.add_argument('--tests', nargs='+', default=['paragraph', 'ui-contracts', 'ui-gestures', 'ui-integration', 'ui-surface',
    'ui-app', 'ui-workbench', 'window-focus', 'workbench-pointer-boundary', 'ui-gpu', 'ui-authoring', 'ui-performance'])
a = p.parse_args()
root = Path(__file__).resolve().parents[3]
output = Path(tempfile.mkdtemp(prefix='enki-m10-check-', dir='/tmp'))
results = []
session = a.session
for name in a.tests:
    command = ['python3', 'pkg/clim/tools/run.py', '--wisp', a.wisp,
               '--reaver', a.reaver, '--timeout', str(a.timeout), '--gpu']
    if session:
        command += ['--session', str(session)]
    if name in ('ui-app', 'ui-workbench', 'window-focus', 'workbench-pointer-boundary', 'ui-performance'):
        command += ['--forbid-readback']
    if name == 'ui-performance':
        command += ['--profile', '--measure-memory']
    command += [name]
    log = output / (name + '.log')
    start = time.monotonic()
    with log.open('w') as stream:
        result = subprocess.run(command, cwd=root, stdout=stream, stderr=stream)
    if session is None:
        match = re.search(r'logs: (/tmp/enki-clim-\S+)', log.read_text())
        if match:
            session = Path(match[1])
    results.append({'test': name, 'exit_code': result.returncode,
                    'seconds': round(time.monotonic() - start, 3)})
    (output / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(name, 'PASS' if result.returncode == 0 else 'FAIL', log, flush=True)
    if result.returncode:
        raise SystemExit(result.returncode)
print('Session:', session, '\nResults:', output, flush=True)
