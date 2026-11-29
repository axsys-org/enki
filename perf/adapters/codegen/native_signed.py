"""Signed host arithmetic. Only PLAN needs zig-zag naturals."""
NAMES={'signed','magnitude','sneg','sadd','smul','sfloor'}
def emit(lang,name):
    args={'signed':['n','negative'],'magnitude':['x'],'sneg':['x'],'sadd':['a','b'],'smul':['a','b'],'sfloor':['a']}[name]
    if lang=='python':
        body={'signed':'n if negative == 0 else -n','magnitude':'abs(x)','sneg':'-x','sadd':'a+b','smul':'a*b','sfloor':'a//4096'}[name]
        return f'def k_{name}('+','.join(args)+'): return '+body+'\n'
    if lang=='js':
        body={'signed':'negative===0 ? n : -n','magnitude':'Math.abs(x)','sneg':'-x','sadd':'a+b','smul':'a*b','sfloor':'Math.floor(a/4096)'}[name]
        return f'function k_{name}('+','.join(args)+'){return '+body+';}\n'
    if lang=='c':
        body={'signed':'negative==0 ? n : -n','magnitude':'x>=0 ? x : -x','sneg':'-x','sadd':'a+b','smul':'a*b','sfloor':'a>=0 ? a/4096 : -((-a+4095)/4096)'}[name]
        return f'int64_t k_{name}('+','.join('int64_t '+a for a in args)+'){return '+body+';}\n'
    if lang=='ocaml':
        body={'signed':'if negative=0 then n else -n','magnitude':'abs x','sneg':'-x','sadd':'a+b','smul':'a*b','sfloor':'if a>=0 then a/4096 else -((-a+4095)/4096)'}[name]
        return f'k_{name} '+' '.join(args)+' = '+body
    if lang=='haskell':
        body={'signed':'if negative==0 then n else -n','magnitude':'abs x','sneg':'-x','sadd':'a+b','smul':'a*b','sfloor':'a `div` 4096'}[name]
        return f'k_{name} :: '+ ' -> '.join(['Int64']*len(args)+['IO Int64'])+f'\nk_{name} '+' '.join(args)+' = evaluate ('+body+')\n'
    if lang=='scheme':
        body={'signed':'(if (= negative 0) n (- n))','magnitude':'(abs x)','sneg':'(- x)','sadd':'(+ a b)','smul':'(* a b)','sfloor':'(div a 4096)'}[name]
        return f'(define (k_{name} '+' '.join(args)+') '+body+')\n'
