#!/usr/bin/env python3
"""Emit inspectable native source, not an interpreter, from kernels.py's AST."""
import ast
import json
from pathlib import Path

try:
    from .native_signed import NAMES as SIGNED_NAMES, emit as signed_emit
except ImportError:
    from native_signed import NAMES as SIGNED_NAMES, emit as signed_emit

ROOT = Path(__file__).resolve().parents[2]
TREE = ast.parse(Path(__file__).with_name('kernels.py').read_text())
RECORDS = {x.name: [(a.target.id, a.annotation.id) for a in x.body] for x in TREE.body if isinstance(x, ast.ClassDef)}
FUNCS = {x.name: x for x in TREE.body if isinstance(x, ast.FunctionDef)}
BENCHES = {name: spec['entry'] for name, spec in json.loads((ROOT/'manifest.json').read_text())['workloads'].items()}
EXT = dict(c='c', python='py', js='js', ocaml='ml', haskell='hs', scheme='ss', plan='rvr')
PRIMS = {'maximum','minimum','power2','bitxor','boolint'}

def deps(name):
    found = set()
    def visit(n):
        if n in found: return
        found.add(n)
        for x in ast.walk(FUNCS[n]):
            if isinstance(x, ast.Name) and x.id in FUNCS: visit(x.id)
    visit(name)
    # Setup functions, outside timing.
    for n in {'pipeline':['range_list'], 'avl':['operations','reverse_ops'], 'unify':['make_cases']}.get(name, []): visit(n)
    order=[]
    def ordered(n):
        if n in order:return
        for x in ast.walk(FUNCS[n]):
            if isinstance(x,ast.Name) and x.id in FUNCS and x.id!=n:ordered(x.id)
        order.append(n)
    for n in FUNCS:
        if n in found:ordered(n)
    return order

