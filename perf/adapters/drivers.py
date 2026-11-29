"""Native entrypoint templates. Preparation/serialization stay outside timers."""
import json
import re
from .codegen.generate import BENCHES, RECORDS, deps


def expressions(bench, lang):
    entry=BENCHES[bench]
    if lang in ('python','js','c'):
        nil='None' if lang=='python' else 'null' if lang=='js' else 'NULL'
        setup={'pipeline':f'k_range_list(n, {nil})','avl':f'k_reverse_ops(k_operations(raw, '+('max' if lang=='python' else 'Math.max' if lang=='js' else 'imax')+f'(256, '+('n // 4' if lang=='python' else 'Math.floor(n / 4)' if lang=='js' else 'n / 4')+f'), {nil}), {nil})','unify':f'k_make_cases(raw, {nil})'}.get(bench,nil)
        call={'avl':f'k_avl_step(input, {nil}, {nil}, 0, 0)','unify':'k_unify_cases(input, 0, 0, 0)'}.get(bench,f'k_{entry}(n, input)')
        return setup,call
    nil=lambda t: 'Nil'+t if lang in ('ocaml','haskell') else '#f' if lang=='scheme' else '0'
    if lang in ('ocaml','haskell'):
        if lang=='ocaml':setup={'pipeline':'k_range_list n NilInts','avl':'k_reverse_ops (k_operations raw (max 256 (n / 4)) NilOp) NilOp','unify':'k_make_cases raw NilCases'}.get(bench,'NilInts')
        if lang=='haskell':setup={'pipeline':'k_range_list n NilInts','avl':'k_operations raw (max 256 (n `div` 4)) NilOp >>= \\xs -> k_reverse_ops xs NilOp','unify':'k_make_cases raw NilCases'}.get(bench,'pure NilInts')
        call={'avl':'k_avl_step input NilAvl NilRoots 0 0','unify':'k_unify_cases input 0 0 0'}.get(bench,f'k_{entry} n input')
        return setup,call
    setup={'pipeline':f'(k_range_list n {nil("Ints")})','avl':f'(k_reverse_ops (k_operations raw ({"max" if lang=="scheme" else "pmax"} 256 ({"div" if lang=="scheme" else "Div"} n 4)) {nil("Op")}) {nil("Op")})','unify':f'(k_make_cases raw {nil("Cases")})'}.get(bench,nil('Ints'))
    call={'avl':f'(k_avl_step input {nil("Avl")} {nil("Roots")} 0 0)','unify':'(k_unify_cases input 0 0 0)'}.get(bench,f'(k_{entry} n input)')
    return setup,call


