import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
import run
from adapters.codegen.generate import generate, BENCHES, RECORDS, Emit
from adapters.drivers import driver
from fixtures import reference as ref


def kernel(bench):
    spec=importlib.util.spec_from_file_location('kernel_'+bench,ROOT/'workloads'/bench/'python/kernel.py')
    mod=importlib.util.module_from_spec(spec);spec.loader.exec_module(mod);return mod


def values(xs):
    out=[]
    while xs is not None:out.append(xs.value);xs=xs.rest
    return out


class References(unittest.TestCase):
    def test_prng_known_words(self):
        rng=ref.words()
        self.assertEqual([next(rng) for _ in range(5)],[2274908837,358294691,1210119364,2176035992,1882851208])

    def test_golden_unification(self):
        x,y=ref.var(0),ref.var(1);a,b=ref.const(1),ref.const(2)
        self.assertIsNone(ref.unify([(ref.app(7,x,x),ref.app(7,a,b))],1))
        self.assertIsNone(ref.unify([(x,ref.app(7,x))],1))
        env=ref.unify([(ref.app(7,x,y),ref.app(7,y,a))],2)
        self.assertEqual(ref.deref(x,env),a);self.assertEqual(ref.deref(y,env),a)
        self.assertEqual(ref.unify([(a,a)],0),[])
        self.assertIsNone(ref.unify([(ref.app(1,a),ref.app(1,a,b))],0))

    def test_measured_unifier_golden(self):
        m=kernel('unify');x=m.Term(0,0,None);y=m.Term(0,1,None);a=m.Term(1,1,None);b=m.Term(1,2,None)
        app=lambda *xs:m.Term(2,7,self.terms(m,xs))
        solve=lambda a,b,n:m.k_solve(m.Equation(a,b,None),m.k_bindings(n+1))
        self.assertIsNone(solve(app(x,x),app(a,b),1))
        self.assertIsNone(solve(x,app(x),1))
        env=solve(app(x,y),app(y,a),2)
        self.assertEqual(m.k_deref(x,env),a);self.assertEqual(m.k_deref(y,env),a)
        self.assertEqual(m.k_digest(app(a,b),env),ref.digest(ref.app(7,ref.const(1),ref.const(2)),[]))

    @staticmethod
    def terms(m,xs):
        out=None
        for x in reversed(xs):out=m.Terms(x,out)
        return out

    def test_manifest_small_reference(self):
        for b,spec in run.MANIFEST['workloads'].items():
            p=spec['sizes']['small']
            with self.subTest(benchmark=b):self.assertEqual(ref.expected(b,p['argument']),p['expected'])

    def test_fixture_reproducibility(self):
        with tempfile.TemporaryDirectory() as d:
            p,h=ref.ensure_fixture(d,'avl',20);before=p.read_bytes()
            p.write_text('corrupt\n');p2,h2=ref.ensure_fixture(d,'avl',20)
            self.assertEqual(h,h2);self.assertEqual(p2.read_bytes(),before)

    def test_signed_rounding(self):
        m=kernel('mandelbrot')
        for n in [-8193,-4097,-4096,-1,0,1,4095,4096]:self.assertEqual(m.k_sfloor(n),n//4096)
        self.assertEqual(values(m.k_mandelbrot(8,None)),[int(ref.expected('mandelbrot',8))])

    def test_tree_nodes_have_distinct_runtime_paths(self):
        m=kernel('binary-trees');t=m.k_tree_make(5,1);seen=set();stamps=set();todo=[t]
        while todo:
            node=todo.pop();self.assertNotIn(id(node),seen);seen.add(id(node));stamps.add(node.stamp)
            if node.left is None:self.assertEqual(node.payload,1)
            else:
                self.assertEqual(node.left.stamp,2*node.stamp)
                self.assertEqual(node.right.stamp,2*node.stamp+1)
                todo.extend([node.left,node.right])
        self.assertEqual(len(seen),63);self.assertEqual(len(stamps),63)

    def test_upstream_richards(self):
        path=ROOT/'workloads/richards/upstream';sys.path.insert(0,str(path))
        self.assertEqual(hashlib.sha256((path/'richards.py').read_bytes()).hexdigest(),run.MANIFEST['upstream']['richards']['source_sha256'])
        try:
            spec=importlib.util.spec_from_file_location('upstream_richards',path/'richards.py')
            mod=importlib.util.module_from_spec(spec);spec.loader.exec_module(mod)
            s=mod._Scheduler();self.assertTrue(s.start());self.assertEqual((s._queue_count,s._hold_count),(23246,9297))
            self.assertEqual(values(kernel('richards').k_richards(1,None)),[1,23246,9297])
        finally:sys.path.remove(str(path))


class AVL(unittest.TestCase):
    def setUp(self):self.m=kernel('avl')
    def inspect(self,t,lo=-1,hi=10**12):
        if t is None:return {},0
        self.assertTrue(lo<t.key<hi)
        l,lh=self.inspect(t.left,lo,t.key);r,rh=self.inspect(t.right,t.key,hi)
        self.assertLessEqual(abs(lh-rh),1);self.assertEqual(t.height,1+max(lh,rh))
        return {**l,t.key:t.value,**r},t.height
    def test_rotations_and_deletion(self):
        for keys in [[3,2,1],[1,2,3],[3,1,2],[1,3,2]]:
            root=None
            for k in keys:root=self.m.k_insert(root,k,k*10)
            self.assertEqual(root.key,2);self.inspect(root)
            root=self.m.k_delete(root,2)
            self.assertEqual(self.inspect(root)[0],{1:10,3:30})
    def test_prior_roots_never_change(self):
        root=None;reference={};saved=[];rng=ref.words()
        for i in range(1500):
            r,k=next(rng),next(rng)%128
            if r%10<5:root=self.m.k_insert(root,k,r%65536);reference[k]=r%65536
            elif r%10<7:root=self.m.k_delete(root,k);reference.pop(k,None)
            else:self.assertEqual(self.m.k_lookup(root,k),reference.get(k,0))
            if i%37==0:saved.append((root,reference.copy()))
            self.assertEqual(self.inspect(root)[0],reference)
        for t,expected in saved:self.assertEqual(self.inspect(t)[0],expected)


class Harness(unittest.TestCase):
    def test_scalar_c_functions_do_not_run_allocator(self):
        self.assertNotIn('drain()',Emit('c').function('ack'))
        self.assertIn('__asm__ volatile',driver('ackermann','c'))

    def test_generated_sources_current(self):self.assertEqual(generate(check=True),[])
    def test_all_plan_functions_in_freeze_root(self):
        for b in BENCHES:
            source=(ROOT/'workloads'/b/'plan/kernel.rvr').read_text()+driver(b,'plan')
            names=set(re.findall(r'^\(define \(([^\s()]+)',source,re.M))-{'bench-main'}
            freeze=re.search(r'\(define frozen \(Seq installed \(Save \(Pin \[([^]]+)\]',source).group(1).split()
            self.assertEqual(names,set(freeze),b)
            self.assertLess(source.index('(Install 6)'),source.index('(define frozen'))
            self.assertIn('(Seq frozen',source)
            self.assertNotIn('(lambda',source)
            self.assertIn('(DeepSeq result (Now nonce))',source)
            # Rex string literals do not support backslash-escaped quotes.
            self.assertNotIn('\\"',source)
            stripped=re.sub(r'"[^"\n]*"','',source)
            self.assertEqual(stripped.count('('),stripped.count(')'),b)
    def test_plan_missing_frozen_function_rejected(self):
        source=(ROOT/'workloads/ackermann/plan/kernel.rvr').read_text()+driver('ackermann','plan')
        self.assertGreater(run.validate_plan_freeze(source),0)
        with self.assertRaises(run.AdapterError):
            run.validate_plan_freeze(source+'\n(define (unsaved x) x)\n')

    def test_python_driver_repeated_samples(self):
        import os
        with tempfile.TemporaryDirectory() as d:
            directory=Path(d)
            fixture=directory/'empty.txt';fixture.write_text('')
            for bench,n,want in [('ackermann',5,'253'),('pipeline',10,'115')]:
                source=directory/'main.py'
                source.write_text((ROOT/'workloads'/bench/'python/kernel.py').read_text()+driver(bench,'python'))
                result=run.child([sys.executable,str(source),str(n),'2','1',str(fixture),'small'],directory,dict(os.environ),10)
                self.assertEqual(result['returncode'],0,result['stderr'])
                payload=json.loads(result['stdout'])
                run.validate(payload,bench,'small',2,1,want)

    def test_all_iterations_checked(self):
        p=dict(workload='ackermann',size='small',iterations=2,checksum='253',checksums=['253']*3,kernel_ns=[1,2,3])
        self.assertEqual(run.validate(p,'ackermann','small',2,1,'253'),[1,2,3])
        p['checksums'][0]='wrong'
        with self.assertRaises(ValueError):run.validate(p,'ackermann','small',2,1,'253')
    def test_bad_sample_rejected(self):
        p=dict(workload='x',size='small',iterations=1,checksum='1',checksums=['1'],kernel_ns=[-1])
        with self.assertRaises(ValueError):run.validate(p,'x','small',1,0,'1')
    def test_child_timeout_rss_and_classification(self):
        with tempfile.TemporaryDirectory() as d:
            r=run.child([sys.executable,'-c','print("hello")'],d,dict(__import__('os').environ),5)
            self.assertEqual(r['stdout'].strip(),'hello');self.assertEqual(run.classify(r),'ok')
            self.assertGreater(r['peak_rss_bytes'],0)
            r=run.child([sys.executable,'-c','import time;time.sleep(5)'],d,dict(__import__('os').environ),0.05)
            self.assertEqual(run.classify(r),'timeout')
        base=dict(timed_out=False,returncode=1,stderr='RecursionError')
        self.assertEqual(run.classify(base),'stack_overflow')
        self.assertEqual(run.classify(dict(base,stderr='MemoryError')),'oom')
        self.assertEqual(run.classify(dict(base,stderr='Fatal error: exception Out_of_memory')),'oom')
        self.assertEqual(run.classify(dict(base,returncode=-9,stderr='')),'signal_kill')
    def test_stale_plan_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/'wisp';p.write_text('PL_JIT_THRESHOLD');p.chmod(0o755)
            import os
            os.utime(p,(1,1))
            args=type('Args',(),dict(plan_bin=str(p),variants=['jit'],plan_build_mode='test'))()
            with self.assertRaises(run.AdapterError) as e:run.inspect_plan(args)
            self.assertEqual(e.exception.status,'stale_binary')
    def test_stale_plangrm_source_rejected(self):
        import os
        with tempfile.TemporaryDirectory() as d:
            root=Path(d);(root/'pkg').mkdir();compiler=root/'tools/plangrm';compiler.mkdir(parents=True)
            for p in [root/'Makefile',*[compiler/name for name in ('generate.py','version.py','bst.rvr','plangrm.rvr')]]:
                p.write_text('');os.utime(p,(1,1))
            binary=root/'wisp';binary.write_text('PL_JIT_THRESHOLD');binary.chmod(0o755);os.utime(binary,(2,2))
            args=type('Args',(),dict(plan_bin=str(binary),variants=['jit'],plan_build_mode='test'))()
            with patch.object(run,'REPO',root):
                run.inspect_plan(args)
                os.utime(compiler/'plangrm.rvr',(3,3))
                with self.assertRaises(run.AdapterError) as e:run.inspect_plan(args)
                self.assertEqual(e.exception.status,'stale_binary')
    def test_missing_cells_not_zero(self):
        t=dict(benchmark='ackermann',size='small',language='c',variant='default',mode='in-memory-strict',iterations=1,warmup=0,status='missing_tool')
        stream=io.StringIO()
        with contextlib.redirect_stdout(stream):run.report({'trials':[t]})
        self.assertIn('missing_tool',stream.getvalue());self.assertIn('0/1',stream.getvalue());self.assertNotIn('0.000',stream.getvalue())

if __name__=='__main__':unittest.main()
