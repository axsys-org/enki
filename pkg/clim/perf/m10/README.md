# M10 native interaction measurements

Reference machine: Apple M5 Pro, 48 GiB RAM, macOS 26.3 (25D2125), Metal,
release SLJIT runtime. Development-host measurements, not hardware guarantees.
The test performs 30 paint switches and 60 hover moves; presentation uses the
actual native Retina window with GPU readback forbidden.

| Host phase | Median ms | p95 ms |
|---|---:|---:|
| UI preparation | 12.635 | 39.372 |
| Hover event | 13.271 | 28.383 |
| Theme-switch event | 25.794 | 41.340 |
| GPU packet preparation | 0.838 | 15.690 |
| Packing and upload | 3.491 | 19.077 |
| Submit and completion wait | 5.129 | 7.674 |
| Complete render/present call | 12.874 | 31.949 |

Event/preparation timing and render timing are separate phases. Their medians
must not be presented as a measured end-to-end latency. Submit/wait is host wall
time, **not GPU execution time**. No-gfx currently exposes neither GPU timestamps
nor input-to-photon measurements. The provisional 16.7 ms frame budget is not met.

Steady paint changes perform zero layout and zero shaping. The fixture retains
64 component records, uses one instanced draw per frame (808 instances), creates
only the two startup PSOs, and grows the mutable packing buffer once. A GPU heap
allocation still occurs per rendered frame and is released after the fence.
Full repaint remains; this implementation does not claim partial GPU damage
rendering. Native packing/upload and retained component paint avoid the earlier
per-byte PLAN construction and unrelated remeasurement.

Peak process RSS was 1225.28 MiB, including compiler/JIT, code cache, PLAN heaps
and font state. This is not a steady GPU-memory figure. CPU heap allocation counts
were not instrumented. See raw `profile.csv`, `counters.csv`, `memory.csv` and
`summary.json` for complete measurements.

The independent shader soak compiles a real new material, checks a real compiler
failure, and runs 100 preview/activation cycles: two compiler builds (one success,
one intentional failure), 100 cache hits, one binary cache entry, three retained
metallibs, and zero live native resources at exit. These are different processes
from the interaction benchmark.

Reproduce with `ui-performance --gpu --profile --measure-memory
--forbid-readback`, then `tools/ui-report.py SESSION --machine DESCRIPTION`.
