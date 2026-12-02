#!/usr/bin/env python3
"""Isolated, standard-library-only correctness and performance runner."""
import argparse
import datetime
import hashlib
import itertools
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

from adapters.codegen.generate import EXT
from adapters.drivers import driver
from fixtures.reference import ensure_fixture

ROOT=Path(__file__).resolve().parent
REPO=ROOT.parent
MANIFEST=json.loads((ROOT/'manifest.json').read_text())
BUILD=ROOT/'.build'
COUNTERS=['jit_compiled','jit_failed','jit_entries','jit_compile_ns','jit_code_bytes','cycles','instructions','branches','branch_misses','cache_misses','allocated_bytes','gc1','gc2','gc3','thunks_created','thunks_forced','interpreter_exits','bytes_persisted']


def sha(path):return hashlib.sha256(Path(path).read_bytes()).hexdigest()
def command_text(argv,cwd=REPO):
    try:
        p=subprocess.run(argv,cwd=cwd,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=15)
        return p.stdout.strip() if p.returncode==0 else None
    except (OSError,subprocess.TimeoutExpired):return None


def sources_hash(paths):
    digest=hashlib.sha256()
    for path in sorted(paths):
        digest.update(str(path.relative_to(REPO)).encode());digest.update(path.read_bytes())
    return digest.hexdigest()


def metadata(args):
    git=command_text(['git','rev-parse','HEAD'])
    status=command_text(['git','status','--porcelain'])
    cpu=command_text(['sysctl','-n','machdep.cpu.brand_string']) if sys.platform=='darwin' else None
    memory=command_text(['sysctl','-n','hw.memsize']) if sys.platform=='darwin' else None
    if sys.platform.startswith('linux'):
        cpuinfo=Path('/proc/cpuinfo').read_text()
        match=re.search(r'^(?:model name|Hardware)\s*:\s*(.+)$',cpuinfo,re.M)
        cpu=match.group(1) if match else platform.processor()
        m=re.search(r'MemTotal:\s*(\d+)',Path('/proc/meminfo').read_text());memory=int(m.group(1))*1024 if m else None
    tools={}
    for lang in args.languages:
        spec=MANIFEST['languages'][lang]
        tools[lang]={'version':command_text(spec['version']) if spec['version'] else None,
                     'path':shutil.which(spec['version'][0]) if spec['version'] else None,
                     'build_flags':spec['build'],'launch':spec['launch'],
                     'kernel_threads':1,'runtime_helper_threads':'not instrumented; toolchain/runtime defaults'}
    return dict(timestamp=datetime.datetime.now(datetime.timezone.utc).isoformat(),git_revision=git,
        git_dirty=bool(status) if status is not None else None,git_status=status,
        reaver_revision=command_text(['git','-C','reaver','rev-parse','HEAD']),
        os=platform.platform(),kernel=platform.release(),architecture=platform.machine(),cpu=cpu,
        core_count=os.cpu_count(),memory_bytes=int(memory) if memory else None,
        affinity=sorted(os.sched_getaffinity(0)) if hasattr(os,'sched_getaffinity') else None,
        governor=read_optional('/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor'),
        nix_lock_sha256=sha(ROOT/'flake.lock'),manifest_sha256=sha(ROOT/'manifest.json'),
        suite_source_sha256=sources_hash([p for p in ROOT.rglob('*') if p.is_file() and not any(part in ('.build','results','__pycache__') for part in p.relative_to(ROOT).parts)]),
        toolchains=tools,ordering_seed=args.seed,parallel=False,
        runtime_environment={k:v for k,v in os.environ.items() if k.startswith(('PL_','GHCRTS','OCAMLRUNPARAM','NODE_OPTIONS','PYTHON'))},
        counter_definitions={**{k:'Unavailable; no portable existing adapter' for k in COUNTERS},**MANIFEST['plan']['counters'],**{k:'Linux perf stat hardware event, separate whole-process scope' for k in ['cycles','instructions','branches','branch_misses','cache_misses']}},
        protocol='fresh child per trial; same-process fixed-count warmups; OS caches uncontrolled')


def read_optional(path):
    try:return Path(path).read_text().strip()
    except OSError:return None


