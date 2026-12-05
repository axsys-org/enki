"""Bounded background Metal compiler for the PLAN shader notebook.

Only source/diagnostics/binaries cross this local file mailbox. Rendering, input,
and pipeline ownership remain in PLAN through the no-gfx primops.
"""
from pathlib import Path
import os
import shutil
import struct
import subprocess
import threading
import time


def atomic_write(path: Path, data: bytes):
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_bytes(data)
    temporary.replace(path)


def compile_shader(template: Path, source: bytes, output: Path, cancel=None):
    if len(source) > 32 * 1024:
        return False, 'notebook.metal: source exceeds 32 KiB'
    try:
        text = source.decode('utf-8')
    except UnicodeDecodeError:
        return False, 'notebook.metal: source must be UTF-8'
    combined = template.read_text().replace('// __NOTEBOOK__',
        '#line 1 "notebook.metal"\n' + text + '\n#line 70 "studio.metal"')
    metal = output.with_suffix('.metal')
    air = output.with_suffix('.air')
    metal.write_text(combined)
    env = os.environ.copy()
    for key in ('DEVELOPER_DIR', 'SDKROOT', 'TOOLCHAINS'):
        env.pop(key, None)
    try:
        for command in [
            ['/usr/bin/xcrun', 'metal', '-std=metal3.1', '-I', str(output.parent), '-c', str(metal), '-o', str(air)],
            ['/usr/bin/xcrun', 'metallib', str(air), '-o', str(output.with_suffix('.pending'))],
        ]:
            process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                       text=True, env=env)
            deadline = time.monotonic() + 30
            while True:
                try:
                    stdout, stderr = process.communicate(timeout=.1)
                    break
                except subprocess.TimeoutExpired:
                    if (cancel and cancel.is_set()) or time.monotonic() >= deadline:
                        process.kill()
                        process.communicate()
                        return False, 'Shader compilation cancelled or timed out; last good shader kept'
            if process.returncode:
                return False, stderr or stdout or 'Shader compilation failed'
        output.with_suffix('.pending').replace(output)
        return True, 'Compiled successfully'
    except subprocess.TimeoutExpired:
        return False, 'Shader compilation exceeded 30 seconds; last good shader kept'
    except OSError as error:
        return False, str(error)
    finally:
        air.unlink(missing_ok=True)
        output.with_suffix('.pending').unlink(missing_ok=True)


class StudioCompiler:
    def __init__(self, root: Path, work: Path):
        self.template = root / 'shaders/studio.metal'
        self.directory = work / 'src'
        self.stop = threading.Event()
        self.thread = None

    def prepare(self):
        for source in self.template.parent.joinpath('notebook').glob('*.metal'):
            shutil.copy2(source, self.directory / source.name)
        notebook = self.directory / 'notebook.metal'
        if not notebook.exists():
            shutil.copy2(self.directory / 'copper.metal', notebook)
        ok, diagnostic = compile_shader(self.template, notebook.read_bytes(),
                                        self.directory / 'studio.metallib')
        if not ok:
            raise RuntimeError(diagnostic)
        atomic_write(self.directory / 'studio.reply', b'\0' * 9)
        atomic_write(self.directory / 'studio.request', b'0')
        mono = self.directory / 'mono.ttf'
        if not mono.exists():
            candidates = [Path(os.environ.get('ENKI_TEST_FONT', '/nonexistent')).with_name('DejaVuSansMono.ttf')]
            candidates += list(Path('/nix/store').glob('*dejavu-fonts*/share/fonts/truetype/DejaVuSansMono.ttf'))
            shutil.copy2(next((p for p in candidates if p.is_file()), self.directory / 'font.ttf'), mono)

    def start(self):
        self.thread = threading.Thread(target=self.run, name='studio-metal-compiler', daemon=True)
        self.thread.start()

    def run(self):
        seen = 0
        while not self.stop.wait(.05):
            try:
                revision = int((self.directory / 'studio.request').read_text())
                if revision <= seen or revision >= 2**63:
                    continue
                source = (self.directory / f'studio-request-{revision}.metal').read_bytes()
                # Each source revision is immutable and published before its marker.
                # Skip stale work when a newer revision is already available.
                if int((self.directory / 'studio.request').read_text()) != revision:
                    continue
                seen = revision
                ok, diagnostic = compile_shader(self.template, source,
                    self.directory / f'studio-{revision}.metallib', self.stop)
                atomic_write(self.directory / 'studio.diagnostics.txt', diagnostic.encode())
                lines = diagnostic.splitlines()
                message = next((s for s in lines if 'error:' in s), lines[0] if lines else 'Compilation failed')
                message = message.encode('ascii', errors='replace')[:90]
                atomic_write(self.directory / 'studio.reply', struct.pack('<QB', revision, ok) + message)
            except (OSError, ValueError):
                continue

    def close(self):
        self.stop.set()
        if self.thread:
            self.thread.join(timeout=5)
