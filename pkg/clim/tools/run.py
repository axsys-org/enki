#!/usr/bin/env python3
"""Run CLIM PLAN tests with an isolated Reaver compiler/session snapshot."""
import argparse
import atexit
import hashlib
import fcntl
import json
from golden import compare
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser()
p.add_argument('--wisp', default=os.environ.get('WISP', str(root.parents[1] / 'build/nogfx-full/bin/wisp')))
p.add_argument('--reaver', default=os.environ.get('ENKI_REAVER_SRC_DIR', str(root.parents[2] / 'reaver-two/src')))
p.add_argument('--font', default=os.environ.get('ENKI_TEST_FONT'))
p.add_argument('--timeout', type=int, default=180, help='per-phase timeout in seconds')
p.add_argument('--interactive', action='store_true', help='keep the native playground open')
p.add_argument('--gpu', action='store_true', help='compile the matching Metal shader before the test')
p.add_argument('--forbid-readback', action='store_true', help='fail if the test requests GPU pixels on the CPU')
p.add_argument('--profile', action='store_true', help='record workbench and renderer phase timings in profile.csv')
p.add_argument('--overlay', type=Path, help='load a saved source overlay through normal compile/preview/activate')
p.add_argument('--overlay-store', type=Path, help='copy committed overlay source exports here when the session exits')
p.add_argument('--generated-definitions', type=int, help='use a newly generated executable module in the generic workbench')
p.add_argument('--session', type=Path, help='reuse an isolated /tmp/enki-clim-* compiler snapshot')
p.add_argument('--measure-memory', action='store_true', help='sample test-process resident KiB every 250 ms')
p.add_argument('test', nargs='?', default='medium')
a = p.parse_args()
wisp = str(Path(a.wisp).resolve())
reaver = Path(a.reaver).resolve()
def check_delimiters(path):
    stack, quoted, escaped, comment = [], False, False, False
    line = 1
    for char in path.read_text():
        if char == '\n':
            line += 1
            comment = False
        if comment:
            continue
        if quoted:
            if escaped: escaped = False
            elif char == '\\': escaped = True
            elif char == '"': quoted = False
        elif char == ';': comment = True
        elif char == '"': quoted = True
        elif char in '([': stack.append((char, line))
        elif char in ')]':
            assert stack and stack[-1][0] == {')': '(', ']': '['}[char], f'{path}:{line}: mismatched delimiter'
            stack.pop()
    assert not quoted and not stack, f'{path}: unterminated syntax {stack[-1:]}'

for module in [*(root / 'src').glob('*.rvr'), *(root / 'extensions').glob('*.rvr'), root / 'tests' / (a.test + '.rvr')]:
    check_delimiters(module)
work = a.session or Path(tempfile.mkdtemp(prefix='enki-clim-', dir='/tmp'))
if a.session:
    assert work.resolve().parent == Path('/tmp').resolve() and work.name.startswith('enki-clim-'), 'only isolated CLIM sessions may be reused'
    assert (work / 'snap').is_dir()
session_lock = (work / '.runner.lock').open('w')
try:
    fcntl.flock(session_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
except BlockingIOError:
    raise SystemExit(f'CLIM session is already running: {work}')
print(f'CLIM test {a.test}; logs: {work}', flush=True)
if not a.session: shutil.copytree(reaver, work / 'src')
for directory in [work / 'src', *(d for d in (work / 'src').rglob('*') if d.is_dir())]:
    directory.chmod(0o755)
for module in (root / 'src').glob('*.rvr'):
    shutil.copy2(module, work / 'src/reaver' / module.name)
if a.profile:
    profile_module = work / 'src/reaver/clim-profile.rvr'
    profile_module.write_text(profile_module.read_text().replace('(define enabled 0)', '(define enabled 1)'))
if a.forbid_readback:
    adapter = work / 'src/reaver/clim-native.rvr'
    adapter_source = adapter.read_text()
    call_definition = '(define (call name handles data)'
    assert adapter_source.count(call_definition) == 1, 'readback guard requires the native call boundary'
    adapter.write_text(adapter_source.replace(
        call_definition, call_definition + '\n'
        '  (If (Eq name "GfxReadback") (error "unexpected-gpu-readback") 0)'))
for module in (root / 'foil').rglob('*.foil'):
    target = work / 'src/foil' / module.relative_to(root / 'foil')
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(module, target)
for source in (root / 'extensions').glob('*.rvr'):
    target = work / 'src/clim-extensions' / source.name
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)
if a.font:
    (work / 'src/font.ttf').unlink(missing_ok=True)
    (work / 'src/serif.ttf').unlink(missing_ok=True)
    shutil.copy2(a.font, work / 'src/font.ttf')
    serif = Path(a.font).with_name('DejaVuSerif.ttf')
    if serif.exists(): shutil.copy2(serif, work / 'src/serif.ttf')
if a.test == 'playground':
    manifest = json.loads((root / 'golden/manifest.json').read_text())
    for name, expected in manifest['font_sha256'].items():
        assert hashlib.sha256((work / 'src' / name).read_bytes()).hexdigest() == expected, f'goldens require pinned {name}'