class AdapterError(Exception):
    def __init__(self,status,message):super().__init__(message);self.status=status


def inspect_plan(args):
    if not args.plan_bin:raise AdapterError('missing_tool','Set PLAN_BIN or --plan-bin to a freshly built wisp; no implicit binary is selected.')
    path=Path(args.plan_bin).expanduser().resolve()
    if not path.is_file() or not os.access(path,os.X_OK):raise AdapterError('missing_tool',f'PLAN executable unavailable: {path}')
    sources=[p for p in (REPO/'pkg').rglob('*') if p.is_file() and p.suffix in ('.c','.h','.rs') and 'target' not in p.parts]+[REPO/'Makefile']
    sources += [REPO/'tools/plangrm'/name for name in
                ('generate.py','version.py','bst.rvr','plangrm.rvr')]
    latest=max(p.stat().st_mtime_ns for p in sources)
    if path.stat().st_mtime_ns<latest:
        raise AdapterError('stale_binary',f'{path} predates runtime source. Rebuild it; stale binaries are not benchmarked.')
    if 'jit' in args.variants and b'PL_JIT_THRESHOLD' not in path.read_bytes():
        raise AdapterError('unsupported','Requested JIT but executable has no SLJIT configuration strings; build with SLJIT_DIR.')
    info=dict(path=str(path),sha256=sha(path),build_mode=args.plan_build_mode,
              source_sha256=sources_hash(sources),freshness='mtime checked against runtime sources and Makefile',
              compiler='compileP6',frozen_functions=True)
    print(f"PLAN: {path}\n  sha256={info['sha256']} mode={args.plan_build_mode}; all functions saved before timing",file=sys.stderr)
    return info


def validate_plan_freeze(source):
    """Refuse to time an emitted function omitted from the explicit Save root."""
    names=set(re.findall(r'^\(define \(([^\s()]+)',source,re.M))-{'bench-main'}
    match=re.search(r'\(define frozen \(Seq installed \(Save \(Pin \[([^]]+)\]',source)
    if match is None or names!=set(match.group(1).split()):
        raise AdapterError('invalid_adapter','PLAN function definitions do not match the frozen Save root')
    if '(lambda' in source or '(lambdarec' in source:
        raise AdapterError('invalid_adapter','Unpinned local PLAN functions are forbidden in this benchmark adapter')
    return len(names)


def prepare(bench,lang,env,plan_info):
    spec=MANIFEST['languages'][lang]
    if lang!='plan' and env['toolchains'][lang]['version'] is None:raise AdapterError('missing_tool',f'Missing {spec["version"][0]}')
    source=(ROOT/'workloads'/bench/lang/('kernel.'+EXT[lang])).read_text()+driver(bench,lang)
    frozen_count=validate_plan_freeze(source) if lang=='plan' else None
    fingerprint=hashlib.sha256((source+json.dumps(env['toolchains'][lang],sort_keys=True)+(ROOT/'adapters/clock.c').read_text()).encode())
    if lang=='plan':
        if not plan_info:raise AdapterError('missing_tool','PLAN executable unavailable')
        paths=[p for p in (REPO/'reaver/src').rglob('*') if p.is_file()]
        fingerprint.update(sources_hash(paths).encode());fingerprint.update(plan_info['sha256'].encode())
    directory=BUILD/lang/bench/fingerprint.hexdigest()[:20]
    directory.mkdir(parents=True,exist_ok=True)
    path=directory/('main.'+EXT[lang]);exe=directory/'bench'
    substitutions=dict(source=str(path),exe=str(exe),build=str(directory),clock=str(directory/'clock.c'),compile_scheme=str(ROOT/'adapters/compile.ss'),plan_bin=plan_info['path'] if plan_info else '',plan_source=str(directory/'src'))
    path.write_text(source)
    if lang=='plan':
        src=directory/'src'
        if not src.exists():shutil.copytree(REPO/'reaver/src',src)
        (src/'reaver/perf-bench.rvr').write_text(source)
        bridge=(REPO/'reaver/src/plan/plangrm-bench.plan').read_text().replace('plangrm-bench','perf-bench')
        (src/'plan/perf-bench.plan').write_text(bridge)
    (directory/'clock.c').write_text((ROOT/'adapters/clock.c').read_text())
    command=[x.format(**substitutions) for x in spec['build']]
    build_ns=0;reused=(directory/'built.json').exists()
    if command and (not reused or not exe.exists()):
        start=time.monotonic_ns()
        try:p=subprocess.run(command,cwd=directory,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=300)
        except subprocess.TimeoutExpired as exc:raise AdapterError('build_timeout',str(exc))
        build_ns=time.monotonic_ns()-start
        (directory/'build.log').write_text(p.stdout)
        if p.returncode:raise AdapterError('build_error',p.stdout[-12000:])
        (directory/'built.json').write_text(json.dumps(dict(command=command,duration_ns=build_ns)))
    elif not command:(directory/'built.json').write_text('{}')
    launch=[x.format(**substitutions) for x in spec['launch']]
    return dict(command=launch,build_command=command,build_ns=build_ns,build_reused=reused,
                source_sha256=hashlib.sha256(source.encode()).hexdigest(),frozen_function_count=frozen_count,directory=str(directory))


