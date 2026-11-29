"""Typed, first-order source for the seven native-language ports.

This file is build-time input, never interpreted by a benchmark. The emitter
uses each language's normal functions, records, arithmetic and GC (C uses RC).
Tail-recursive iteration is emitted as loops only in C, JS and Python. Ackermann
is deliberately excluded from that transformation. See README for tradeoffs.
"""
# Record declarations are consumed by generate.py; annotations are the schema.
class Ints:
    value: int
    rest: Ints

class Tree:
    payload: int
    stamp: int
    left: Tree
    right: Tree

class Avl:
    key: int
    value: int
    height: int
    left: Avl
    right: Avl

class Roots:
    root: Avl
    rest: Roots

class Op:
    kind: int
    key: int
    value: int
    rest: Op

class Term:
    kind: int
    ident: int
    children: Terms

class Terms:
    term: Term
    rest: Terms

class Equation:
    left: Term
    right: Term
    rest: Equation

class Bindings:
    value: Term
    rest: Bindings

class Cases:
    equations: Equation
    variables: int
    rest: Cases

# Immutable scheduler records. Packet queues copy their spines, retaining data.
class Packet:
    identity: int
    kind: int
    datum: int
    data: Ints
    rest: Packet

class Task:
    identity: int
    priority: int
    pending: int
    waiting: int
    holding: int
    input: Packet
    work: Packet
    device: Packet
    control: int
    count: int
    destination: int

class Tasks:
    task: Task
    rest: Tasks

class Scheduler:
    tasks: Tasks
    current: int
    queued: int
    held: int

# Shared support. Nonnegative integers except explicit Mandelbrot sign encoding.
def reverse(xs: Ints, out: Ints) -> Ints:
    if empty(xs):
        return out
    return reverse(xs.rest, Ints(xs.value, out))

def nth(xs: Ints, i: int) -> int:
    if i == 0:
        return xs.value
    return nth(xs.rest, i - 1)

def range_list(n: int, out: Ints) -> Ints:
    if n == 0:
        return out
    return range_list(n - 1, Ints(n - 1, out))

# Ackermann.
def ack(m: int, n: int) -> int:
    if m == 0:
        return n + 1
    if n == 0:
        return ack(m - 1, 1)
    return ack(m - 1, ack(m, n - 1))

def ackermann(n: int, unused: Ints) -> Ints:
    return Ints(ack(3, n), nil(Ints))

# Binary trees. A runtime path stamp prevents immutable leaves becoming CAFs.
# Every tree node is material; null is only used for children of leaves.
def tree_make(depth: int, stamp: int) -> Tree:
    if depth == 0:
        return Tree(1, stamp, nil(Tree), nil(Tree))
    left = tree_make(depth - 1, stamp * 2)
    right = tree_make(depth - 1, stamp * 2 + 1)
    return Tree(0, stamp, left, right)

def tree_check(t: Tree) -> int:
    if empty(t.left):
        return t.payload
    return 1 + tree_check(t.left) + tree_check(t.right)

def tree_repeat(n: int, depth: int, total: int) -> int:
    if n == 0:
        return total
    t = tree_make(depth, 1)
    return tree_repeat(n - 1, depth, total + tree_check(t))

def tree_depths(d: int, maximum: int, out: Ints) -> Ints:
    if d > maximum:
        return reverse(out, nil(Ints))
    total = tree_repeat(power2(maximum - d + 4), d, 0)
    return tree_depths(d + 2, maximum, Ints(total, out))

def tree_finish(long_lived: Tree, maximum: int, stretch: int) -> Ints:
    sums = tree_depths(4, maximum, nil(Ints))
    retained = tree_check(long_lived)
    return Ints(stretch, Ints(retained, sums))

def stretch_check(depth: int) -> int:
    return tree_check(tree_make(depth, 1))

def binary_trees(n: int, unused: Ints) -> Ints:
    stretch = stretch_check(n + 1)
    long_lived = tree_make(n, 1)
    return tree_finish(long_lived, n, stretch)

# Mandelbrot: signed integers use zig-zag naturals in every language, so PLAN's
# natural arithmetic has the same algorithm. even=nonnegative; odd=negative.
def signed(n: int, negative: int) -> int:
    if negative == 0:
        return n * 2
    if n == 0:
        return 0
    return n * 2 - 1

