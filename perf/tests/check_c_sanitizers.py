#!/usr/bin/env python3
"""Explicit diagnostic: exercise emitted C ownership with ASan/UBSan, not timings."""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from adapters.drivers import driver
from fixtures.reference import ensure_fixture
from run import MANIFEST, validate


def main():
    base=ROOT/'.build'/'sanitizers';base.mkdir(parents=True,exist_ok=True)
    for bench,spec in MANIFEST['workloads'].items():
        directory=base/bench;directory.mkdir(exist_ok=True)
        source=directory/'main.c';exe=directory/'bench'
        source.write_text((ROOT/'workloads'/bench/'c/kernel.c').read_text()+driver(bench,'c'))
        command=['clang','-std=c11','-O1','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer',str(source),'-o',str(exe)]
        subprocess.run(command,check=True)
        params=spec['sizes']['small']
        fixture,_=ensure_fixture(base/'fixtures',bench,params['argument'])
        env=dict(os.environ,UBSAN_OPTIONS='halt_on_error=1',ASAN_OPTIONS='abort_on_error=1')
        result=subprocess.run([str(exe),str(params['argument']),'2','1',str(fixture),'small'],capture_output=True,text=True,env=env,timeout=120)
        if result.returncode:raise RuntimeError(f'{bench}: {result.stderr}')
        validate(json.loads(result.stdout),bench,'small',2,1,params['expected'])
        print(bench+': ASan/UBSan and zero-live-node check passed',flush=True)

if __name__=='__main__':main()
