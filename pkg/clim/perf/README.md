# Redisplay reference measurements

Reference: Apple M5 Pro, 48 GiB RAM, macOS 26.3 (25D2125), Metal,
256×256 offscreen RGBA8, logical scale 1, pinned DejaVu Sans 2.37,
release SLJIT Wisp. The machine had concurrent compilation and other workloads;
these are observed engineering baselines, not isolated hardware guarantees.

Run `run.py --gpu --measure-memory --timeout 600 redisplay-gpu` with the
adjacent Reaver checkout and the release SLJIT Wisp. Raw 1,200-frame timings and
250 ms resident-memory samples are checked in here. Each update changes one
of 13 realized rows representing a 100k-row provider, then varies ordering,
transform, clipping or child deletion. Every image and 16 hit probes per frame
are compared to a freshly shaped full rebuild. Native object/heap/fence counts
return to their warm baseline after every pair of renders and to zero at close.

| Phase | warm p50 ms | p95 ms | p99 ms |
| --- | ---: | ---: | ---: |
| changed-row preparation/shaping | 3.636 | 5.191 | 24.812 |
| record diff | 0.203 | 0.376 | 0.534 |
| full render/upload/submit/wait/readback | 46.244 | 62.586 | 71.586 |
| measured update total | 50.571 | 67.404 | 76.947 |

Cold first render: 127.636 ms, after initial row preparation; it includes lazy
pipeline/device realization. Reference rebuild/comparison is outside each timed
update. Native upload, submission and GPU wait/readback are currently aggregated,
so the render column is not a CPU-only metric. Input/domain/hit-index timings
and PLAN allocation counts are not instrumented separately yet. Do not infer
an 8 ms CPU p95 result from these measurements.

These reference measurements predate direct window rendering. In this run,
the 16.7 ms / 60 Hz and 8.3 ms / 120 Hz goals were **not met**. The short
30-frame run after batching and bit-length float conversion achieved total
p95 36.907 ms, versus 173.823 ms before float conversion. The longer loaded
run is the more conservative reported baseline. Full primitive packing,
per-frame GPU allocation and synchronous readback dominate. Persistent arenas,
prepared primitive caching and asynchronous present were the next candidates
identified by this reference run; the live-path changes below supersede that list.

## Live workbench interaction profiling

