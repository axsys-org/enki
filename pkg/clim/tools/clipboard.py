#!/usr/bin/env python3
"""Run the native clipboard acceptance while preserving all pasteboard formats."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parent
with tempfile.TemporaryDirectory(prefix='enki-clipboard-') as scratch:
    helper = Path(scratch) / 'pasteboard'
    snapshot = Path(scratch) / 'contents.plist'
    environment = os.environ.copy()
    for key in ('DEVELOPER_DIR', 'SDKROOT', 'TOOLCHAINS'):
        environment.pop(key, None)
    subprocess.run(['/usr/bin/xcrun', 'swiftc', str(root / 'clipboard.swift'),
                    '-o', str(helper)], check=True, env=environment)
    subprocess.run([str(helper), 'save', str(snapshot)], check=True)
    try:
        result = subprocess.run([sys.executable, str(root / 'run.py'),
                                 *sys.argv[1:], '--gpu', 'clipboard'])
    finally:
        subprocess.run([str(helper), 'restore', str(snapshot)], check=True)
    raise SystemExit(result.returncode)
