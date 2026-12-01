"""Independent reference checks and version-1, newline-delimited fixtures."""
from pathlib import Path
import hashlib

SEED = 0x12345678
MOD = 1000000007

def words():
    x=SEED
    while True:
        x=(x ^ (x<<13)) & 0xffffffff
        x=(x ^ (x>>17)) & 0xffffffff
        x=(x ^ (x<<5)) & 0xffffffff
        yield x

def fixture_words(bench,n):
    rng=words()
    if bench=='avl':
        for _ in range(2*n):yield next(rng)
    elif bench=='unify':
        for i in range(n):
            yield i%6
            yield next(rng)%1024
            yield next(rng)%128
            yield 2+next(rng)%11

def ensure_fixture(directory,bench,n):
    path=Path(directory)/f'v1-{bench}-{n}.txt'
    data=''.join(f'{x}\n' for x in fixture_words(bench,n)).encode()
    path.parent.mkdir(parents=True,exist_ok=True)
    if not path.exists() or path.read_bytes()!=data:path.write_bytes(data)
    return path,hashlib.sha256(data).hexdigest()

# Terms use (tag,id,tuple(children)); an array environment is intentionally
# independent of the linked-table implementation in the measured kernels.
def var(i):return (0,i,())
def const(i):return (1,i,())
def app(s,*children):return (2,s,children)
def nest(t,s,d):
    for _ in range(d):t=app(s,t)
    return t

def make_case(kind,c,s,d):
    a,b,x=const(c),const(c+1),var(0)
    if kind==0:
        t=nest(a,s,d);return [(t,t)],0
    if kind==1:return [(app(s,x,x),app(s,a,b))],1
    if kind==2:return [(var(i),var(i+1)) for i in range(d)]+[(var(d),a)],d+1
    if kind==3:return [(nest(x,s,d),nest(a,s,d))],1
    if kind==4:return [(nest(a,s,d),nest(a,s+1,d))],0
    return [(x,nest(x,s,d))],1

def deref(t,env):
    while t[0]==0 and env[t[1]] is not None:t=env[t[1]]
    return t

def unify(equations,variables):
    env=[None]*variables;stack=list(reversed(equations))
    while stack:
        a,b=(deref(t,env) for t in stack.pop())
        if a[0]==b[0]==0 and a[1]==b[1]:continue
        if a[0]==0 or b[0]==0:
            v,t=(a[1],b) if a[0]==0 else (b[1],a)
            todo=[t]
            while todo:
                child=deref(todo.pop(),env)
                if child[0]==0 and child[1]==v:return None
                todo.extend(child[2])
            env[v]=t
        elif a[:2]!=b[:2] or len(a[2])!=len(b[2]):return None
        else:stack.extend(reversed(list(zip(a[2],b[2]))))
    return env

def digest(t,env):
    todo=[t];acc=0
    while todo:
        tag,ident,children=deref(todo.pop(),env)
        acc=(acc*257+((tag+1)*65537+ident)*17+len(children))%MOD
        todo.extend(reversed(children))
    return acc

def expected(bench,n):
    if bench=='ackermann':return str({5:253,7:1021,9:4093}[n])
    if bench=='binary-trees':return ','.join(map(str,[2**(n+2)-1,2**(n+1)-1]+[2**(n-d+4)*(2**(d+1)-1) for d in range(4,n+1,2)]))
    if bench=='pipeline':return str(sum(y+7 for x in range(n) if (y:=(3*x+1)%65536)%2==0))
    if bench=='richards':return f'{n},{23246*n},{9297*n}'
    if bench=='mandelbrot':
        total=0
        for y in range(n):
            for x in range(n):
                cx=-8192+12288*x//n;cy=-4096+8192*y//n;a=b=i=0
                while a*a+b*b<=67108864 and i<64:
                    a,b=(a*a-b*b)//4096+cx,(2*a*b)//4096+cy;i+=1
                total+=i
        return str(total)
    if bench=='avl':
        count=n//256;take=min(count,16)
        selected={i*(count-1)//(take-1) if take>1 else 0 for i in range(take)}
        data={};history=[];lookup=0;rng=words();k=max(256,n//4)
        for i in range(n):
            r,s=next(rng),next(rng);op,key=r%10,s%k
            if op<5:data[key]=r%65536
            elif op<7:data.pop(key,None)
            else:lookup+=data.get(key,0)
            if (i+1)%256==0 and (i+1)//256-1 in selected:history.append(sum(k+v for k,v in data.items()))
        return ','.join(map(str,[lookup,len(data),sum(k+v for k,v in data.items()),*history]))
    if bench=='unify':
        raw=iter(fixture_words(bench,n));success=fail=total=0
        for kind in raw:
            eqs,nvars=make_case(kind,next(raw),next(raw),next(raw));env=unify(eqs,nvars)
            if env is None:fail+=1
            else:
                success+=1;d=0
                for i in range(nvars):d=(d*257+digest(var(i),env))%MOD
                total=(total+d)%MOD
        return f'{success},{fail},{total}'
    raise ValueError(bench)
