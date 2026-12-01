#!/usr/bin/env python3
"""Lower the reference P6 passes to native C functions (no runtime parser/VM).

The small source subset is deliberately checked: unknown syntax or dependencies
fail generation. Lexical closures and lazy bindings preserve the reference's
sharing, demand order, and fresh-key supply. Make generates C in the build
directory, including in Nix builds. There is no runtime Reaver dependency.
"""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [ROOT / "tools/plangrm/bst.rvr", ROOT / "tools/plangrm/plangrm.rvr"]
OUTPUT = ROOT / "build/generated/plangrm_passes.inc"


class Row(list):
    pass


@dataclass
class String:
    text: str


@dataclass
class Pattern:
    name: str
    fields: list


def parse(text):
    toks = [(m.group(), m.start(), m.end()) for m in re.finditer(
        r';[^\n]*|"(?:\\.|[^"\\])*"|[()\[\]~]|[^\s()\[\]~;]+', text)
        if not m.group().startswith(';')]
    at = 0

    def one():
        nonlocal at
        token, start, end = toks[at]
        at += 1
        if token in ('(', '['):
            close = ')' if token == '(' else ']'
            out = [] if token == '(' else Row()
            while toks[at][0] != close:
                out.append(one())
            at += 1
            return out
        if token == '~':
            return ['stream', one()]
        if token.startswith('"'):
            return String(json.loads(token))
        if token.isdecimal():
            return int(token)
        if at < len(toks) and toks[at][0] == '[' and toks[at][1] == end:
            return Pattern(token, one())
        return token

    forms = []
    while at < len(toks):
        forms.append(one())
    return forms


TAGS = {
    'REF': ['key'], 'CNS': ['val'], 'FAST': ['val'], 'SLOW': ['fn'],
    'RECUR': ['tag'], 'ADD': ['tag'], 'LOCAL': ['key'],
    'STRICT': ['tag'], 'LAZY': ['tag'], 'ARG': ['key', 'strict'],
    'MK-PROC': ['args', 'free', 'code'], 'CLOSE': ['fn', 'args'],
    'DELAY': ['body'], 'RET': ['x'], 'CALL': ['key', 'op', 'args'],
    'FORCE': ['key', 'x'], 'PROC': ['key', 'body'],
    'LET': ['key', 'rhs'], 'REC': ['binds'], 'BR': ['x', 'arms'],
}
BUILTINS = {
    'Inc': 1, 'Dec': 1, 'Add': 2, 'Sub': 2, 'Mul': 2, 'Div': 2, 'Mod': 2,
    'Eq': 2, 'Ne': 2, 'Lt': 2, 'Le': 2, 'Gt': 2, 'Ge': 2, 'Cmp': 2,
    'cmp-total': 2, 'Equal': 2, 'Nil': 1, 'Truth': 1,
    'Sz': 1, 'Hd': 1, 'Ix': 2, 'Last': 1, 'Init': 1, 'Up': 3,
    'IsNat': 1, 'IsApp': 1, 'IsLaw': 1, 'IsPin': 1,
    'Unpin': 1, 'Arity': 1, 'Body': 1, 'Pin': 1,
    'map': 2, 'foldl': 3, 'foldr': 3, 'filter': 2, 'any': 2, 'all': 2,
    'cat': 1, 'weld': 2, 'Weld': 2, 'snoc': 2, 'cons': 2,
    'take': 2, 'drop': 2, 'rev': 1, 'gen': 2, 'sort': 2, 'uniq': 1,
    'stream': 1, 'lmap': 2, 'lfoldl': 3, 'lfoldr': 3,
    'lfilter': 2, 'lcatmap': 2, 'lcat': 1, 'lweld': 2, 'lcons': 2,
    'lzip': 2, 'llen': 1, 'lhas': 2, 'lall': 2, 'RowJet': 3,
    'find-idx': 2, 'fall': 2, 'max': 2, 'min': 2,
    'Memo': 2, 'Try': 2, 'error': 1,
}
# These bodies are implemented directly in plangrm_native.c. Keep their slots,
# but do not translate the reference bodies or pull in their private helpers.
NATIVE = {
    'bst-insert': ('n_bst_insert', 3), 'bst-search': ('n_bst_search', 2),
    'bst-has': ('n_bst_has', 2), 'bst-gut': ('n_bst_gut', 3),
    'bst-ups': ('n_bst_ups', 4), 'set-member': ('n_member', 2),
    'set-intersect': ('n_intersect', 2), 'set-null': ('n_set_null', 1),
    'freeVars': ('n_free_vars', 2), 'mkProc': ('n_mkproc', 2),
    'stmtKeys': ('n_stmt_keys', 1), 'nat-set': ('n_nat_set', 1),
    'computePureMoves': ('n_pure_moves', 1),
}


