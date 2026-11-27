#!/usr/bin/env python3
"""Start/resume a persistent Eden world with MCP and the native workbench foot."""
import argparse
import contextlib
import fcntl
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import signal
signal.signal(signal.SIGTERM, lambda *unused: sys.exit(143))

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--world', type=Path, default=ROOT.parents[1] / '.worlds/workbench')
p.add_argument('--reaver', type=Path, default=ROOT.parents[2] / 'reaver-two')
p.add_argument('--wisp', type=Path, default=ROOT.parents[1] / 'build/nogfx-release-sljit/bin/wisp')
p.add_argument('--port', type=int, default=8130)
p.add_argument('--font', type=Path, default=os.environ.get('ENKI_TEST_FONT'))
p.add_argument('--check', action='store_true')
p.add_argument('--timeout', type=int, default=2400)
a = p.parse_args()
a.world, a.reaver, a.wisp = a.world.resolve(), a.reaver.resolve(), a.wisp.resolve()
if not 1 <= a.port <= 65535:
    p.error('--port must be 1..65535')
if not a.font or not a.font.is_file():
    p.error('Pass --font or run in nix develop (ENKI_TEST_FONT)')
sys.path.insert(0, str(a.reaver / 'x'))
from test_runner import stage, stage_modules, stage_library
from eden_mounts import select, prepare, runtime_specs, ScanBridge, runtime_literal

a.world.mkdir(parents=True, exist_ok=True)
lock = (a.world / '.workbench.lock').open('w')
fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
descriptor = a.world / 'workbench.json'
resuming = descriptor.exists()
if resuming:
    saved = json.loads(descriptor.read_text())
    if saved['port'] != a.port:
        p.error(f'This world uses --port {saved["port"]}')
    if saved['check'] != a.check:
        p.error('Use a separate world directory for acceptance tests')
selected = select(a.reaver / 'extras', ['mcp'])
if not resuming:
    template = stage_modules(str(a.wisp), stage(str(a.wisp), False, a.timeout),
                             ['std', 'plangrm', 'eden', 'foil-bootstrap'], a.timeout)
    template = stage_library(str(a.wisp), template,
        [(m.name, {name: m.root / leaf for name, leaf in m.manifest['modules'].items()}) for m in selected], a.timeout)
    (a.world / 'snap').mkdir(exist_ok=True)
    for name in ['arena.dat', 'pins.pack', 'data.mdb']:
        if (template / name).exists():
            shutil.copyfile(template / name, a.world / 'snap' / name)
# Source is host input; the persisted namespace and its program root are untouched.
shutil.copytree(a.reaver / 'src', a.world / 'src', dirs_exist_ok=True)
for source in (ROOT / 'src').glob('*.rvr'):
    shutil.copy2(source, a.world / 'src/reaver' / source.name)
shutil.copytree(ROOT / 'extensions', a.world / 'src/clim-extensions', dirs_exist_ok=True)
font_target = a.world / 'src/font.ttf'
if font_target.exists():
    font_target.chmod(0o644)
shutil.copyfile(a.font, font_target)
(a.world / 'src/startup-overlay.rvr').write_bytes(b'')
logpath = a.world / 'world.log'
for marker in ['world-check.done', 'world-await-mcp', 'world-await-unsubscribed', 'world-unsubscribed-written', 'world-subscription-written']:
    (a.world / 'src' / marker).unlink(missing_ok=True)
def mcp(name, arguments):
    import urllib.request
    body = json.dumps({'jsonrpc': '2.0', 'id': 1, 'method': 'tools/call',
                       'params': {'name': 'mcp/' + name, 'arguments': arguments}}).encode()
    request = urllib.request.Request(f'http://127.0.0.1:{a.port}/mcp', body,
                                     {'Content-Type': 'application/json'})
    with urllib.request.urlopen(request, timeout=60) as response:
        answer = json.load(response)
    assert 'error' not in answer, answer
    result = answer['result']
    assert not result.get('isError'), result
    return result['structuredContent']

