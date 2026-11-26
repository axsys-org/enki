#!/usr/bin/env python3
"""Run CLIM PLAN tests with an isolated Reaver compiler/session snapshot."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--wisp', default=os.environ.get('WISP', str(root.parents[1] / 'build/nogfx-full/bin/wisp')))
p.add_argument('--reaver', default=os.environ.get('ENKI_REAVER_SRC_DIR', str(root.parents[2] / 'reaver-two/src')))
p.add_argument('test', nargs='?', default='medium')
a = p.parse_args()
wisp = str(Path(a.wisp).resolve())
reaver = Path(a.reaver).resolve()
work = Path(tempfile.mkdtemp(prefix='enki-clim-'))
print(f'CLIM test {a.test}; logs: {work}', flush=True)
shutil.copytree(reaver, work / 'src')
for module in (root / 'src').glob('*.rvr'):
    shutil.copy2(module, work / 'src/reaver' / module.name)
script = (root / 'tests' / (a.test + '.rvr')).read_text()
for phase, args, source in [
    ('boot', ['src/plan', 'reaver', 'main'], ''),
    ('test', ['snap', 'root', '_'], script),
]:
    with (work / (phase + '.log')).open('w') as out:
        r = subprocess.run([wisp, '--file-root', str(work / 'src'), *args],
                           cwd=work, input=source, text=True, stdout=out,
                           stderr=out, timeout=180)
    log = (work / (phase + '.log')).read_text(errors='replace')
    if r.returncode or re.search(r'\("ERROR"|wisp:', log):
        print(log[-5000:])
        raise SystemExit(f'{phase} failed ({r.returncode}); see {work}')
    if phase == 'test' and f'CLIM {a.test} passed' not in log:
        print(log[-5000:])
        raise SystemExit('missing completion marker')
print(f'CLIM {a.test} passed')