def child(argv,cwd,env,timeout):
    """wait4 gives this child's RSS, not the cumulative RUSAGE_CHILDREN maximum.

    Regular files avoid pipe deadlocks on verbose compilers/runtime failures.
    Polling does not consume the child's wait status before wait4 collects it.
    """
    with tempfile.TemporaryFile() as out,tempfile.TemporaryFile() as err:
        start=time.monotonic_ns()
        proc=subprocess.Popen(argv,cwd=cwd,env=env,stdout=out,stderr=err,start_new_session=True)
        timed_out=False;usage=None
        if hasattr(os,'wait4'):
            while True:
                pid,status,usage=os.wait4(proc.pid,os.WNOHANG)
                if pid:break
                if time.monotonic_ns()-start>timeout*1e9:
                    timed_out=True
                    try:os.killpg(proc.pid,signal.SIGKILL)
                    except ProcessLookupError:pass
                    _,status,usage=os.wait4(proc.pid,0);break
                time.sleep(0.005)
            proc.returncode=os.waitstatus_to_exitcode(status)
        else:
            try:proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                timed_out=True;proc.kill();proc.wait()
        wall=time.monotonic_ns()-start
        out.seek(0);err.seek(0)
        rss=usage.ru_maxrss*(1 if sys.platform=='darwin' else 1024) if usage else None
        return dict(returncode=proc.returncode,process_wall_ns=wall,peak_rss_bytes=rss,
                    timed_out=timed_out,stdout=out.read().decode(errors='replace'),stderr=err.read().decode(errors='replace'))


def classify(result):
    if result['timed_out']:return 'timeout'
    if result['returncode']==0:return 'ok'
    text=result['stderr'].lower()
    if 'kernel-clock-regressed' in text:return 'clock_error'
    if any(s in text for s in ['recursionerror','stack overflow','maximum call stack','stack_overflow','control stack exhausted']):return 'stack_overflow'
    if any(s in text for s in ['out of memory','out_of_memory','memoryerror','heap exhausted','cannot allocate memory']):return 'oom'
    # SIGKILL is not evidence of OOM; do not guess.
    if result['returncode']<0:return 'signal_kill' if result['returncode']==-9 else 'crash'
    if result['returncode']:return 'crash'
    return 'ok'


def validate(payload,bench,size,iterations,warmup,expected):
    if payload.get('workload')!=bench or payload.get('size')!=size or payload.get('iterations')!=iterations:raise ValueError('Result identity/count mismatch')
    times=payload.get('kernel_ns');checks=payload.get('checksums')
    if not isinstance(times,list) or len(times)!=iterations+warmup or any(type(t)!=int or t<=0 for t in times):raise ValueError('Invalid kernel samples')
    if not isinstance(checks,list) or len(checks)!=len(times) or any(c!=expected for c in checks) or payload.get('checksum')!=expected:raise ValueError('Checksum mismatch (each iteration must match reference)')
    return times