with contextlib.ExitStack() as cleanup:
    prepared = prepare(selected, a.world, False, cleanup, {'node': '("x" 17)', 'timeout': a.timeout}, require_sources=not resuming)
    specs = [] if resuming else runtime_specs(prepared, a.world / 'src')
    scanner = cleanup.enter_context(ScanBridge(prepared, a.world / 'src'))
    env = dict(os.environ, PL_CODE_WARMUP=os.environ.get('PL_CODE_WARMUP', '1000'))
    # Compile the matching shader with the same no-gfx binary before booting actors.
    if not (a.world / 'src/medium.metallib').exists():
        with (a.world / 'shaders.log').open('w') as log:
            subprocess.run([str(a.wisp), '--file-root', str(a.world / 'src'), 'snap', 'root', '_'],
                cwd=a.world, input=(ROOT / 'tests/shaders.rvr').read_text(), text=True,
                stdout=log, stderr=log, check=True, timeout=a.timeout, env=env)
        metal_env = {k: v for k, v in os.environ.items() if k not in ('DEVELOPER_DIR', 'SDKROOT', 'TOOLCHAINS')}
        subprocess.run(['/usr/bin/xcrun', 'metal', '-std=metal3.1', '-I', str(a.world / 'src'), '-c',
            str(ROOT / 'shaders/medium.metal'), '-o', str(a.world / 'medium.air')], check=True, env=metal_env)
        subprocess.run(['/usr/bin/xcrun', 'metallib', str(a.world / 'medium.air'), '-o',
            str(a.world / 'src/medium.metallib')], check=True, env=metal_env)
    from ui import UiCompiler
    ui_compiler = UiCompiler(ROOT, a.world)
    ui_compiler.prepare()
    ui_compiler.start()
    cleanup.callback(ui_compiler.close)
    command = [str(a.wisp), '--file-root', str(a.world / 'src'), 'snap', 'root', '_']
    mode = 'check' if a.check else 'interactive'
    if resuming:
        hosts = [[m.name, args] for m, _, args, _ in prepared] + [['clim', [mode]]]
        command += [str(scanner.port), scanner.token, json.dumps(hosts)]
        script = None
    else:
        script = ('(#bind world (#module clim-world-boot))\n'
                  f'(#run (world:boot staged_library {runtime_literal(specs)} {a.port} '
                  f'{scanner.port} {runtime_literal(scanner.token)} {runtime_literal(mode)}))\n')
    print(f'Shrine world: {a.world}\nMCP: http://127.0.0.1:{a.port}/mcp\nLog: {logpath}', flush=True)
    with logpath.open('w') as log:
        process = subprocess.Popen(command, cwd=a.world, stdin=subprocess.PIPE, stdout=log,
                                   stderr=log, text=True, env=env)
        try:
            if script:
                process.stdin.write(script)
                process.stdin.flush()
            # Eden writes a durable root before registering the UI foot. Promote
            # the descriptor only once the live actor reports startup readiness.
            import time
            deadline = time.monotonic() + a.timeout
            checked_commit = checked_unsubscribe = launch_ready = False
            while process.poll() is None:
                if a.check and not checked_commit and (a.world / 'src/world-await-mcp').exists():
                    doc = mcp('read', {'path': '/0x11/app/workbench/document'})
                    assert doc['exists'] and doc['properties']['/text'] == 'Native workbench commit', doc
                    mcp('write', {'records': [{'path': '/0x11/app/workbench/document',
                        'slots': {'text': 'MCP subscription change'}}]})
                    for index in range(2):
                        mcp('write', {'records': [{'path': f'/0x11/user/coalesced/{index}',
                            'slots': {'value': index}}]})
                    (a.world / 'src/world-subscription-written').write_text('done')
                    history = mcp('history', {'path': '/0x11/app/workbench/document'})
                    (a.world / 'mcp-history.json').write_text(json.dumps(history, indent=2))
                    checked_commit = True
                if a.check and not checked_unsubscribe and (a.world / 'src/world-await-unsubscribed').exists():
                    mcp('write', {'records': [{'path': '/0x11/user/external', 'slots': {'value': 42}}]})
                    (a.world / 'src/world-unsubscribed-written').write_text('done')
                    checked_unsubscribe = True
                output = logpath.read_text(errors='replace')
                if 'SHRINE-WORKBENCH-READY' in output:
                    descriptor.write_text(json.dumps({'port': a.port, 'check': a.check}) + '\n')
                launch_ready = 'SHRINE-WORKBENCH-UI-READY' in output
                if a.check and ('("error"' in output or 'wisp: runtime error:' in output):
                    raise RuntimeError(f'World check failed: {output[-4000:]}')
                if a.check and (a.world / 'src/world-check.done').exists():
                    print((a.world / 'src/world-check.done').read_text(), flush=True)
                    break
                if (not launch_ready or a.check) and time.monotonic() > deadline:
                    raise TimeoutError(f'World startup timed out; inspect {logpath}')
                time.sleep(.25)
            if a.check and not (a.world / 'src/world-check.done').exists():
                raise RuntimeError(f'World exited without completing acceptance checks; inspect {logpath}')
            if process.poll() not in (None, 0):
                raise RuntimeError(f'World failed ({process.returncode}): {logpath.read_text(errors="replace")[-4000:]}')
        finally:
            if process.poll() is None:
                process.stdin.close()
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
