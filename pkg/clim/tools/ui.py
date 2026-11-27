"""Trusted-local UI material authoring through a bounded asynchronous mailbox.

ABI v1 intentionally accepts one resource-free fragment material function.
No claim is made that an arbitrary GPU program can be cancelled safely.
"""
from pathlib import Path
import hashlib
import json
import re
import struct
import threading
from studio import atomic_write, compile_shader


def validate(source):
    if len(source) > 32768:
        return 'material.metal: source exceeds 32 KiB'
    try:
        text = source.decode('utf-8')
    except UnicodeDecodeError:
        return 'material.metal: expected UTF-8'
    if not re.search(r'float3\s+ui_material\s*\(\s*UiMaterial\s+\w+\s*\)', text):
        return 'material.metal: ABI v1 requires float3 ui_material(UiMaterial p)'
    if re.search(r'#|\b(device|constant|threadgroup|texture\w*|sampler|kernel|vertex|fragment|reinterpret_cast|while|for|do)\b', text):
        return 'material.metal: ABI v1 forbids resource declarations, preprocessing and loops'
    return None


class UiCompiler:
    def __init__(self, root, work):
        self.root, self.directory = root, work / 'src'
        self.stop = threading.Event()
        self.thread = None
        self.builds = 0
        self.cache_hits = 0

    def prepare(self):
        template = (self.root / 'shaders/medium.metal').read_text()
        begin, tail = template.split('// __MATERIAL_BEGIN__', 1)
        default, end = tail.split('// __MATERIAL_END__', 1)
        atomic_write(self.directory / 'ui-default.metal', default.encode())
        # compile_shader's include path is the output directory.
        self.template = self.directory / 'ui-template.metal'
        self.template.write_text(begin + default.replace('ui_material(', 'ui_builtin(') + '\n// __NOTEBOOK__\nfloat3 ui_material(UiMaterial p) { return p.custom > .5f ? ui_custom(p) : ui_builtin(p); }\n' + end)
        atomic_write(self.directory / 'ui.reply', bytes(9))
        atomic_write(self.directory / 'ui.request', b'0')
        self.cache = {}

    def compile(self, source, revision):
        error = validate(source)
        if error:
            return False, error
        digest = hashlib.sha256(self.template.read_bytes() + source).hexdigest()
        output = self.directory / f'ui-{revision}.metallib'
        if digest in self.cache:
            atomic_write(output, self.cache[digest])
            self.cache_hits += 1
            return True, 'Material cache hit: ' + digest[:16]
        compiled_source = re.sub(rb'\bui_material\b', b'ui_custom', source)
        ok, diagnostic = compile_shader(self.template, compiled_source, output, self.stop)
        self.builds += 1
        if ok:
            self.cache[digest] = output.read_bytes()
            if len(self.cache) > 8:
                del self.cache[next(iter(self.cache))]
        return ok, diagnostic

    def run(self):
        seen = 0
        while not self.stop.wait(.05):
            try:
                revision = int((self.directory / 'ui.request').read_text())
                if not seen < revision < 2**63:
                    continue
                source = (self.directory / f'ui-request-{revision}.metal').read_bytes()
                seen = revision
                ok, diagnostic = self.compile(source, revision)
                atomic_write(self.directory / 'ui.diagnostics.txt', diagnostic.encode())
                lines = diagnostic.splitlines()
                message = next((s for s in lines if 'error:' in s), lines[0] if lines else 'Compilation failed')
                atomic_write(self.directory / 'ui-compiler-stats.json', json.dumps({'builds': self.builds, 'cache_hits': self.cache_hits, 'cache_entries': len(self.cache)}).encode())
                atomic_write(self.directory / 'ui.reply', struct.pack('<QB', revision, ok) + message.encode()[:240])
                # Keep current, rollback and candidate revisions explicitly owned
                # by the UI. Requests contain immutable source; all older files
                # can be removed after their compile has completed.
                keep = {revision}
                try:
                    keep.update(map(int, (self.directory / 'ui.keep').read_text().split()))
                except (OSError, ValueError):
                    pass
                for artifact in self.directory.glob('ui-*'):
                    match = re.fullmatch(r'ui-(?:request-)?(\d+)\.(?:metal|metallib|air)', artifact.name)
                    if match and int(match[1]) not in keep:
                        artifact.unlink(missing_ok=True)
            except (OSError, ValueError):
                continue

    def start(self):
        self.thread = threading.Thread(target=self.run, daemon=True, name='ui-material-compiler')
        self.thread.start()

    def close(self):
        self.stop.set()
        if self.thread:
            self.thread.join(timeout=5)
