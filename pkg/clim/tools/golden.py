"""Deterministic RGBA PNGs and bounded pixel comparison (stdlib only)."""
from pathlib import Path
import struct
import zlib


def chunk(tag, data):
    return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))


def png(width, height, pixels):
    assert len(pixels) == width * height * 4
    scan = b''.join(b'\0' + pixels[y*width*4:(y+1)*width*4] for y in range(height))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', width, height, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(scan)) + chunk(b'IEND', b''))


def compare(root, work):
    for scale in (1, 2):
        name = f'playground-{scale}'
        actual = (work / 'src' / (name + '.rgba')).read_bytes()
        reference = zlib.decompress((root / 'golden' / (name + '.rgba.zlib')).read_bytes())
        assert len(actual) == len(reference), 'golden extent mismatch'
        errors = [abs(a-b) for a, b in zip(actual, reference)]
        # Same pinned font/coverage shader. Allow <=2 UNORM steps for GPU
        # floating-point rounding, never changed geometry or missing content.
        assert max(errors, default=0) <= 2, f'{name}: maximum channel error {max(errors)} exceeds 2'
        assert sum(errors) / len(errors) <= .02, f'{name}: mean channel error exceeds .02'
        (work / (name + '.png')).write_bytes(png(384*scale, 240*scale, actual))
        print(f'{name}: golden passed; max={max(errors)}, mean={sum(errors)/len(errors):.6f}')