class Emit:
    def __init__(self, lang): self.lang=lang; self.counter=0; self.env={}; self.owned=[]
    def fresh(self): self.counter+=1; return 'v'+str(self.counter)
    def typ(self,x):
        if isinstance(x,ast.Name):
            if x.id in self.env:return self.env[x.id]
            return 'Fn'+str(len(FUNCS[x.id].args.args))
        if isinstance(x,ast.Constant): return 'int'
        if isinstance(x,ast.Attribute): return dict(RECORDS[self.typ(x.value)])[x.attr]
        if isinstance(x,(ast.BinOp,ast.UnaryOp)): return 'int'
        if isinstance(x,(ast.Compare,ast.BoolOp)):return 'bool'
        if isinstance(x,ast.IfExp):return self.typ(x.body)
        if isinstance(x,ast.Call):
            n=x.func.id
            if n=='nil':return x.args[0].id
            if n=='empty':return 'bool'
            if n=='replace':return self.typ(x.args[0])
            if n in RECORDS:return n
            if n in PRIMS:return 'int'
            if n in self.env:return 'int'
            return FUNCS[n].returns.id
        raise ValueError(ast.dump(x))
    def ctype(self,t): return {'int':'int64_t','bool':'bool','Fn1':'Fn1','Fn2':'Fn2'}.get(t,t+'*')
    def name(self,n): return 'k_'+n if n in FUNCS or n in self.env else n
    def attr(self,obj,t,field):
        l=self.lang
        if l in ('python','js'):return f'{obj}.{field}'
        if l=='c':return f'{obj}->{field}'
        if l in ('ocaml','haskell'):return f'({t.lower()}_{field} {obj})'
        if l=='scheme':return f'(vector-ref {obj} {list(dict(RECORDS[t])).index(field)})'
        return f'(Ix {list(dict(RECORDS[t])).index(field)} {obj})'
    def literal(self,n):
        if isinstance(n,bool):return {'ocaml':str(n).lower(),'haskell':str(n),'scheme':'#t' if n else '#f','plan':'1' if n else '0'}.get(self.lang,str(n).lower() if self.lang in ('c','js') else str(n))
        return str(n)
    def nil(self,t):return {'python':'None','js':'null','c':'NULL','ocaml':'Nil'+t,'haskell':'Nil'+t,'scheme':'#f','plan':'0'}[self.lang]
    def pure(self,x):
        """Expressions for Python/JS/ML/Scheme/PLAN; C/Haskell calls lower below."""
        l=self.lang
        if isinstance(x,ast.Constant):return self.literal(x.value)
        if isinstance(x,ast.Name):return self.name(x.id)
        if isinstance(x,ast.Attribute):return self.attr(self.pure(x.value),self.typ(x.value),x.attr)
        if isinstance(x,ast.Call):
            n=x.func.id
            if n=='nil':return self.nil(x.args[0].id)
            if n=='replace':
                t=self.typ(x.args[0]); changes={a.arg:a.value for a in x.keywords}
                args=[self.pure(changes[f]) if f in changes else self.attr(self.pure(x.args[0]),t,f) for f,_ in RECORDS[t]]
                return self.call(t,args)
            return self.call(n,[self.pure(a) for a in x.args],self.typ(x.args[0]) if x.args else None)
        if isinstance(x,ast.IfExp):return self.cond(self.pure(x.test),self.pure(x.body),self.pure(x.orelse))
        if isinstance(x,ast.UnaryOp):
            a=self.pure(x.operand)
            return {'python':f'(not {a})','js':f'(!{a})','c':f'(!{a})','ocaml':f'(not {a})','haskell':f'(not {a})','scheme':f'(not {a})','plan':f'(Nil {a})'}[l]
        if isinstance(x,ast.BoolOp):
            parts=[self.pure(a) for a in x.values]; isand=isinstance(x.op,ast.And)
            if l=='plan':
                out=parts[-1]
                for a in reversed(parts[:-1]):out='('+('And' if isand else 'Or')+' '+a+' '+out+')'
                return out
            if l=='scheme':return '('+('and' if isand else 'or')+' '+' '.join(parts)+')'
            op=('and' if isand else 'or') if l=='python' else ('&&' if isand else '||')
            return '('+(' '+op+' ').join(parts)+')'
        if isinstance(x,ast.Compare):a=self.pure(x.left); b=self.pure(x.comparators[0]); op=type(x.ops[0]).__name__
        elif isinstance(x,ast.BinOp):a=self.pure(x.left); b=self.pure(x.right); op=type(x.op).__name__
        else:raise ValueError(ast.dump(x))
        ops=dict(Add='+',Sub='-',Mult='*',FloorDiv='//',Mod='%',Eq='==',NotEq='!=',Lt='<',LtE='<=',Gt='>',GtE='>=')
        if l=='scheme':return f'({dict(FloorDiv="div",Mod="mod",Eq="=",NotEq="not-equal").get(op,ops[op])} {a} {b})'
        if l=='plan':return f'({dict(Add="Add",Sub="Sub",Mult="Mul",FloorDiv="Div",Mod="Mod",Eq="Eq",NotEq="Ne",Lt="Lt",LtE="Le",Gt="Gt",GtE="Ge")[op]} {a} {b})'
        sym=ops[op]
        if l=='ocaml':sym=dict(FloorDiv='/',Mod='mod',Eq='=',NotEq='<>').get(op,sym)
        if l=='haskell':sym=dict(FloorDiv='`div`',Mod='`mod`',NotEq='/=').get(op,sym)
        if l=='c' and op=='FloorDiv':sym='/'
        if l=='js' and op=='FloorDiv':return f'Math.floor({a} / {b})'
        return f'({a} {sym} {b})'
    def cond(self,c,a,b):
        l=self.lang
        if l=='python':return f'({a} if {c} else {b})'
        if l in ('c','js'):return f'({c} ? {a} : {b})'
        if l in ('ocaml','haskell'):return f'(if {c} then {a} else {b})'
        return f'({"If" if l=="plan" else "if"} {c} {a} {b})'
    def call(self,n,args,argtype=None):
        l=self.lang
        if n=='empty':
            a=args[0]
            if l=='python':return f'({a} is None)'
            if l in ('c','js'):return f'({a} == {"NULL" if l=="c" else "null"})'
            if l in ('ocaml','haskell'):return f'(empty_{argtype.lower()} {a})'
            return f'({"not" if l=="scheme" else "Nil"} {a})'
        if n=='boolint':
            return self.cond(args[0],'1','0')
        if n in PRIMS:
            nm={'maximum':('max','Math.max','imax','max','max','max','pmax'), 'minimum':('min','Math.min','imin','min','min','min','pmin'), 'power2':('power2','power2','power2','power2','power2','power2','power2'), 'bitxor':('bitxor','bitxor','bitxor','bitxor','bitxor','bitwise-xor','pxor')}[n][['python','js','c','ocaml','haskell','scheme','plan'].index(l)]
        elif n in RECORDS:nm={'python':n,'js':'new '+n,'c':'new_'+n,'ocaml':'Mk'+n,'haskell':'Mk'+n,'scheme':'vector','plan':'mk_'+n}[l]
        else:nm=self.name(n)
        if l in ('python','js','c'):return nm+'('+', '.join(args)+')'
        if l=='ocaml' and n in RECORDS:return '('+nm+' ('+', '.join(args)+'))'
        if l=='ocaml' and not args:return '('+nm+' ())'
        return '('+nm+(' '+' '.join(args) if args else (' 0' if l=='plan' else ''))+')'
    def imperative(self,stmts,indent=1):
        lines=[]; l=self.lang; pad='  '*indent
        for st in stmts:
            if isinstance(st,ast.Assign):
                n=st.targets[0].id; self.env[n]=self.typ(st.value)
                lines.append(pad+('const ' if l=='js' else '')+self.name(n)+' = '+self.pure(st.value)+(';' if l=='js' else ''))
            elif isinstance(st,ast.If):
                lines.append(pad+('if ('+self.pure(st.test)+') {' if l=='js' else 'if '+self.pure(st.test)+':'))
                lines+=self.imperative(st.body,indent+1)
                if l=='js':lines.append(pad+'}')
            elif isinstance(st,ast.Return):
                x=st.value
                if self.fn!='ack' and isinstance(x,ast.Call) and x.func.id==self.fn:
                    args=[self.name(a.arg) for a in self.params]; vals=[self.pure(a) for a in x.args]
                    lines.append(pad+('['+', '.join(args)+'] = ['+', '.join(vals)+'];' if l=='js' else ', '.join(args)+' = '+', '.join(vals)))
                    lines.append(pad+'continue'+(';' if l=='js' else ''))
                else:lines.append(pad+'return '+self.pure(x)+(';' if l=='js' else ''))
        return lines
    def functional(self,stmts):
        l=self.lang; st=stmts[0]; rest=stmts[1:]
        if isinstance(st,ast.Return):return self.pure(st.value)
        if isinstance(st,ast.If):return self.cond(self.pure(st.test),self.functional(st.body),self.functional(rest))
        n=st.targets[0].id; val=self.pure(st.value); self.env[n]=self.typ(st.value); tail=self.functional(rest); n=self.name(n)
        if l=='ocaml':return f'(let {n} = {val} in\n{tail})'
        if l=='scheme':return f'(let (({n} {val}))\n{tail})'
        return f'(begin (define {n} {val}) (Seq {n}\n{tail}))'
    def lower(self,x,lines):
        """A-normal lowering guarantees owned C temporaries and sequenced Haskell IO."""
        l=self.lang
        if isinstance(x,(ast.Name,ast.Constant)):return self.pure(x)
        if isinstance(x,ast.Attribute):return self.attr(self.lower(x.value,lines),self.typ(x.value),x.attr)
        if isinstance(x,ast.IfExp):
            # Branches in this IR are pure constructors/scalars. Lower through a
            # generated helper block so the unselected branch never executes.
            c=self.lower(x.test,lines); a=[]; b=[]
            before=self.owned.copy(); av=self.lower(x.body,a); ao=self.owned[len(before):]; self.owned=before.copy(); bv=self.lower(x.orelse,b); bo=self.owned[len(before):]; self.owned=before; t=self.typ(x); v=self.fresh()
            if l=='c':
                lines.append(f'{self.ctype(t)} {v};')
                if t in RECORDS:av=f'retain({av})';bv=f'retain({bv})';self.owned.append(v)
                lines.append(f'if ({c}) {{ '+ ' '.join(a)+f' {v} = {av}; '+''.join(f'unref({q});' for q in ao)+' } else { '+' '.join(b)+f' {v} = {bv}; '+''.join(f'unref({q});' for q in bo)+' }')
            else:
                lines.append(f'{v} <- if {c} then do {{ '+ '; '.join(a+[f'pure {av}'])+' } else do { '+'; '.join(b+[f'pure {bv}'])+' }')
            return v
        if isinstance(x,ast.BoolOp):
            # Keep short circuiting: nullable access in the RHS is meaningful.
            vals=[self.lower(a,lines) for a in x.values]
            return '('+(' && ' if isinstance(x.op,ast.And) else ' || ').join(vals)+')'
        if isinstance(x,ast.UnaryOp):return ('(!' if l=='c' else '(not ')+self.lower(x.operand,lines)+')'
        if isinstance(x,(ast.Compare,ast.BinOp)):
            a=x.left; b=x.comparators[0] if isinstance(x,ast.Compare) else x.right
            av=self.lower(a,lines);bv=self.lower(b,lines)
            # Reuse operator formatting with synthetic names.
            aa=self.fresh();bb=self.fresh(); self.env[aa]=self.typ(a);self.env[bb]=self.typ(b)
            clone=ast.Compare(ast.Name(aa),x.ops,[ast.Name(bb)]) if isinstance(x,ast.Compare) else ast.BinOp(ast.Name(aa),x.op,ast.Name(bb))
            out=self.pure(clone).replace(self.name(aa),av).replace(self.name(bb),bv)
            return out
        assert isinstance(x,ast.Call)
        n=x.func.id
        if n=='nil':return self.nil(x.args[0].id)
        if n=='replace':
            t=self.typ(x.args[0]); obj=self.lower(x.args[0],lines); kw={k.arg:k.value for k in x.keywords}
            args=[self.lower(kw[f],lines) if f in kw else self.attr(obj,t,f) for f,_ in RECORDS[t]];n=t
        else:args=[self.lower(a,lines) for a in x.args]
        call=self.call(n,args,self.typ(x.args[0]) if x.args else None)
        if n in PRIMS or n=='empty':return call
        v=self.fresh(); t=self.typ(x)
        if l=='c':
            lines.append(f'{self.ctype(t)} {v} = {call};')
            if t in RECORDS:self.owned.append(v)
        else:
            lines.append(f'{v} <- '+('evaluate '+call if n in RECORDS else call))
        return v
    def cblock(self,stmts):
        lines=[]
        for st in stmts:
            if isinstance(st,ast.Assign):
                n=st.targets[0].id;t=self.typ(st.value);v=self.lower(st.value,lines);self.env[n]=t
                lines.append(f'{self.ctype(t)} {self.name(n)} = {v};')
            elif isinstance(st,ast.If):
                cond=self.lower(st.test,lines); owned=self.owned.copy()
                body=self.cblock(st.body);self.owned=owned
                lines.append(f'if ({cond}) {{\n'+body+'\n}')
            else:
                x=st.value
                tail=self.fn!='ack' and isinstance(x,ast.Call) and x.func.id==self.fn
                if tail:
                    vals=[]
                    for a in x.args:
                        v=self.lower(a,lines);tmp=self.fresh();t=self.typ(a)
                        lines.append(f'{self.ctype(t)} {tmp} = '+(f'retain({v})' if t in RECORDS else v)+';');vals.append(tmp)
                    lines+=self.cleanup()
                    lines += [f'{self.name(a.arg)} = {v};' for a,v in zip(self.params,vals)]+['continue;']
                else:
                    v=self.lower(x,lines);t=self.typ(x)
                    lines.append(f'{self.ctype(t)} result = '+(f'retain({v})' if t in RECORDS else v)+';')
                    lines+=self.cleanup();lines.append('return result;')
        return '\n'.join(lines)
    def cleanup(self):return [f'unref({v});' for v in self.owned]+(['drain();'] if self.owned else [])
    def hblock(self,stmts):
        lines=[];st=stmts[0];rest=stmts[1:]
        if isinstance(st,ast.Assign):
            n=st.targets[0].id;t=self.typ(st.value);v=self.lower(st.value,lines);self.env[n]=t
            lines.append(f'let {{ !{self.name(n)} = {v} }}');lines.append(self.hblock(rest))
        elif isinstance(st,ast.If):
            v=self.lower(st.test,lines)
            lines.append(f'if {v} then do {{ {self.hblock(st.body)} }} else do {{ {self.hblock(rest)} }}')
        else:
            v=self.lower(st.value,lines);lines.append(f'evaluate {v}')
        return '; '.join(lines)
    def function(self,n):
        f=FUNCS[n];self.fn=n;self.params=f.args.args;self.env={a.arg:a.annotation.id for a in self.params};self.owned=[]
        l=self.lang;args=[self.name(a.arg) for a in self.params];name=self.name(n)
        if l in ('python','js'):
            header=('def '+name+'('+', '.join(args)+'):' if l=='python' else 'function '+name+'('+', '.join(args)+') {')
            if n!='ack':return header+'\n'+('  while True:\n' if l=='python' else '  while (true) {\n')+'\n'.join(self.imperative(f.body,2))+ ('\n  }\n}' if l=='js' else '')+'\n'
            return header+'\n'+'\n'.join(self.imperative(f.body))+ ('\n}' if l=='js' else '')+'\n'
        if l=='c':
            header=self.ctype(f.returns.id)+' '+name+'('+', '.join(self.ctype(a.annotation.id)+' '+self.name(a.arg) for a in self.params)+')'
            retained=[self.name(a.arg) for a in self.params if a.annotation.id in RECORDS];self.owned=retained.copy()
            body=self.cblock(f.body)
            return header+' {\n'+ '\n'.join(f'retain({v});' for v in retained)+'\nwhile (true) {\n'+body+'\n}\n}\n'
        if l=='haskell':
            t=lambda s: {'int':'Int64','Fn1':'(Int64 -> IO Int64)','Fn2':'(Int64 -> Int64 -> IO Int64)'}.get(s,s)
            sig=' -> '.join([t(a.annotation.id) for a in self.params]+['IO '+t(f.returns.id)])
            return f'{name} :: {sig}\n{name} '+ ' '.join('!'+a for a in args)+' = do { '+self.hblock(f.body)+' }\n'
        body=self.functional(f.body)
        if l=='ocaml':return name+' '+(' '.join(args) or '()')+' =\n'+body
        if l=='scheme':return '(define ('+name+(' '+' '.join(args) if args else '')+')\n'+body+')\n'
        # Strict arguments, pinned top-level functions, no local anonymous laws.
        for a in reversed(args):body=f'(Seq {a} {body})'
        return '(define ('+name+(' '+' '.join(args) if args else ' unused')+')\n'+body+')\n'