Run the same finite interaction replay before and after a change:

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 1200 --gpu --forbid-readback --profile workbench-perf
python3 pkg/clim/tools/profile.py /tmp/enki-clim-SESSION/profile.csv
```

`--profile` enables instrumentation only in the isolated source copy. Normal
interactive runs do not make timing calls or print samples. `profile.csv` records
nanoseconds in chronological order; the summarizer also accepts a running
`test.log`. Native clocks, their service overhead, and any scheduling/GC pauses
are included. Samples are nested: do not add `prepare.*` to `event.*`, or
`gpu.*` to `frame`.

The workload uses a 960×560 logical native window, release SLJIT Wisp, and Metal.
It repeats edit/undo, caret motion, palette focus and dismissal six times, opens
the presenter source, scrolls down/up six times, then navigates back. F2 uses
the editor replacement path; this is not an OS IME benchmark. Event timings
include model/layout preparation; frame timings cover drawing preparation,
packing, upload, submission and the completion fence. They exclude input queue
wait and do not measure physical input-to-display latency. Cold initialization
is reported separately. The machine also ran other compilation workloads;
small six/twelve-sample event percentiles are observations, not guarantees.

The baseline exposed repeated paragraph/label shaping, packing clipped text,
and repeatedly copying growing byte buffers. The live path now retains only
the current paragraphs, labels, immutable pane preparation and packed blocks.
Text/width and presenter inputs invalidate layout; matrix, clip, paint, glyph
bytes and drawable dimensions invalidate rendering. Opacity handles are never
cached. Byte trees flatten uploads once, and line fitting measures advances
before encoding the selected line's outlines.

Raw samples are `workbench-before.csv` and `workbench-after.csv`. Both have 51
presented frames; native focus/modifier events are also recorded. Named replay
actions below exclude those incidental events.

| Phase | before p50 ms | after p50 ms | before p95 ms | after p95 ms |
| --- | ---: | ---: | ---: | ---: |
| edit insertion (F2) | 23.465 | 3.987 | 39.593 | 6.168 |
| undo | 22.236 | 2.857 | 26.015 | 3.264 |
| caret right | 22.373 | 1.385 | 41.323 | 2.059 |
| source-document scroll | 536.580 | 0.762 | 574.560 | 1.311 |
| drawing preparation | 6.140 | 1.527 | 75.241 | 24.791 |
| packing/upload | 46.966 | 15.394 | 3116.274 | 52.796 |
| complete presented frame | 55.047 | 18.880 | 3174.169 | 81.153 |

This removes the multi-second scroll stall, but does **not** establish a 60 Hz
or 120 Hz budget. Source-heavy redraws still spend time transforming/packing
changed visible glyphs and allocating/uploading GPU arenas. The submission wait
is small (after p95 2.372 ms). Cold initialization was 71.4 / 72.7 seconds before
/ after, dominated by Foil compilation, and first opening the source document
remained about 0.48 seconds. Neither is claimed as fixed by retained layout.

Validation: buffer/slice tests; differential line-width tests across bidi and
fallback runs; cached-versus-fresh pixels under transforms, clips, paint,
opacity and drawable-size changes; culling versus uncullable GPU clipping;
exact 1×/2× goldens; no-readback interaction replay; focus/resize/reopen cleanup;
and full workbench editing, saving, inspection and registry acceptance. Final
paragraph and workbench captures match the pre-change pixels exactly.

The 170-second soak settled at 557.3 MiB mean resident memory in the third
quarter and 558.9 MiB in the final quarter (max 564.5 / 565.7 MiB). This includes
the compiler snapshot and Wisp's two 256 MiB semispaces. Forcing each immutable
session snapshot fixed historical lazy-field retention found by the first soak.
The retained-cache test also performs 1,000 updates within a 1,000-byte accounted
budget / 10 entries. Accounted cache bytes are caller estimates, not measured
allocator bytes.

`redisplay` separately proves a row-only update visits at most 14 record nodes,
realizes at most 13 rows, and an offscreen extent update causes no drawing diff.
The GPU test shapes one changed row; the full reference intentionally shapes
all 13 visible rows, never 100k hidden rows. Metadata changes conservatively
invalidate the root. `Equal` uses the runtime pointer fast path for shared
records; a separate RefEq primop is not implemented. Visit counters count
record-walk calls, not internal equality comparisons.

## Scoped transforms

The push/pop transform implementation separates each drawing run's ancestor
transform and clips from its cached local primitive blocks. Local blocks survive
scrolling, drawable scale changes and temporary invisibility. The shader composes
the run transform with each glyph's local matrix. Draw order, affine clipping
and isolated opacity remain unchanged. Workbench placement uses the public
`push-transform` / `pop-transform` / `from-commands` interface.

The baseline below is revision `a9b4655`. Both native replays used a 960×560
logical / 1920×1120 drawable window, release SLJIT, readback forbidden, and the
same trace extended from six to twenty repetitions (163 presented frames).
To repeat, copy the test to a temporary runner checkout and replace both
`(repeat 6` occurrences in `tests/workbench-perf.rvr` with `(repeat 20`, then
use the profiling command above. Keep the shader and source copies matched.

Raw chronological samples: `workbench-transform-before.csv` and
`workbench-transform-after.csv`. The companion `workbench-transform-frames.csv`
labels frames by replay tick/action. There are 40 scroll frames and 20 frames
per repeated keyboard action. Incidental native events can change the total
number of non-frame samples. These remain single-run observations on a shared
machine, not physical input-to-photon measurements or a 60 Hz guarantee.

| Frame action | before median ms | after median ms | before p95 ms | after p95 ms |
| --- | ---: | ---: | ---: | ---: |
| source scroll | 73.27 | 25.36 | 88.93 | 43.06 |
| insert | 18.36 | 7.38 | 21.51 | 13.31 |
| undo | 17.39 | 6.42 | 35.53 | 7.88 |
| caret right | 5.82 | 5.19 | 6.40 | 6.28 |
| caret left | 5.87 | 5.19 | 6.21 | 20.23 |
| open palette | 26.08 | 13.32 | 42.86 | 20.04 |
| close palette | 18.44 | 6.40 | 37.00 | 7.44 |
| all frames | 18.78 | 7.38 | 86.30 | 39.17 |

Mean scroll frame time fell from 74.58 to 28.56 ms. Mean packing/upload fell
from 45.25 to 6.96 ms; preparation fell from 27.09 to 19.50 ms. First-time local
block encoding now happens within `gpu.prepare`, so phase labels alone are not
an apples-to-apples comparison for cold or content-changing frames. Complete
frame times have the same boundary. The scroll comparison includes first visits
to newly visible runs. Occasional allocation/scheduling pauses remain, including
the caret-left tail shown above; they were not removed from the samples.

Remaining work includes CPU tree traversal, visibility and run-scope updates,
plus assembling, allocating and uploading a complete frame arena. This is not
persistent GPU geometry. Cold initialization (66.3 s in this after run) and
first source opening (464 ms of event handling before rendering) remain separate
startup/layout costs. They are not claimed as transform-interface improvements.

Validation covers command stack balance/restoration; nested transforms,
reflection, shear and singular scopes; clips inside/outside transforms;
images and isolated layers; exact reference pixels at 1×/1.5×/2×; cached
versus fresh redraws across content/paint/size changes; and encoding reuse
while moving out of and back into the viewport. The reuse test deliberately
passes an invalid native encoding context after the first frame, proving that
scope-only changes do not re-encode paths. Native object counts return to zero.
The no-readback replay, focus/resize/reopen lifecycle test and full workbench
editing/saving/inspection/registry acceptance also passed. The 1× and 2×
playground golden captures have zero differing channel values.


## Mutable byte-buffer uploads

Measured on 2026-11-27 with the same release SLJIT/Metal workbench interaction
replay described above. `bytebuffer-before.csv` is the current pre-buffer
baseline; `bytebuffer-after-initial.csv` and `bytebuffer-after.csv` are two
successful buffer runs. Each presented 39 frames. The table excludes the first
frame from each phase (38 warm samples), using nearest-rank percentiles.
The confirming run adds work counters in `bytebuffer-counters.csv`.

| Phase | before p50 ms | after p50 ms | before p95 ms | after p95 ms |
| --- | ---: | ---: | ---: | ---: |
| drawing preparation | 1.938 | 1.193 | 26.164 | 11.488 |
| packing, GPU allocation and upload | 5.121 | 1.543 | 9.445 | 3.366 |
| complete rendered/presented frame | 9.232 | 4.851 | 33.687 | 18.409 |
| submission and fence | 1.199 | 1.331 | 3.518 | 2.626 |

Median packing/upload fell about 70%; median frame time fell about 47%.
The first buffer run independently measured 1.542 ms warm median pack/upload
and 4.661 ms warm median frame time. Allocation tails varied between runs;
these desktop measurements do not establish a hard frame-time guarantee.
The confirming warm p95 remains above a 16.7 ms frame budget.

New subphase timings separate native frame assembly (0.700 ms median), GPU
heap allocation (0.133 ms), and direct buffer upload (0.161 ms). These nested
samples include evaluator/owner dispatch and scheduling, so their medians do
not sum to the parent median. Exact rational-to-f32 conversion now runs inside
native BufferPack while preparing immutable cached records; it remains part
of drawing preparation rather than a separately sampled scalar-conversion
phase. Layout/source compilation, GPU submission and input queue latency are
not accelerated by CPU buffers. The replay measures software frame completion,
not physical input-to-display latency.

The confirming 39-frame trace uploaded 34,498,688 bytes and copied 34,372,928
cached payload bytes into the CPU buffer. Frame assembly made 16,567 buffer
calls (388–791 per frame, excluding profiling queries and cache preparation).
CPU frame storage grew only twice, including its initial allocation; there was
one later growth for the larger source view. The renderer still allocated one
GPU heap per frame (39 total). Thus this change removes the frame-sized PLAN
bar, bridge payload serialization and decoded upload vector, but retains the
cached-bar-to-CPU-buffer copy and one CPU-buffer-to-GPU-allocation copy. It is
not zero-copy rendering or a persistent GPU arena.

Cold application initialization stayed approximately 64 seconds in both runs.
First rendered frames were 96.308 ms before and 58.983 ms in the confirming
run; startup/compiler latency is outside the warm-frame improvement.

Validation: CPU buffers passed release and UBSan/GC-stress tests with graphics
disabled; hardware tests cover direct uploads, source immutability and failed
relocation atomicity. `bytebuffer` compares native packing against the existing
PLAN float encoder and checks read-after-write through Memo. `render` and
`direct-render` cover clipping, opacity, cache reuse and Retina rendering.
`playground` matched the checked-in 1× and 2× goldens exactly (zero channel
error). `workbench-perf` passed with GPU readback forbidden.