def driver(bench,lang):
    setup,call=expressions(bench,lang)
    if lang=='python':return f'''
import json, time
from pathlib import Path
n, iterations, warmup = map(int, sys.argv[1:4])
raw = None
for word in reversed(Path(sys.argv[4]).read_text().split()): raw = Ints(int(word), raw)
input = {setup}
raw = None
samples, checksums = [], []
for _sample in range(warmup + iterations):
    start = time.perf_counter_ns()
    result = {call}
    elapsed = time.perf_counter_ns() - start
    values = []
    while result is not None:
        values.append(str(result.value)); result = result.rest
    checksums.append(','.join(values)); samples.append(elapsed)
print(json.dumps(dict(workload={bench!r}, size=sys.argv[5], iterations=iterations,
    checksum=checksums[-1], checksums=checksums, kernel_ns=samples)))
'''
    if lang=='js':return f'''
const fs = require('fs');
const [n, iterations, warmup] = process.argv.slice(2,5).map(Number);
let raw = null;
const words = fs.readFileSync(process.argv[5], 'utf8').trim().split(/\\s+/).filter(Boolean);
for (let i=words.length-1; i>=0; --i) raw = new Ints(Number(words[i]), raw);
const input = {setup}; raw = null;
const samples=[], checksums=[];
for(let sample=0; sample<warmup+iterations; ++sample) {{
    const start=process.hrtime.bigint();
    let result={call};
    const elapsed=Number(process.hrtime.bigint()-start);
    const values=[];
    while(result !== null) {{ values.push(String(result.value)); result=result.rest; }}
    samples.push(elapsed);checksums.push(values.join(','));
}}
console.log(JSON.stringify({{workload:{json.dumps(bench)},size:process.argv[6],iterations,
    checksum:checksums[checksums.length-1],checksums,kernel_ns:samples}}));
'''
    if lang=='c':
        timed_call=re.sub(r'\b(n|input)\b',lambda m:'sample_'+m.group(1),call)
        typ={'avl':'Op','unify':'Cases'}.get(bench,'Ints')
        # C's nested setup allocations need explicit ownership as well.
        if bench=='avl':setup='NULL';extra='Op *back=k_operations(raw,imax(256,n/4),NULL); input=k_reverse_ops(back,NULL); unref(back);drain();'
        else:extra=''
        return f'''
static int64_t now_ns(void) {{ struct timespec t; if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(71); return (int64_t)t.tv_sec*INT64_C(1000000000)+t.tv_nsec; }}
int main(int argc, char **argv) {{
 if(argc!=6) return 2;
 int64_t n=strtoll(argv[1],NULL,10); int iterations=atoi(argv[2]),warmup=atoi(argv[3]);
 FILE *f=fopen(argv[4],"r"); if(!f){{perror("fixture");return 2;}}
 size_t cap=1024,count=0; int64_t *words=malloc(cap*sizeof(*words)),word;
 if(!words) return 70;
 while(fscanf(f,"%"SCNd64,&word)==1) {{ if(count==cap) {{cap*=2;int64_t *p=realloc(words,cap*sizeof(*p));if(!p)return 70;words=p;}}words[count++]=word; }} fclose(f);
 Ints *raw=NULL;
 while(count) {{ Ints *p=new_Ints(words[--count],raw);unref(raw);drain();raw=p; }} free(words);
 {typ} *input={setup}; {extra} unref(raw);drain();
 int total=iterations+warmup;
 int64_t *times=calloc((size_t)total,sizeof(*times));
 char **checks=calloc((size_t)total,sizeof(*checks)); if(!times||!checks)return 70;
 for(int sample=0;sample<total;sample++) {{
  int64_t sample_n=n; {typ} *sample_input=input;
  int64_t start=now_ns();
  __asm__ volatile ("" : "+r" (sample_n), "+r" (sample_input) : : "memory");
  Ints *result={timed_call};
  __asm__ volatile ("" : : "g" (result) : "memory");
  times[sample]=now_ns()-start;
  checks[sample]=calloc(4096,1);if(!checks[sample])return 70;
  size_t offset=0;
  for(Ints *p=result;p;p=p->rest) offset+=(size_t)snprintf(checks[sample]+offset,4096-offset,"%s%"PRId64,p==result?"":",",p->value);
  unref(result);drain();
 }}
 printf("{{\\"workload\\":\\"{bench}\\",\\"size\\":\\"%s\\",\\"iterations\\":%d,\\"checksum\\":\\"%s\\",\\"checksums\\":[",argv[5],iterations,checks[total-1]);
 for(int i=0;i<total;i++)printf("%s\\"%s\\"",i?",":"",checks[i]);
 printf("],\\"kernel_ns\\":[");for(int i=0;i<total;i++)printf("%s%"PRId64,i?",":"",times[i]);puts("]}}");
 for(int i=0;i<total;i++)free(checks[i]);free(checks);free(times);unref(input);drain();
 if(live_nodes){{fprintf(stderr,"reference leak: %zu nodes\\n",live_nodes);return 72;}} return 0;
}}
'''
    if lang=='ocaml':return f'''
external now_ns : unit -> int = "perf_now"
let () =
 let n=int_of_string Sys.argv.(1) and iterations=int_of_string Sys.argv.(2) and warmup=int_of_string Sys.argv.(3) in
 let channel=open_in Sys.argv.(4) in
 let rec read acc = match input_line channel with s -> read (int_of_string s::acc) | exception End_of_file -> close_in channel; acc in
 let raw=List.fold_left (fun acc v -> MkInts(v,acc)) NilInts (read []) in
 let input={setup} in
 let samples=Array.make (iterations+warmup) 0 and checks=Array.make (iterations+warmup) "" in
 let rec values xs acc = match xs with NilInts -> String.concat "," (List.rev acc) | MkInts(v,rest) -> values rest (string_of_int v::acc) in
 for sample=0 to iterations+warmup-1 do
  let start=now_ns () in
  let result={call} in
  let elapsed=now_ns () - start in
  samples.(sample)<-elapsed; checks.(sample)<-values result []
 done;
 Printf.printf "{{\\"workload\\":\\"{bench}\\",\\"size\\":%S,\\"iterations\\":%d,\\"checksum\\":%S,\\"checksums\\":[%s],\\"kernel_ns\\":[%s]}}\\n"
 Sys.argv.(5) iterations checks.(Array.length checks-1)
 (String.concat "," (Array.to_list (Array.map (Printf.sprintf "%S") checks)))
 (String.concat "," (Array.to_list (Array.map string_of_int samples)))
'''
    if lang=='haskell':return f'''
readInts :: [Int64] -> IO Ints
readInts = go NilInts . reverse where
 go !acc [] = pure acc
 go !acc (x:xs) = evaluate (MkInts x acc) >>= \\r -> go r xs
values :: Ints -> [String]
values NilInts = []
values (MkInts v rest) = show v : values rest
main :: IO ()
main = do
 args <- getArgs
 let n=read (args!!0)::Int64; iterations=read (args!!1)::Int; warmup=read (args!!2)::Int
 text <- readFile (args!!3)
 raw <- readInts (map read (words text))
 input <- {setup}
 let loop 0 times checks = pure (reverse times, reverse checks)
     loop k times checks = do
       start <- getMonotonicTimeNSec
       result <- {call}
       end <- getMonotonicTimeNSec
       let checksum=intercalate "," (values result)
       evaluate (length checksum)
       loop (k-1) ((end-start):times) (checksum:checks)
 (times,checks) <- loop (iterations+warmup) [] []
 putStrLn ("{{\\"workload\\":\\"{bench}\\",\\"size\\":" ++ show (args!!4) ++ ",\\"iterations\\":" ++ show iterations ++ ",\\"checksum\\":" ++ show (last checks) ++ ",\\"checksums\\":" ++ show checks ++ ",\\"kernel_ns\\":" ++ show times ++ "}}")
'''
    if lang=='scheme':return f'''
(define args (cdr (command-line)))
(define n (string->number (list-ref args 0)))
(define iterations (string->number (list-ref args 1)))
(define warmup (string->number (list-ref args 2)))
(define raw (call-with-input-file (list-ref args 3)
 (lambda (p) (let loop ((out '())) (let ((x (read p)))
  (if (eof-object? x) (fold-left (lambda (a v) (vector v a)) #f out) (loop (cons x out))))))))
(define input {setup})
(set! raw #f)
(define (now-ns) (let ((t (current-time 'time-monotonic))) (+ (* (time-second t) 1000000000) (time-nanosecond t))))
(define (checksum result)
 (let loop ((xs result) (out "") (sep ""))
  (if (not xs) out (loop (vector-ref xs 1) (string-append out sep (number->string (vector-ref xs 0))) ","))))
(define results
 (let loop ((i 0) (times '()) (checks '()))
  (if (= i (+ iterations warmup)) (cons (reverse times) (reverse checks))
   (let* ((start (now-ns)) (result {call}) (elapsed (- (now-ns) start)))
    (loop (+ i 1) (cons elapsed times) (cons (checksum result) checks))))))
(define (json-array xs)
 (display "[") (let loop ((xs xs) (sep "")) (unless (null? xs) (display sep) (write (car xs)) (loop (cdr xs) ","))) (display "]"))
(display "{{\\"workload\\":\\"{bench}\\",\\"size\\":") (write (list-ref args 4))
(display ",\\"iterations\\":") (display iterations)
(display ",\\"checksum\\":") (write (car (reverse (cdr results))))
(display ",\\"checksums\\":") (json-array (cdr results))
(display ",\\"kernel_ns\\":") (json-array (car results)) (display "}}") (newline)
'''
    # All functions, including timing/serialization/setup helpers, are in the
    # explicit freeze root, and Save recursively interns reachable dependencies.
    names=['power2','pmax','pmin','pxor_go','pxor']+['mk_'+t for t in RECORDS]+['k_'+n for n in deps(BENCHES[bench])]+['decimal_go','decimal','values_text','read_words','reverse_raw','run_samples','one_sample','prepare_input','run_kernel']
    freeze='['+' '.join(names)+']'
    return f'''
(define (decimal_go n acc)
 (Ifz n acc (decimal_go (Div n 10) (Add (Add 48 (Mod n 10)) (Lsh acc 8)))))
(define (decimal n) (Ifz n "0" (decimal_go n 0)))
(define (values_text xs sep acc)
 (Ifz xs acc (values_text (_1 xs) "," (strcat [acc sep (decimal (_0 xs))]))))
(define (reverse_raw xs out) (Ifz xs out (reverse_raw (_1 xs) [(_0 xs) out])))
(define (read_words bytes offset end value out)
 (If (Eq offset end) (reverse_raw out 0)
  (begin (define ch (Load8 offset bytes))
   (If (Eq ch 10) (read_words bytes (Inc offset) end 0 [value out])
    (read_words bytes (Inc offset) end (Add (Mul value 10) (Sub ch 48)) out)))))
(define (prepare_input n raw) {setup})
(define (run_kernel n input) {call})
(define (one_sample n input nonce)
 (define t0 (Now nonce))
 (define result (Seq t0 (run_kernel n input)))
 (define t1 (DeepSeq result (Now nonce)))
 (Seq t1 (If (Lt t1 t0) (error "kernel-clock-regressed") [(Sub t1 t0) (values_text result "" "")])))
(define (run_samples n input count nonce times checks last)
 (Ifz count [times checks last]
  (begin
   (define sample (one_sample n input nonce))
   (DeepSeq sample
    (run_samples n input (Dec count) (Inc nonce)
     (strcat [times (Ifz nonce "" ",") (decimal (_0 sample))])
     (strcat [checks (Ifz nonce "" ",") 34 (_1 sample) 34]) (_1 sample))))))
(define (bench-main args)
 (define installed (Seq (Save compileP6) (Install compileP6)))
 (define frozen (Seq installed (Save (Pin {freeze}))))
 (Seq frozen
  (begin
   (define n (parse-nat (_0 args)))
   (define iterations (parse-nat (_1 args)))
   (define warmup (parse-nat (_2 args)))
   (define bytes (ReadFile (_3 args)))
   (define raw (Ifz bytes (error "fixture-read-failed") (read_words bytes 0 (Dec (Bytes bytes)) 0 0)))
   (define input (prepare_input n raw))
   (define result (DeepSeq input (run_samples n input (Add iterations warmup) 0 "" "" "")))
   (DeepSeq result
    (Print (strcat ["{{" 34 "workload" 34 ":" 34 "{bench}" 34 "," 34 "size" 34 ":" 34 (_4 args) 34
     "," 34 "iterations" 34 ":" (decimal iterations) "," 34 "checksum" 34 ":" 34 (_2 result) 34
     "," 34 "checksums" 34 ":[" (_1 result) "]," 34 "kernel_ns" 34 ":[" (_0 result) "]}}" 10]))))))
'''