def declarations(l):
    out=[]
    if l=='python':
        out=['from dataclasses import make_dataclass','import sys','sys.setrecursionlimit(20000)','def power2(x): return 1 << x','def bitxor(a,b): return a ^ b']
        for t,fields in RECORDS.items():out.append(f'{t} = make_dataclass({t!r}, {[f for f,_ in fields]!r}, frozen=True, slots=True)')
    if l=='js':
        out=['"use strict";','function power2(x) { return 2 ** x; }','function bitxor(a,b) { return (a ^ b) >>> 0; }']
        for t,fields in RECORDS.items():out.append('class '+t+' { constructor('+','.join(f for f,_ in fields)+') {'+''.join(f'this.{f} = {f};' for f,_ in fields)+'} }')
    if l=='ocaml':
        for i,(t,fields) in enumerate(RECORDS.items()):out.append(('type ' if i==0 else 'and ')+t.lower()+' = Nil'+t+' | Mk'+t+' of '+' * '.join('int' if ty=='int' else ty.lower() for _,ty in fields))
        for t,fields in RECORDS.items():
            out.append(f'let empty_{t.lower()} = function Nil{t} -> true | _ -> false')
            for f,_ in fields:out.append(f'let {t.lower()}_{f} = function Mk{t} ('+', '.join('x' if ff==f else '_' for ff,_ in fields)+') -> x | _ -> failwith "empty record"')
        out+=['let power2 x = 1 lsl x','let bitxor a b = a lxor b']
    if l=='haskell':
        out=['{-# LANGUAGE BangPatterns #-}','module Main where','import Control.Exception (evaluate)','import Data.Int','import Data.Bits','import System.Environment','import GHC.Clock','import System.IO','import Data.List (intercalate)']
        for t,fields in RECORDS.items():
            out.append('data '+t+' = Nil'+t+' | Mk'+t+' { '+', '.join(t.lower()+'_'+f+' :: !'+('Int64' if ty=='int' else ty) for f,ty in fields)+' }')
            out.append(f'empty_{t.lower()} Nil{t} = True\nempty_{t.lower()} _ = False')
        out+=['power2 :: Int64 -> Int64','power2 x = shiftL 1 (fromIntegral x)','bitxor :: Int64 -> Int64 -> Int64','bitxor = xor']
    if l=='scheme':out=['(import (chezscheme))','(define (power2 x) (expt 2 x))','(define (not-equal a b) (not (= a b)))']
    if l=='plan':
        out=['(#bind std (#module std))','(#import std)','(#bind plangrm (#module plangrm))','(#import plangrm)','(define (power2 x) (Lsh 1 x))', '(define (pmax a b) (If (Gt a b) a b))', '(define (pmin a b) (If (Lt a b) a b))', '(define (pxor_go a b bit acc) (If (Or a b) (pxor_go (Div a 2) (Div b 2) (Mul bit 2) (Add acc (Mul bit (Mod (Add a b) 2)))) acc))', '(define (pxor a b) (pxor_go a b 1 0))']
        for t,fields in RECORDS.items():
            args=[f'arg{i}' for i in range(len(fields))];body='['+' '.join(args)+']'
            for a in reversed(args):body=f'(Seq {a} {body})'
            out.append('(define (mk_'+t+' '+' '.join(args)+') '+body+')')
    if l=='c':
        e=Emit(l)
        out=['#define _POSIX_C_SOURCE 200809L','#include <stdbool.h>','#include <stdint.h>','#include <stdio.h>','#include <stdlib.h>','#include <inttypes.h>','#include <time.h>','#include <string.h>',
             'typedef int64_t (*Fn1)(int64_t); typedef int64_t (*Fn2)(int64_t,int64_t);',
             'typedef struct RC { size_t refs; void (*drop)(void*); struct RC *next; } RC;',
             'static RC *garbage; static size_t live_nodes;',
             'static void *retain(void *p) { if(p) ((RC*)p)->refs++; return p; }',
             'static void unref(void *p) { if(p && --((RC*)p)->refs == 0) { ((RC*)p)->next=garbage; garbage=p; } }',
             'static void drain(void) { while(garbage) { RC *p=garbage; garbage=p->next; p->drop(p); free(p); live_nodes--; } }',
             'static void *allocate(size_t n, void (*drop)(void*)) { RC *p=malloc(n); if(!p){fputs("out of memory\\n",stderr);exit(70);} p->refs=1;p->drop=drop;p->next=NULL;live_nodes++;return p; }',
             'static int64_t imax(int64_t a,int64_t b){return a>b?a:b;} static int64_t imin(int64_t a,int64_t b){return a<b?a:b;}',
             'static int64_t power2(int64_t x){return INT64_C(1)<<x;} static int64_t bitxor(int64_t a,int64_t b){return a^b;}']
        out += [f'typedef struct {t} {t};' for t in RECORDS]
        for t,fields in RECORDS.items():out.append(f'struct {t} {{ RC rc; '+' '.join(e.ctype(ty)+' '+f+';' for f,ty in fields)+' };')
        for t,fields in RECORDS.items():
            out.append(f'static void drop_{t}(void *p) {{ {t} *x=p; '+''.join(f'unref(x->{f});' for f,ty in fields if ty in RECORDS)+' }')
            out.append(f'static {t} *new_{t}('+','.join(e.ctype(ty)+' '+f for f,ty in fields)+f') {{ {t} *x=allocate(sizeof(*x),drop_{t});'+''.join(f'x->{f} = '+(f'retain({f})' if ty in RECORDS else f)+';' for f,ty in fields)+'return x;}')
    return '\n'.join(out)+'\n'