def trial(bench,lang,variant,size,index,adapter,args,plan_info):
    parameters=MANIFEST['workloads'][bench]['sizes'][size]
    counts=MANIFEST['sizes'][size]
    iterations=args.iterations if args.iterations is not None else counts['iterations']
    warmup=args.warmup if args.warmup is not None else counts['warmup']
    if args.command=='verify':iterations,warmup=1,0
    record=dict(benchmark=bench,language=lang,variant=variant,size=size,parameters={k:v for k,v in parameters.items() if k!='expected'},trial=index,
                iterations=iterations,warmup=warmup,status='ok',checksum=None,first_kernel_ns=None,warm_kernel_ns=[],
                process_wall_ns=None,peak_rss_bytes=None,counters={k:None for k in COUNTERS},counter_scope={},
                kernel_timer='CLOCK_REALTIME' if lang=='plan' else 'monotonic',timer_scope='kernel',mode='in-memory-strict',stderr='')
    if isinstance(adapter,AdapterError):record.update(status=adapter.status,stderr=str(adapter));return record
    fixture,fixture_hash=ensure_fixture(BUILD/'fixtures',bench,parameters['argument'])
    record.update(fixture_sha256=fixture_hash,adapter=adapter)
    if lang=='plan':
        jailed=Path(adapter['directory'])/'src'/'fixtures'/fixture.name
        jailed.parent.mkdir(exist_ok=True)
        shutil.copyfile(fixture,jailed)
        fixture=Path("fixtures")/fixture.name
    runtime_env=os.environ.copy()
    if lang=='plan':
        for key in list(runtime_env):
            if key.startswith('PL_'):runtime_env.pop(key)
        runtime_env.update(MANIFEST['plan']['variants'][variant],PL_CODECACHE='0')
    argv=adapter['command']+[str(parameters['argument']),str(iterations),str(warmup),str(fixture),size]
    with tempfile.TemporaryDirectory(prefix='trial-',dir=BUILD) as directory:
        raw=child(argv,directory,runtime_env,args.timeout)
    record.update({k:v for k,v in raw.items() if k not in ('stdout','timed_out')});record['status']=classify(raw)
    if lang=='c' and raw['returncode']==70 and not raw['timed_out']:
        record['status']='oom'  # Reserved allocation-failure exit in the C driver.
    record['command']=argv;record['runtime_flags']={k:v for k,v in runtime_env.items() if k.startswith(('PL_','GHCRTS','OCAMLRUNPARAM','NODE_OPTIONS'))}
    if record['status']=='ok':
        try:
            payload=json.loads(raw['stdout'])
            times=validate(payload,bench,size,iterations,warmup,parameters['expected'])
            record.update(checksum=payload['checksum'],checksums=payload['checksums'],raw_kernel_ns=times,
                          first_kernel_ns=times[0],warm_kernel_ns=times[warmup:])
        except (ValueError,TypeError,AttributeError) as exc:
            record.update(status='incorrect_result',stderr=raw['stderr']+'\n'+str(exc),stdout=raw['stdout'][-12000:])
    else:record['stdout']=raw['stdout'][-12000:]
    if args.counters and lang=='plan' and record['status']=='ok':
        # Separate instrumented process: never substitute its timings for clean timings.
        runtime_env['PL_JIT_STATS']='1'
        with tempfile.TemporaryDirectory(prefix='instrument-',dir=BUILD) as directory:
            instrumentation=child(argv,directory,runtime_env,args.timeout)
        record['instrumentation']=dict(scope='process including setup and warmups',status=classify(instrumentation),stderr=instrumentation['stderr'],process_wall_ns=instrumentation['process_wall_ns'])
        matched=re.search(r'SLJIT compiled=(\d+) failed=(\d+) entries=(\d+) compile_ns=(\d+) code_bytes=(\d+)',instrumentation['stderr'])
        if matched and classify(instrumentation)=='ok':
            for name,value in zip(['jit_compiled','jit_failed','jit_entries','jit_compile_ns','jit_code_bytes'],matched.groups()):
                record['counters'][name]=int(value)
                record['counter_scope'][name]='separate process including setup, warmups and measured iterations'
    if args.counters and sys.platform.startswith('linux') and record['status']=='ok':
        if not shutil.which('perf'):
            record['hardware_counters_status']='missing_tool: perf'
        else:
            events=['cycles','instructions','branches','branch-misses','cache-misses']
            # Clean flags for this independently instrumented process.
            runtime_env.pop('PL_JIT_STATS',None)
            with tempfile.TemporaryDirectory(prefix='perf-stat-',dir=BUILD) as directory:
                counterfile=Path(directory)/'counters.csv'
                perf_argv=['perf','stat','-x,','-e',','.join(events),'-o',str(counterfile),'--']+argv
                instrument=child(perf_argv,directory,runtime_env,args.timeout)
                raw_counters=read_optional(counterfile) or ''
            record['hardware_instrumentation']=dict(status=classify(instrument),stderr=instrument['stderr'],raw=raw_counters,scope='separate whole process')
            record['hardware_counters_status']=classify(instrument)
            if classify(instrument)=='ok':
                for line in raw_counters.splitlines():
                    fields=line.split(',')
                    if len(fields)>=3 and fields[0].strip().isdigit() and fields[2].strip() in events:
                        key=fields[2].strip().replace('-','_')
                        record['counters'][key]=int(fields[0].strip());record['counter_scope'][key]='separate process including setup and all iterations'
    elif args.counters and not sys.platform.startswith('linux'):
        record['hardware_counters_status']='unsupported on this OS'
    return record


