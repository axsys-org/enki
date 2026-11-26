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

The 16.7 ms / 60 Hz and 8.3 ms / 120 Hz goals are **not met**. The short
30-frame run after batching and bit-length float conversion achieved total
p95 36.907 ms, versus 173.823 ms before float conversion. The longer loaded
run is the more conservative reported baseline. Full primitive packing,
per-frame GPU allocation and synchronous readback dominate. Persistent arenas,
prepared primitive caching and asynchronous present are the next optimizations.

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