def magnitude(x: int) -> int:
    return (x + x % 2) // 2

def sneg(x: int) -> int:
    return signed(magnitude(x), 1 - x % 2)

def sadd(a: int, b: int) -> int:
    aa = magnitude(a)
    bb = magnitude(b)
    if a % 2 == b % 2:
        return signed(aa + bb, a % 2)
    if aa >= bb:
        return signed(aa - bb, a % 2)
    return signed(bb - aa, b % 2)

def smul(a: int, b: int) -> int:
    return signed(magnitude(a) * magnitude(b), (a % 2 + b % 2) % 2)

def sfloor(a: int) -> int:
    if a % 2 == 0:
        return signed(magnitude(a) // 4096, 0)
    return signed((magnitude(a) + 4095) // 4096, 1)

def pixel(cx: int, cy: int, a: int, b: int, count: int) -> int:
    aa = magnitude(a) * magnitude(a)
    bb = magnitude(b) * magnitude(b)
    if count == 64 or aa + bb > 67108864:
        return count
    na = sadd(sfloor(sadd(signed(aa, 0), sneg(signed(bb, 0)))), cx)
    nb = sadd(sfloor(smul(signed(2, 0), smul(a, b))), cy)
    return pixel(cx, cy, na, nb, count + 1)

def mandel_loop(n: int, i: int, total: int) -> int:
    if i == n * n:
        return total
    cx = sadd(signed(12288 * (i % n) // n, 0), signed(8192, 1))
    cy = sadd(signed(8192 * (i // n) // n, 0), signed(4096, 1))
    return mandel_loop(n, i + 1, total + pixel(cx, cy, 0, 0, 0))

def mandelbrot(n: int, unused: Ints) -> Ints:
    return Ints(mandel_loop(n, 0, 0), nil(Ints))

# Higher-order pipeline. Iterative builders reverse once, uniformly, so Python
# and JS do not require a million native stack frames for ordinary list maps.
def f(x: int) -> int:
    return (3 * x + 1) % 65536

def g(x: int) -> int:
    return x + 7

def even(x: int) -> int:
    return boolint(x % 2 == 0)

def plus(a: int, b: int) -> int:
    return a + b

def map_go(fn: Fn1, xs: Ints, out: Ints) -> Ints:
    if empty(xs):
        return reverse(out, nil(Ints))
    return map_go(fn, xs.rest, Ints(fn(xs.value), out))

def map_list(fn: Fn1, xs: Ints) -> Ints:
    return map_go(fn, xs, nil(Ints))

def filter_go(fn: Fn1, xs: Ints, out: Ints) -> Ints:
    if empty(xs):
        return reverse(out, nil(Ints))
    if fn(xs.value) != 0:
        return filter_go(fn, xs.rest, Ints(xs.value, out))
    return filter_go(fn, xs.rest, out)

def filter_list(fn: Fn1, xs: Ints) -> Ints:
    return filter_go(fn, xs, nil(Ints))

def fold_list(fn: Fn2, xs: Ints, acc: int) -> int:
    if empty(xs):
        return acc
    return fold_list(fn, xs.rest, fn(acc, xs.value))

def pipeline(n: int, input: Ints) -> Ints:
    a = map_list(f, input)
    b = filter_list(even, a)
    c = map_list(g, b)
    return Ints(fold_list(plus, c, 0), nil(Ints))

# Immutable AVL map with deterministic successor deletion and rotations.
def height(t: Avl) -> int:
    if empty(t):
        return 0
    return t.height

def node(k: int, v: int, l: Avl, r: Avl) -> Avl:
    return Avl(k, v, 1 + maximum(height(l), height(r)), l, r)

def rotate_right(t: Avl) -> Avl:
    l = t.left
    return node(l.key, l.value, l.left, node(t.key, t.value, l.right, t.right))

def rotate_left(t: Avl) -> Avl:
    r = t.right
    return node(r.key, r.value, node(t.key, t.value, t.left, r.left), r.right)

def balance(t: Avl) -> Avl:
    if height(t.left) > height(t.right) + 1:
        if height(t.left.left) < height(t.left.right):
            return rotate_right(node(t.key, t.value, rotate_left(t.left), t.right))
        return rotate_right(t)
    if height(t.right) > height(t.left) + 1:
        if height(t.right.right) < height(t.right.left):
            return rotate_left(node(t.key, t.value, t.left, rotate_right(t.right)))
        return rotate_left(t)
    return t

def insert(t: Avl, k: int, v: int) -> Avl:
    if empty(t):
        return node(k, v, nil(Avl), nil(Avl))
    if k == t.key:
        return node(k, v, t.left, t.right)
    if k < t.key:
        return balance(node(t.key, t.value, insert(t.left, k, v), t.right))
    return balance(node(t.key, t.value, t.left, insert(t.right, k, v)))

def minimum_node(t: Avl) -> Avl:
    if empty(t.left):
        return t
    return minimum_node(t.left)

def delete(t: Avl, k: int) -> Avl:
    if empty(t):
        return t
    if k < t.key:
        return balance(node(t.key, t.value, delete(t.left, k), t.right))
    if k > t.key:
        return balance(node(t.key, t.value, t.left, delete(t.right, k)))
    if empty(t.left):
        return t.right
    if empty(t.right):
        return t.left
    s = minimum_node(t.right)
    return balance(node(s.key, s.value, t.left, delete(t.right, s.key)))

def lookup(t: Avl, k: int) -> int:
    if empty(t):
        return 0
    if k == t.key:
        return t.value
    if k < t.key:
        return lookup(t.left, k)
    return lookup(t.right, k)

def tree_count(t: Avl) -> int:
    if empty(t):
        return 0
    return tree_count(t.left) + 1 + tree_count(t.right)

def tree_sum(t: Avl) -> int:
    if empty(t):
        return 0
    return tree_sum(t.left) + t.key + t.value + tree_sum(t.right)

def root_nth(roots: Roots, i: int) -> Avl:
    if i == 0:
        return roots.root
    return root_nth(roots.rest, i - 1)

def samples(roots: Roots, count: int, i: int, out: Ints) -> Ints:
    take = minimum(count, 16)
    if i == take:
        return reverse(out, nil(Ints))
    if take == 1:
        return Ints(tree_sum(roots.root), nil(Ints))
    # roots are newest first; emit samples oldest first, including endpoints.
    index = count - 1 - i * (count - 1) // (take - 1)
    return samples(roots, count, i + 1, Ints(tree_sum(root_nth(roots, index)), out))

def avl_step(ops: Op, t: Avl, roots: Roots, done: int, total: int) -> Ints:
    if empty(ops):
        return Ints(total, Ints(tree_count(t), Ints(tree_sum(t), samples(roots, done // 256, 0, nil(Ints)))))
    updated = avl_apply(ops, t)
    total2 = total + (lookup(t, ops.key) if ops.kind >= 7 else 0)
    roots2 = Roots(updated, roots) if (done + 1) % 256 == 0 else roots
    return avl_step(ops.rest, updated, roots2, done + 1, total2)

def avl_apply(op: Op, t: Avl) -> Avl:
    if op.kind < 5:
        return insert(t, op.key, op.value)
    if op.kind < 7:
        return delete(t, op.key)
    return t


def operations(raw: Ints, k: int, out: Op) -> Op:
    if empty(raw):
        return out
    return operations(raw.rest.rest, k, Op(raw.value % 10, raw.rest.value % k, raw.value % 65536, out))

def reverse_ops(xs: Op, out: Op) -> Op:
    if empty(xs):
        return out
    return reverse_ops(xs.rest, Op(xs.kind, xs.key, xs.value, out))

def avl(n: int, raw: Ints) -> Ints:
    # Replaced in the generated driver by prepared operations, outside timer.
    return avl_step(reverse_ops(operations(raw, maximum(256, n // 4), nil(Op)), nil(Op)), nil(Avl), nil(Roots), 0, 0)

# Unification. The dense substitution table is a persistent linked table in
# all ports: index traversal/update O(id), at most 13 slots in these fixtures.
def binding_get(env: Bindings, i: int) -> Term:
    if i == 0:
        return env.value
    return binding_get(env.rest, i - 1)

def binding_set(env: Bindings, i: int, t: Term) -> Bindings:
    if i == 0:
        return Bindings(t, env.rest)
    return Bindings(env.value, binding_set(env.rest, i - 1, t))

def bindings(n: int) -> Bindings:
    if n == 0:
        return nil(Bindings)
    return Bindings(nil(Term), bindings(n - 1))

def deref(t: Term, env: Bindings) -> Term:
    if t.kind != 0:
        return t
    b = binding_get(env, t.ident)
    if empty(b):
        return t
    return deref(b, env)

def append_terms(a: Terms, b: Terms) -> Terms:
    if empty(a):
        return b
    return Terms(a.term, append_terms(a.rest, b))

def occurs_work(v: int, todo: Terms, env: Bindings) -> int:
    if empty(todo):
        return 0
    t = deref(todo.term, env)
    if t.kind == 0 and t.ident == v:
        return 1
    return occurs_work(v, append_terms(t.children, todo.rest), env)

def occurs(v: int, term: Term, env: Bindings) -> int:
    return occurs_work(v, Terms(term, nil(Terms)), env)

def arity(ts: Terms) -> int:
    if empty(ts):
        return 0
    return 1 + arity(ts.rest)

def push_pairs(a: Terms, b: Terms, eqs: Equation) -> Equation:
    if empty(a):
        return eqs
    return Equation(a.term, b.term, push_pairs(a.rest, b.rest, eqs))

def solve(eqs: Equation, env: Bindings) -> Bindings:
    if empty(eqs):
        return env
    a = deref(eqs.left, env)
    b = deref(eqs.right, env)
    if a.kind == 0 and b.kind == 0 and a.ident == b.ident:
        return solve(eqs.rest, env)
    if a.kind == 0:
        if occurs(a.ident, b, env) != 0:
            return nil(Bindings)
        return solve(eqs.rest, binding_set(env, a.ident, b))
    if b.kind == 0:
        if occurs(b.ident, a, env) != 0:
            return nil(Bindings)
        return solve(eqs.rest, binding_set(env, b.ident, a))
    if a.kind != b.kind or a.ident != b.ident:
        return nil(Bindings)
    if arity(a.children) != arity(b.children):
        return nil(Bindings)
    return solve(push_pairs(a.children, b.children, eqs.rest), env)

def digest_work(todo: Terms, env: Bindings, acc: int) -> int:
    if empty(todo):
        return acc
    t = deref(todo.term, env)
    tag = ((t.kind + 1) * 65537 + t.ident) * 17 + arity(t.children)
    return digest_work(append_terms(t.children, todo.rest), env, (acc * 257 + tag) % 1000000007)

def digest(term: Term, env: Bindings) -> int:
    return digest_work(Terms(term, nil(Terms)), env, 0)

def digest_vars(env: Bindings, n: int, i: int, acc: int) -> int:
    if i == n:
        return acc
    d = digest(Term(0, i, nil(Terms)), env)
    return digest_vars(env, n, i + 1, (acc * 257 + d) % 1000000007)

def unify_cases(cases: Cases, successes: int, failures: int, total: int) -> Ints:
    if empty(cases):
        return Ints(successes, Ints(failures, Ints(total, nil(Ints))))
    env = solve(cases.equations, bindings(cases.variables + 1))
    if empty(env):
        return unify_cases(cases.rest, successes, failures + 1, total)
    return unify_cases(cases.rest, successes + 1, failures, (total + digest_vars(env, cases.variables, 0, 0)) % 1000000007)

# Fixture templates: ground equality, repeated variable clash, variable chain,
# nested successful binding, symbol clash, occurs-check failure. Always >=1 var.
def nest(t: Term, symbol: int, depth: int) -> Term:
    if depth == 0:
        return t
    return nest(Term(2, symbol, Terms(t, nil(Terms))), symbol, depth - 1)

def chain(n: int, c: Term, out: Equation) -> Equation:
    if n == 0:
        return out
    if n == 1:
        return Equation(Term(0, 0, nil(Terms)), Term(0, 1, nil(Terms)), out)
    return chain(n - 1, c, Equation(Term(0, n - 1, nil(Terms)), Term(0, n, nil(Terms)), out))

def fixture(kind: int, constant: int, symbol: int, depth: int, rest: Cases) -> Cases:
    a = Term(1, constant, nil(Terms))
    b = Term(1, constant + 1, nil(Terms))
    x = Term(0, 0, nil(Terms))
    if kind == 0:
        ground = nest(a, symbol, depth)
        return Cases(Equation(ground, ground, nil(Equation)), 0, rest)
    if kind == 1:
        lhs = Term(2, symbol, Terms(x, Terms(x, nil(Terms))))
        rhs = Term(2, symbol, Terms(a, Terms(b, nil(Terms))))
        return Cases(Equation(lhs, rhs, nil(Equation)), 1, rest)
    if kind == 2:
        last = Equation(Term(0, depth, nil(Terms)), a, nil(Equation))
        return Cases(chain(depth, a, last), depth + 1, rest)
    if kind == 3:
        return Cases(Equation(nest(x, symbol, depth), nest(a, symbol, depth), nil(Equation)), 1, rest)
    if kind == 4:
        return Cases(Equation(nest(a, symbol, depth), nest(a, symbol + 1, depth), nil(Equation)), 0, rest)
    return Cases(Equation(x, nest(x, symbol, depth), nil(Equation)), 1, rest)

def make_cases(raw: Ints, out: Cases) -> Cases:
    if empty(raw):
        return out
    return make_cases(raw.rest.rest.rest.rest, fixture(raw.value, raw.rest.value, raw.rest.rest.value, raw.rest.rest.rest.value, out))

def unify(n: int, raw: Ints) -> Ints:
    return unify_cases(make_cases(raw, nil(Cases)), 0, 0, 0)

# Richards: direct port of AWFY Scheduler/TaskControlBlock state transitions.
# Task order is 5..0, idle count 10000, packet data width 4. Functional queues
# preserve the canonical FIFO order; dispatch stays a six-way task dispatch.
def task_at(ts: Tasks, i: int) -> Task:
    if i == 0:
        return ts.task
    return task_at(ts.rest, i - 1)

def task_put(ts: Tasks, i: int, t: Task) -> Tasks:
    if i == 0:
        return Tasks(t, ts.rest)
    return Tasks(ts.task, task_put(ts.rest, i - 1, t))

def put_task(s: Scheduler, t: Task) -> Scheduler:
    return replace(s, tasks=task_put(s.tasks, t.identity, t))

def append_packet(queue: Packet, p: Packet) -> Packet:
    if empty(queue):
        return replace(p, rest=nil(Packet))
    return replace(queue, rest=append_packet(queue.rest, p))

def hold_self(s: Scheduler) -> Scheduler:
    t = task_at(s.tasks, s.current)
    changed = put_task(s, replace(t, holding=1))
    return replace(changed, current=next_task(s.current), held=s.held + 1)

def next_task(i: int) -> int:
    if i == 0:
        return 6
    return i - 1

def mark_waiting(s: Scheduler) -> Scheduler:
    t = task_at(s.tasks, s.current)
    return put_task(s, replace(t, waiting=1))

def release(s: Scheduler, identity: int) -> Scheduler:
    t = task_at(s.tasks, identity)
    current = task_at(s.tasks, s.current)
    changed = put_task(s, replace(t, holding=0))
    if t.priority > current.priority:
        return replace(changed, current=identity)
    return changed

def queue_packet(s: Scheduler, packet: Packet) -> Scheduler:
    target = task_at(s.tasks, packet.identity)
    current = task_at(s.tasks, s.current)
    p = replace(packet, identity=s.current, rest=nil(Packet))
    changed = put_task(s, replace(target, pending=1, input=append_packet(target.input, p)))
    counted = replace(changed, queued=s.queued + 1)
    if empty(target.input) and target.priority > current.priority:
        return replace(counted, current=target.identity)
    return counted

def idle_task(s: Scheduler, t: Task) -> Scheduler:
    changed = put_task(s, replace(t, count=t.count - 1))
    if t.count == 1:
        return hold_self(changed)
    if t.control % 2 == 0:
        even_state = put_task(changed, replace(task_at(changed.tasks, t.identity), control=t.control // 2))
        return release(even_state, 4)
    odd_state = put_task(changed, replace(task_at(changed.tasks, t.identity), control=bitxor(t.control // 2, 53256)))
    return release(odd_state, 5)

def worker_task(s: Scheduler, t: Task, packet: Packet) -> Scheduler:
    if empty(packet):
        return mark_waiting(s)
    dest = 5 - t.destination
    data = Ints(65 + t.count % 26, Ints(65 + (t.count + 1) % 26, Ints(65 + (t.count + 2) % 26, Ints(65 + (t.count + 3) % 26, nil(Ints)))))
    changed = put_task(s, replace(t, destination=dest, count=(t.count + 4) % 26))
    return queue_packet(changed, replace(packet, identity=dest, datum=0, data=data))

def device_task(s: Scheduler, t: Task, packet: Packet) -> Scheduler:
    if empty(packet):
        if empty(t.work):
            return mark_waiting(s)
        return queue_packet(put_task(s, replace(t, work=nil(Packet))), t.work)
    return hold_self(put_task(s, replace(t, work=packet)))

def handler_input(t: Task, packet: Packet) -> Task:
    if empty(packet):
        return t
    if packet.kind == 1:
        return replace(t, work=append_packet(t.work, packet))
    return replace(t, device=append_packet(t.device, packet))

def handler_task(s: Scheduler, task: Task, packet: Packet) -> Scheduler:
    t = handler_input(task, packet)
    changed = put_task(s, t)
    if empty(t.work):
        return mark_waiting(changed)
    if t.work.datum >= 4:
        return queue_packet(put_task(changed, replace(t, work=t.work.rest)), t.work)
    if empty(t.device):
        return mark_waiting(changed)
    work = replace(t.work, datum=t.work.datum + 1)
    device = replace(t.device, datum=nth(t.work.data, t.work.datum))
    return queue_packet(put_task(changed, replace(t, work=work, device=t.device.rest)), device)

def dispatch(s: Scheduler, t: Task, packet: Packet) -> Scheduler:
    if t.identity == 0:
        return idle_task(s, t)
    if t.identity == 1:
        return worker_task(s, t, packet)
    if t.identity < 4:
        return handler_task(s, t, packet)
    return device_task(s, t, packet)

def run_task(s: Scheduler, t: Task) -> Scheduler:
    if t.pending != 0 and t.waiting != 0:
        input = t.input.rest
        changed = replace(t, input=input, waiting=0, pending=boolint(not empty(input)))
        return dispatch(put_task(s, changed), changed, t.input)
    return dispatch(s, t, nil(Packet))

def schedule(s: Scheduler) -> Scheduler:
    if s.current == 6:
        return s
    t = task_at(s.tasks, s.current)
    if t.holding != 0 or (t.pending == 0 and t.waiting != 0):
        return schedule(replace(s, current=next_task(s.current)))
    return schedule(run_task(s, t))

def packets(n: int, identity: int, kind: int) -> Packet:
    if n == 0:
        return nil(Packet)
    return Packet(identity, kind, 0, Ints(0, Ints(0, Ints(0, Ints(0, nil(Ints))))), packets(n - 1, identity, kind))

def initial_tasks() -> Tasks:
    a = Task(0, 0, 0, 0, 0, nil(Packet), nil(Packet), nil(Packet), 1, 10000, 0)
    b = Task(1, 1000, 1, 1, 0, packets(2, 1, 1), nil(Packet), nil(Packet), 0, 0, 2)
    c = Task(2, 2000, 1, 1, 0, packets(3, 4, 0), nil(Packet), nil(Packet), 0, 0, 0)
    d = Task(3, 3000, 1, 1, 0, packets(3, 5, 0), nil(Packet), nil(Packet), 0, 0, 0)
    e = Task(4, 4000, 0, 1, 0, nil(Packet), nil(Packet), nil(Packet), 0, 0, 0)
    ftask = Task(5, 5000, 0, 1, 0, nil(Packet), nil(Packet), nil(Packet), 0, 0, 0)
    return Tasks(a, Tasks(b, Tasks(c, Tasks(d, Tasks(e, Tasks(ftask, nil(Tasks)))))))

def richards_loop(n: int, queued: int, held: int) -> Ints:
    if n == 0:
        return Ints(queued, Ints(held, nil(Ints)))
    s = schedule(Scheduler(initial_tasks(), 5, 0, 0))
    return richards_loop(n - 1, queued + s.queued, held + s.held)

def richards(n: int, unused: Ints) -> Ints:
    counts = richards_loop(n, 0, 0)
    return Ints(n, counts)