def report(data):
    groups={}
    for t in data['trials']:groups.setdefault((t['benchmark'],t['size'],t['language'],t['variant'],t['mode'],t['iterations'],t['warmup']),[]).append(t)
    cells={}
    for key,ts in groups.items():
        ok=[t for t in ts if t['status']=='ok']
        medians=[statistics.median(t['warm_kernel_ns']) for t in ok]
        median=statistics.median(medians) if medians else None
        cells[key]=(median,ok,ts,medians)
    print('| Workload / size | Language / variant | Correct / trials | Kernel median ms | MAD ms | First ms | Wall ms | Peak RSS MiB | PLAN / baseline | Status |')
    print('|---|---|---:|---:|---:|---:|---:|---:|---:|---|')
    for key,(median,ok,ts,medians) in sorted(cells.items()):
        b,size,lang,variant,mode,iterations,warmup=key
        plan=cells.get((b,size,'plan','jit',mode,iterations,warmup))
        ratio=plan[0]/median if median and plan and plan[0] is not None else None
        mad=statistics.median(abs(v-median) for v in medians) if medians else None
        first=statistics.median(t['first_kernel_ns'] for t in ok) if ok else None
        wall=statistics.median(t['process_wall_ns'] for t in ok) if ok else None
        rss=max((t['peak_rss_bytes'] for t in ok if t['peak_rss_bytes'] is not None),default=None)
        statuses=', '.join(sorted({t['status'] for t in ts}))
        fmt=lambda x,scale=1: '—' if x is None else f'{x/scale:.3f}'
        print(f'| {b} / {size} | {lang} / {variant} | {len(ok)}/{len(ts)} | {fmt(median,1e6)} | {fmt(mad,1e6)} | {fmt(first,1e6)} | {fmt(wall,1e6)} | {fmt(rss,1048576)} | {fmt(ratio)} | {statuses} |')
    print('\nMedians aggregate independent process medians. PLAN / baseline = PLAN time divided by baseline time; lower is better. Kernel scopes only; process wall includes setup. Failed trials are excluded, never zero-filled.')


def csv_ids(value,available,label):
    ids=value.split(',') if value else list(available)
    bad=set(ids)-set(available)
    if bad:raise ValueError(f'Unknown {label}: {", ".join(sorted(bad))}')
    return list(dict.fromkeys(ids))