def generate(check=False):
    changed=[]
    for bench,entry in BENCHES.items():
        names=deps(entry)
        for l in EXT:
            e=Emit(l); parts=[{'python':'#','js':'//','c':'//','ocaml':'(*','haskell':'--','scheme':';;','plan':';;'}[l]+' Generated by adapters/codegen/generate.py; edit kernels.py, then regenerate.'+(' *)' if l=='ocaml' else '')+'\n',declarations(l)]
            if l=='c':
                parts.insert(0,'// clang-format off\n')
                for n in names:
                    f=FUNCS[n];parts.append(e.ctype(f.returns.id)+' k_'+n+'('+','.join(e.ctype(a.annotation.id) for a in f.args.args)+');')
            funcs=[signed_emit(l,n) if l!='plan' and n in SIGNED_NAMES else e.function(n) for n in names]
            parts.append(('let rec '+'\nand '.join(funcs)+'\n') if l=='ocaml' else '\n'.join(funcs))
            if l=='js':parts.append('module.exports = { '+', '.join('k_'+n for n in names)+', Ints };\n')
            out='\n'.join(parts)
            path=ROOT/'workloads'/bench/l/('kernel.'+EXT[l]);path.parent.mkdir(parents=True,exist_ok=True)
            if not path.exists() or path.read_text()!=out:
                changed.append(str(path.relative_to(ROOT)))
                if not check:path.write_text(out)
    return changed

if __name__=='__main__':
    import sys
    changed=generate('--check' in sys.argv)
    if '--check' in sys.argv and changed:raise SystemExit('Stale generated files: '+', '.join(changed))
    print(f'{len(changed)} generated files changed')