(work / 'src/startup-overlay.rvr').write_bytes(a.overlay.read_bytes() if a.overlay else b'')
script = (root / 'tests' / (a.test + '.rvr')).read_text()
if a.interactive:
    if a.test not in ('demo', 'vector', 'listener-app', 'browser-app', 'inspector-app', 'manager-app', 'interop-app', 'workbench-app', 'studio-app', 'explode-app', 'time-machine-app', 'ui-app'): p.error('--interactive requires demo, vector or listener-app')
    script = script.replace('(demo:run 3)', '(demo:run 0)')
    if a.test == 'vector':
        script = '(#bind app (#module clim-vector-app))\n(app:run 0 [])\n'
    if a.test in ('listener-app', 'browser-app', 'inspector-app', 'manager-app', 'interop-app', 'workbench-app', 'studio-app', 'explode-app', 'time-machine-app', 'ui-app'):
        script = f'(#bind app (#module clim-{a.test}))\n(app:run 0 [])\n'
if a.interactive and a.test == 'workbench-app' and a.generated_definitions:
    if not 8 <= a.generated_definitions <= 32: p.error('--generated-definitions must be 8..32')
    script = ('(#bind app (#module clim-workbench-app))\n(#bind model (#module clim-definition-model))\n'
              '(#bind std (#module std))\n(#import std)\n'
              f'(app:run-with (snoc (model:generate {a.generated_definitions}) (app:services 0)) 0 [])\n')
studio = None
if a.test in ('studio-app', 'studio-gpu', 'explode-app', 'explode-gpu', 'time-machine-app', 'time-machine-gpu'):
    from studio import StudioCompiler
    studio = StudioCompiler(root, work)
    studio.prepare()
    studio.start()
    atexit.register(studio.close)
ui_compiler = None
if a.gpu:
    from ui import UiCompiler
    ui_compiler = UiCompiler(root, work)
    ui_compiler.prepare()
    ui_compiler.start()
    atexit.register(ui_compiler.close)
phases = [] if a.session else [('boot', ['src/plan', 'reaver', 'main'], '')]
if a.gpu:
    phases.append(('shaders', ['snap', 'root', '_'], (root / 'tests/shaders.rvr').read_text()))
phases.append(('test', ['snap', 'root', '_'], script))
for phase, args, source in phases:
    log_path = work / (phase + '.log')
    if log_path.exists(): log_path.rename(work / f'{phase}-{time.time_ns()}.log')
    with log_path.open('w') as out:
        command = [wisp, '--file-root', str(work / 'src'), *args]
        if a.measure_memory and phase == 'test':
            with (work / 'test-input.rvr').open('w+') as inp:
                inp.write(source)
                inp.seek(0)
                r = subprocess.Popen(command, cwd=work, stdin=inp, stdout=out, stderr=out)
                started = time.monotonic()
                with (work / 'memory.csv').open('w') as memory:
                    memory.write('elapsed_s,resident_kib\n')
                    while r.poll() is None:
                        elapsed = time.monotonic() - started
                        if not a.interactive and elapsed > a.timeout:
                            r.kill()
                            r.wait()
                            raise TimeoutError('test timeout')
                        sample = subprocess.run(['ps', '-o', 'rss=', '-p', str(r.pid)], capture_output=True, text=True)
                        if sample.stdout.strip(): memory.write(f'{elapsed:.3f},{sample.stdout.strip()}\n'); memory.flush()
                        time.sleep(.25)
        else:
            r = subprocess.run(command, cwd=work, input=source, text=True, stdout=out,
                               stderr=out, timeout=None if a.interactive else a.timeout)
    log = (work / (phase + '.log')).read_text(errors='replace')
    if a.profile and phase == 'test':
        samples = re.findall(r'CLIM_PROFILE,([^,\n]+),(\d+)', log)
        (work / 'profile.csv').write_text('phase,nanoseconds\n' + ''.join(f'{name},{ns}\n' for name, ns in samples))
        counters = re.findall(r'CLIM_COUNTER,([^,\n]+),(\d+)', log)
        (work / 'counters.csv').write_text('counter,count\n' + ''.join(f'{name},{count}\n' for name, count in counters))
    if r.returncode or re.search(r'\("ERROR"|wisp:|Read error:|ScannerError', log):
        print(log[-5000:])
        raise SystemExit(f'{phase} failed ({r.returncode}); see {work}')
    if phase == 'shaders':
        metal_env = os.environ.copy()
        for key in ('DEVELOPER_DIR', 'SDKROOT', 'TOOLCHAINS'): metal_env.pop(key, None)
        subprocess.run(['/usr/bin/xcrun', 'metal', '-std=metal3.1', '-I', str(work / 'src'),
                        '-c', str(root / 'shaders/medium.metal'), '-o', str(work / 'medium.air')], check=True, env=metal_env)
        subprocess.run(['/usr/bin/xcrun', 'metallib', str(work / 'medium.air'),
                        '-o', str(work / 'src/medium.metallib')], check=True, env=metal_env)
    if phase == 'test' and not a.interactive and f'CLIM {a.test} passed' not in log:
        print(log[-5000:])
        raise SystemExit('missing completion marker')
if a.test == 'playground': compare(root, work)
if a.overlay_store:
    a.overlay_store.mkdir(parents=True, exist_ok=True)
    for artifact in (work / 'src/overlays').glob('*.rvr'):
        target = a.overlay_store / artifact.name
        shutil.copy2(artifact, target)
        print(f'Saved overlay: {target.resolve()}')
if studio: studio.close()
print(f'CLIM {a.test} passed')