def main(argv=None):
    parser=argparse.ArgumentParser(description=__doc__)
    sub=parser.add_subparsers(dest='command',required=True)
    sub.add_parser('list')
    p=sub.add_parser('report');p.add_argument('file',type=Path)
    for command in ('verify','run'):
        p=sub.add_parser(command)
        p.add_argument('--bench');p.add_argument('--lang');p.add_argument('--size');p.add_argument('--variant',default='jit')
        exclusive=p.add_mutually_exclusive_group();exclusive.add_argument('--quick',action='store_true');exclusive.add_argument('--all',action='store_true')
        p.add_argument('--repeats',type=int);p.add_argument('--warmup',type=int);p.add_argument('--iterations',type=int)
        p.add_argument('--timeout',type=float,default=120);p.add_argument('--seed',type=int,default=20261128)
        p.add_argument('--output',type=Path);p.add_argument('--counters',action='store_true')
        p.add_argument('--plan-bin',default=os.environ.get('PLAN_BIN'))
        p.add_argument('--plan-build-mode',default=os.environ.get('PLAN_BUILD_MODE','external/unspecified'))
    args=parser.parse_args(argv)
    if args.command=='list':
        for bench,spec in MANIFEST['workloads'].items():
            print(f'{bench:14} '+', '.join(f'{size}={v["argument"]}' for size,v in spec['sizes'].items()))
        print('Languages: '+', '.join(MANIFEST['languages']))
        print('PLAN variants: jit, interpreter (both frozen strict compileP6); durable/lazy unavailable')
        return 0
    if args.command=='report':report(json.loads(args.file.read_text()));return 0
    try:
        args.languages=csv_ids(args.lang,MANIFEST['languages'],'language')
        benches=csv_ids(args.bench,MANIFEST['workloads'],'benchmark')
        sizes=csv_ids(args.size or ('small' if args.quick or args.command=='verify' else 'small,medium,large' if args.all else 'medium'),MANIFEST['sizes'],'size')
        args.variants=csv_ids(args.variant,MANIFEST['plan']['variants'],'variant')
    except ValueError as exc:parser.error(str(exc))
    if args.timeout<=0 or (args.repeats is not None and args.repeats<1) or (args.iterations is not None and args.iterations<1) or (args.warmup is not None and args.warmup<0):parser.error('Counts/timeout must be positive (warmup may be zero)')
    if args.command=='verify':
        import unittest
        suite=unittest.defaultTestLoader.discover(str(ROOT/'tests'))
        if not unittest.TextTestRunner(stream=sys.stderr,verbosity=1).run(suite).wasSuccessful():return 1
    BUILD.mkdir(exist_ok=True)
    env=metadata(args);plan_info=None;plan_error=None
    if 'plan' in args.languages:
        try:plan_info=inspect_plan(args)
        except AdapterError as exc:plan_error=exc;print(f'PLAN: {exc}',file=sys.stderr)
    env['plan']=plan_info
    adapters={}
    for bench,lang in itertools.product(benches,args.languages):
        try:adapters[bench,lang]=plan_error if lang=='plan' and plan_error else prepare(bench,lang,env,plan_info)
        except (AdapterError,OSError) as exc:adapters[bench,lang]=exc if isinstance(exc,AdapterError) else AdapterError('build_error',str(exc))
        if isinstance(adapters[bench,lang],AdapterError):print(f'{bench}/{lang}: {adapters[bench,lang].status}: {adapters[bench,lang]}',file=sys.stderr)
    repeats=1 if args.command=='verify' else args.repeats or (3 if args.quick else 5)
    order=[(b,l,v,s,i) for i in range(repeats) for b in benches for s in sizes for l in args.languages for v in (args.variants if l=='plan' else ['default'])]
    random.Random(args.seed).shuffle(order)
    env['trial_order']=[list(x) for x in order]
    data=dict(schema_version=1,environment=env,trials=[])
    output=args.output or ROOT/'results'/('verify.json' if args.command=='verify' else 'run.json')
    output=output.resolve();output.parent.mkdir(parents=True,exist_ok=True)
    for b,l,v,s,i in order:
        result=trial(b,l,v,s,i,adapters[b,l],args,plan_info);data['trials'].append(result)
        temp=output.with_suffix(output.suffix+'.tmp');temp.write_text(json.dumps(data,indent=2)+'\n');temp.replace(output)
        print(f'{b}/{l}/{v}/{s} #{i}: {result["status"]}',file=sys.stderr,flush=True)
    report(data)
    print(f'\nResults: {output}',file=sys.stderr)
    return 0 if all(t['status']=='ok' for t in data['trials']) else 1

if __name__=='__main__':raise SystemExit(main())