def ident(name):
    return re.sub(r'[^a-zA-Z0-9_]', '_', name)


class Generator:
    def __init__(self):
        self.defs = {}
        for source in SOURCES:
            for form in parse(source.read_text()):
                if isinstance(form, list) and form and form[0] == 'declare-cstr':
                    assert TAGS[form[1]] == [field[0] for field in form[3:]], form
                if isinstance(form, list) and form and form[0] == 'define':
                    name = form[1]
                    if isinstance(name, list):
                        self.defs[name[0]] = ['lambda', name[1:], *form[2:]]
                    elif isinstance(name, str):
                        self.defs[name] = form[2]
        # RowJet is the captured builtin, not the type constructor Row.
        self.defs.pop('RowJet')
        self.functions = []
        self.function_names = {}
        self.globals = {}
        self.pending = []

    def function(self, lines, call=False):
        # Share code, never closures or thunks: each call site still allocates
        # its own environment and lazy state. Children are emitted first, so
        # interning also folds identical subtrees and needs no forward decls.
        key = (call, tuple(lines))
        if key in self.function_names:
            return self.function_names[key]
        name = f'pg6_f{len(self.functions)}'
        self.function_names[key] = name
        if not call and len(lines) == 1 and lines[0].startswith('return '):
            self.functions.append(f'PG6_EXPR({name}, {lines[0][7:-1]})')
        else:
            macro = 'PG6_CALL' if call else 'PG6_EVAL'
            self.functions.append(f'{macro}({name},\n' + '\n'.join('  ' + x for x in lines) + '\n)')
        return name

    def binding(self, name, scopes):
        for depth, scope in enumerate(reversed(scopes)):
            if name in scope:
                return f'n_var(e, {depth}, {scope[name]})'
        if name in ('NIL', 'E'):
            return 'NI(0)'
        if name.startswith('$'):
            tag = name[1:]
            assert tag in TAGS, name
            arity = len(TAGS[tag])
            if tag in ('RECUR', 'ADD', 'STRICT', 'LAZY'):
                return f'n_constant(c, NT_{ident(tag)})'
            return f'n_ctor(c, NT_{ident(tag)}, {arity})'
        if name.startswith('_') and name[1:].isdigit():
            return f'n_picker(c, {int(name[1:])})'
        if '.' in name:
            tag, field = name.split('.')
            assert tag in TAGS and field in TAGS[tag], name
            return f'n_picker(c, {TAGS[tag].index(field)})'
        if name in self.defs:
            if name not in self.globals:
                self.globals[name] = len(self.globals)
                self.pending.append(name)
            return f'c->globals[{self.globals[name]}]'
        if name in BUILTINS:
            return f'n_builtin(c, NB_{ident(name)}, {BUILTINS[name]})'
        raise ValueError(f'unknown name {name}')

    def lazy(self, x, scopes):
        if isinstance(x, int):
            return f'NI(UINT64_C({x}))'
        if isinstance(x, String):
            return f'n_string(c, {json.dumps(x.text)}, {len(x.text.encode())})'
        if isinstance(x, str):
            return self.binding(x, scopes)
        return f'n_delay(c, {self.expr(x, scopes)}, e)'

    def pattern(self, p):
        if isinstance(p, Pattern):
            return [p.name] + [x for x in p.fields if x != '_']
        assert isinstance(p, str), p
        return [p] if p != '_' else []

    def bind_pattern(self, p, value, scope, lines):
        if isinstance(p, str):
            if p != '_':
                lines.append(f'e->slots[{scope[p]}] = {value};')
            return
        lines.append(f'e->slots[{scope[p.name]}] = {value};')
        for i, field in enumerate(p.fields):
            if field != '_':
                lines.append(f'e->slots[{scope[field]}] = n_pick(c, e->slots[{scope[p.name]}], {i});')

    def sequence(self, body, scopes):
        defs = body[:-1]
        assert all(isinstance(d, list) and d[0] == 'define' for d in defs), body
        if not defs:
            return self.expr(body[-1], scopes)
        names, entries = [], []
        for d in defs:
            p = d[1]
            if isinstance(p, list):
                entries.append((p[0], ['lambda', p[1:], *d[2:]]))
                names.append(p[0])
            else:
                entries.append((p, d[2]))
                names.extend(self.pattern(p))
        assert len(set(names)) == len(names), names
        scope = {n: i for i, n in enumerate(names)}
        sub = scopes + [scope]
        lines = [f'e = n_env(c, e, {len(names)});']
        for p, value in entries:
            self.bind_pattern(p, self.lazy(value, sub), scope, lines)
        lines.append(f'return {self.lazy(body[-1], sub)};')
        return self.function(lines)

    def expr(self, x, scopes):
        if isinstance(x, Row):
            args = ', '.join(self.lazy(v, scopes) for v in x)
            return self.function([f'return n_row(c, {len(x)}, (nv[]){{{args or "NI(0)"}}});'])
        if not isinstance(x, list):
            return self.function([f'return {self.lazy(x, scopes)};'])
        assert x, 'empty application'
        head = x[0]
        if head == 'begin':
            return self.sequence(x[1:], scopes)
        if head == 'lambda':
            names = [n for p in x[1] for n in self.pattern(p)]
            assert len(set(names)) == len(names), names
            scope = {n: i for i, n in enumerate(names)}
            lines = [f'e = n_env(c, e, {len(names)});']
            for i, p in enumerate(x[1]):
                self.bind_pattern(p, f'a[{i}]', scope, lines)
            body = self.sequence(x[2:], scopes + [scope])
            lines.append(f'return n_delay(c, {body}, e);')
            fn = self.function(lines, True)
            return self.function([f'return n_function(c, {fn}, e, {len(x[1])});'])
        if head == 'let1':
            return self.sequence([['define', x[1], x[2]], x[3]], scopes)
        if head == 'let':
            return self.sequence([['define', *p] for p in x[1]] + x[2:], scopes)
        if head in ('If', 'Ifz'):
            assert len(x) == 4
            return self.function([f'if ({"!" if head == "Ifz" else ""}n_truth(c, {self.lazy(x[1], scopes)}))',
                                  f'  return {self.lazy(x[2], scopes)};',
                                  f'return {self.lazy(x[3], scopes)};'])
        if head in ('and', 'or'):
            out = 1 if head == 'and' else 0
            for term in reversed(x[1:]):
                out = ['And' if head == 'and' else 'Or', term, out]
            return self.expr(out, scopes)
        if head in ('And', 'Or'):
            assert len(x) == 3
            return self.function([f'nv v = {self.lazy(x[1], scopes)};',
                                  f'if ({"!" if head == "And" else ""}n_truth(c, v)) return v;',
                                  f'return {self.lazy(x[2], scopes)};'])
        if head == 'cond':
            out = 0
            for p in reversed(x[1:]):
                out = p[1] if p[0] == 'else' else ['If', p[0], p[1], out]
            return self.expr(out, scopes)
        if head in ('Seq', 'Seq2', 'Seq3'):
            return self.function([f'(void)n_force(c, {self.lazy(v, scopes)});' for v in x[1:-1]] +
                                 [f'return {self.lazy(x[-1], scopes)};'])
        if head == 'Case3':
            return self.function([f'uint64_t k = n_uint(c, {self.lazy(x[1], scopes)});',
                                  f'if (k == 0) return {self.lazy(x[2], scopes)};',
                                  f'if (k == 1) return {self.lazy(x[3], scopes)};',
                                  f'return {self.lazy(x[4], scopes)};'])
        if head == '.':
            return self.expr(f'{x[1]}.{x[2]}', scopes)
        if head == '?':
            lines = [f'nv v = n_force(c, {self.lazy(x[2], scopes)});', 'switch (n_tag(c, v)) {']
            default = False
            for arm in x[3:]:
                tag = arm[0]
                if tag == '_':
                    lines.append('default: {')
                    default = True
                else:
                    assert tag in TAGS, tag
                    lines.append(f'case NT_{ident(tag)}: {{')
                if len(arm) == 3:
                    assert isinstance(arm[1], Row)
                    fields = arm[1]
                    scope = {n: i for i, n in enumerate(fields) if n != '_'}
                    lines.append(f'  e = n_env(c, e, {len(fields)});')
                    for i, field in enumerate(fields):
                        if field != '_':
                            lines.append(f'  e->slots[{scope[field]}] = n_ix(c, v, {i});')
                    lines.append(f'  return {self.lazy(arm[2], scopes + [scope])};')
                else:
                    assert len(arm) == 2, arm
                    lines.append(f'  return {self.lazy(arm[1], scopes)};')
                lines.append('}')
            if not default:
                lines.append('default: n_fail(c, PL_PLANGRM_INVALID);')
            lines.append('}')
            return self.function(lines)
        args = ', '.join(self.lazy(a, scopes) for a in x[1:])
        return self.function([f'return n_apply(c, {self.lazy(head, scopes)}, {len(x)-1}, (nv[]){{{args or "NI(0)"}}});'])

    def generate(self):
        for root in ('compileP6', 'compileP1', 'codegenLaw'):
            self.binding(root, [])
        initializers = []
        while self.pending:
            name = self.pending.pop(0)
            if name in NATIVE:
                fn, arity = NATIVE[name]
                definition = self.defs[name]
                assert definition[0] == 'lambda' and len(definition[1]) == arity, name
                continue
            fn = self.expr(self.defs[name], [])
            initializers.append(f'  c->globals[{self.globals[name]}] = n_delay(c, {fn}, NULL); /* {name} */')
        digest = hashlib.sha256(b''.join(p.read_bytes() for p in SOURCES)).hexdigest()
        return '\n'.join([
            '/* Generated by tools/plangrm/generate.py; do not edit. */',
            f'/* Reference SHA-256: {digest} */',
            '#ifndef PLANGRM_PASS_BODIES',
            f'#define NGLOBALS {len(self.globals)}',
            *[f'#define NG_{ident(name)} {idx}' for name, idx in self.globals.items()],
            'enum { ' + ', '.join(f'NT_{ident(t)} = {i+1}' for i,t in enumerate(TAGS)) + ' };',
            'enum { ' + ', '.join(f'NB_{ident(b)}' for b in sorted(BUILTINS)) + ' };',
            '#define PG6_NATIVE_GLOBALS(X) ' + ' '.join(
                f'X({idx}, {NATIVE[name][0]}, {NATIVE[name][1]})'
                for name, idx in self.globals.items() if name in NATIVE),
            '#else',
            '#define PG6_EVAL(name, ...) \\\n  static nv name(nc* c, ne* e) { (void)c; (void)e; __VA_ARGS__ }',
            '#define PG6_CALL(name, ...) \\\n  static nv name(nc* c, ne* e, const nv* a) { (void)c; (void)e; __VA_ARGS__ }',
            '#define PG6_EXPR(name, ...) PG6_EVAL(name, return __VA_ARGS__;)',
            *self.functions,
            'static void n_globals(nc* c) {', *initializers, '}',
            '#undef PG6_EXPR', '#undef PG6_CALL', '#undef PG6_EVAL',
            '#endif', ''])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=OUTPUT)
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    generated = Generator().generate()
    if args.check:
        if args.output.read_text() != generated:
            raise SystemExit(f'native PlanGrm passes are stale: {args.output}')
    else:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        temporary = args.output.with_suffix('.tmp')
        temporary.write_text(generated)
        temporary.replace(args.output)


if __name__ == '__main__':
    main()
