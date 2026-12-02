# Richards attribution

The Richards state-machine functions in `../../adapters/codegen/kernels.py`
(`task_at` through `richards`) and their generated C, OCaml, Haskell, Scheme,
JavaScript, Python and PLAN translations are adaptations of Are We Fast Yet?'s
Richards scheduler at revision `f35aed0a61171594804a44efe9d75f1f35360700`:

https://github.com/smarr/are-we-fast-yet/blob/f35aed0a61171594804a44efe9d75f1f35360700/benchmarks/Python/richards.py

Upstream credits its SOM/Smalltalk lineage to Mario Wolczko and retains a
CC BY-NC-SA 1.0 notice. The original source header and upstream license document
are preserved verbatim in `upstream/`. These adapted portions carry the same
CC BY-NC-SA 1.0 notice; the surrounding repository's MIT license does not replace
those terms. Changes: immutable records and queues, explicit six-way dispatch,
count-valued outputs, independent repetitions and a portable timing driver.
