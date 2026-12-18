#!/usr/bin/env python3
"""Check the append-only catalog against installed pinned public headers and dispatch."""
from pathlib import Path
import re, sys
root=Path(__file__).resolve().parents[1]
inc=Path(sys.argv[1])
ops=re.findall(r'NG_OP\("(\w+)"', (root/'include/ops.def').read_text() + (root/'include/buffer_ops.def').read_text())
assert len(ops)==len(set(ops))
assert ops==re.findall(r'^\| `(\w+)` \|',(root/'TARGET_SPEC.md').read_text(),re.M)
impl=(root/'src/bridge.cpp').read_text()+(root/'src/dispatch.inc').read_text()
assert all('"'+op+'"' in impl for op in ops)
covered=set()
for path,prefix,target in [('nogfx/nogfx.h','nogfx_','Gfx'),('shrine/input.h','si_','Input'),('shrine/input_sdl.h','si_','Input'),('shrine/font.h','sf_','Font')]:
    text=re.sub(r'/\*.*?\*/','',(inc/path).read_text(),flags=re.S)
    names=set(re.findall(r'^\s*(?:NOGFX_API\s+|static\s+inline\s+)?(?:const\s+)?\w+[\s*]+('+prefix+r'\w+)\s*\(',text,re.M))
    for name in names:
        op=target+''.join(part.title() for part in name[len(prefix):].split('_'))
        assert op in ops,(path,name)
        covered.add(op)
print(f'{len(covered)} native functions/helpers, {len(ops)-len(covered)} bridge operations: covered')
