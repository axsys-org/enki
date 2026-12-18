# Mutable byte buffers through PLAN primops

Status: implemented. CPU operations live in `src/bytebuffer.c`, with
declarations in `include/plan/bytebuffer.h` and Reaver wrappers in the adjacent
Reaver checkout's `src/reaver/bytebuffer.rvr`. Graphics uploads are implemented
by the PLAN adapter and no-gfx bridge. CLIM uses both paths for rendering.

Provide reusable, mutable CPU byte storage behind an opaque `ByteBuffer`
wormhole. Pack numeric rows in native code and upload directly from that
storage. Keep immutable bars as the explicit interchange/snapshot format.

The first consumer is CLIM's renderer, but the CPU API belongs to PLAN and
works with `NOGFX=0`. Graphics integration extends the
[no-gfx contract](../nogfx/TARGET_SPEC.md).

## What this removes

Without mutable byte buffers, a renderer implements `store32`, rational-to-f32
conversion and byte concatenation in PLAN to assemble a frame bar.
`pkg/plan/src/nogfx.c` serializes that bar into the bridge protocol;
`pkg/nogfx/src/bridge.cpp` decodes it into a byte vector, patches relocations,
then copies it to CPU-visible GPU memory.

The implemented path is:

```text
PLAN numeric rows / cached bars
    -> BufferPack / BufferWriteBar -> reusable native CPU buffer
    -> GfxUploadBufferRelocated -> CPU-visible GPU allocation -> draw
```

This removes the frame-sized PLAN natural, its bridge serialization and
decoded upload vector. It retains one CPU-to-GPU-allocation copy. Creating
numeric rows, normalizing arguments, converting rationals, copying cached
bars, GPU allocation, submission and drawing still cost time. Reusing GPU
allocations is a separate renderer change. This API promises no particular
frame time before measurement.

## Calling convention and effects

All names are op-set 83 operations, invoked as `(#pin 83) (name handles data)`.
Each has exactly two arguments and the established reply shape:

```text
Name(handles, data) -> [0, result_data, result_handles]
                   | [1, ["buffer", code, diagnostic_bar], []]
```

Names and error domains are cord naturals. `handles` is a shallow row of
resource wormholes; `data` contains only normal PLAN data. `[]` is nat zero.
`unit` below means result data `0` and no result handles. `-> ByteBuffer`
means result data `0` and one new handle. A bar is bytes followed by sentinel
byte `1`, interpreted as a little-endian natural; the empty bar is `1`.
Offsets and lengths count payload bytes, excluding that sentinel.

CPU descriptors use `argc=2`, `strict_mask=0`, `deep_mask=0b10`,
`host_mask=0`, `caps_mask=0b01`, `host_effect=true`, `coord=false`.
Every operation, including reads and metadata queries, is an effect. Preserve
the evaluator's effect-epoch/Memo barrier for both interpreted and compiled
calls. Do not implement mutable reads as pure jets. A shared lazy application
still executes once: construct and sequence a fresh call for each observation.

Wrappers must force effect completion in order. Handle-bearing values use
host observation / `SeqHost`; they must not pass through ordinary deep
normalization or `Try`. Normal returned data can be normalized normally.
Buffer access failures use the reply's status branch; evaluator failures
while evaluating arguments retain normal runtime behavior.

## Storage and lifetime

Each buffer has a logical `length`, allocated `capacity`, closed flag, owning
runtime session, and native control block. Always `0 <= length <= capacity`.
Only `[0,length)` is readable or writable. Capacity is observable but its
growth policy is not part of the API; reserve at least the requested amount,
with geometric growth recommended. Explicit byte writes (`BufferFill`,
`BufferWriteBar`, `BufferCopy`, `BufferWriteUint`, `BufferPack`) never
implicitly resize; the scene-packing ops (`BufferPackPrimitives`,
`BufferBuildAtlas`) atomically extend `length` and `capacity` when their
computed end offset exceeds the current length.

Newly exposed bytes are zero. Shrinking discards the suffix; growing again
must zero that suffix even if the allocation was retained. `Clear` sets
length to zero and retains capacity. Reserve changes no logical bytes.
There is no implicit cursor, alignment, host pointer, or writable mapped view.

Aliasing a handle aliases the same buffer. `BufferClose` invalidates every
alias and releases storage after active native borrows finish. Closing an
already closed buffer succeeds; other operations on it fail. Finalization
also releases storage, and session teardown closes remaining resources.
Use the existing `pl_mk_resource` finalizer and external-memory accounting;
charge allocated capacity, update the charge after growth/close, and avoid
charging aliases twice. Cheney movement must never invalidate native storage.

V1 buffers stay within their owning runtime session. They may be held in
host-aware UI state, but not saved definitions or normalized application
models. Hashing, equality-as-data, serialization and namespace commits reject
the handles. Snapshot to a bar when persistence is wanted; recreate the
buffer on resume. Existing `SendCaps` transports actor capabilities, not
arbitrary native resources: it must continue rejecting buffers. Cross-actor
sharing/transfer is outside v1.

Native borrowing is scoped to a call, including its graphics-owner handoff.
Retain the control block while queued. Lock distinct buffers in stable order;
never hold their locks while parking for the graphics owner. CPU mutation,
close and upload reads serialize at the actual native operation. Upload
completion means its source has been consumed, so the buffer can immediately
be reused. The GPU never retains a pointer into ByteBuffer storage.

The implementation uses a per-session buffer mutex (`session::mu`) with lock
order buffer-before-graphics. It acquires the session mutex only when servicing
the request, after any graphics-owner handoff, so distinct sessions pack and
build buffers concurrently without contending on a global buffer lock.

## CPU operation catalog

`B`, `S` and `D` are ByteBuffers. Numeric arguments are naturals. Offsets,
lengths and capacity requests must fit native `size_t` and configured limits;
never truncate a large natural. Check bounds by subtraction, avoiding overflow.
Zero-byte ranges permit `offset == length`, but not larger offsets.

| Primop | Handles | Data | Successful result |
| --- | --- | --- | --- |
| `BufferCreate` | [] | [length] | -> ByteBuffer, zero-filled |
| `BufferFromBar` | [] | [bar] | -> ByteBuffer, copied payload |
| `BufferInfo` | [B] | [] | [length, capacity] |
| `BufferReserve` | [B] | [minimum_capacity] | unit; never shrink |
| `BufferResize` | [B] | [length] | unit; preserve prefix, zero extension |
| `BufferClear` | [B] | [] | unit; length becomes zero |
| `BufferClose` | [B] | [] | unit |
| `BufferFill` | [B] | [offset, count, byte] | unit; byte in 0..255 |
| `BufferWriteBar` | [B] | [destination_offset, bar, source_offset, count] | unit; checked payload copy |
| `BufferReadBar` | [B] | [offset, count] | copied immutable bar |
| `BufferCopy` | [S, D] | [source_offset, destination_offset, count] | unit; memmove semantics when aliased |
| `BufferReadUint` | [B] | [offset, width] | unsigned little-endian natural; width 1, 2, 4 or 8 |
| `BufferWriteUint` | [B] | [offset, width, value] | unit; same widths, value must fit |
| `BufferPack` | [B] | [offset, stride, fields, rows] | unit; bulk packing defined below |
| `BufferPackPrimitives` | [B] | [dst_offset, primitives, shared_glyph_flag] | `[end_offset, prim_offsets]`; atomically packs primitive headers, clips, and inline blobs (implicitly extending length/capacity as needed) |
| `BufferBuildAtlas` | [B] | [atlas_base, prim_offsets, primitives] | `[end_offset, unique_count]`; deduplicates glyph blobs, patches primitive atlas offsets, and appends aligned blobs (implicitly extending length/capacity as needed) |

Explicit byte writes leave length and capacity unchanged (`BufferPackPrimitives`
and `BufferBuildAtlas` grow length/capacity atomically on success). No integer
stores silently wrap. Unaligned integer access is allowed and implemented
without unaligned C pointer dereferences.

Each CPU call is atomic with respect to buffer contents and metadata:
validate everything and secure allocations before mutation. A bad last field
must not leave earlier fields written. Allocation failure leaves the old
buffer intact. This does not roll back effects performed to evaluate arguments
or earlier calls. `BufferPack` can validate/convert into bounded scratch
storage, then commit; avoiding a PLAN bar does not prohibit native scratch.

For v1, default to a 64 MiB capacity limit per buffer and 256 MiB aggregate
capacity per runtime session, configurable by the embedding host. Scratch
allocations count toward the aggregate limit. Limit one pack to 65,536 rows,
64 fields, and 8,388,599 bytes (`PL_HDR_META_MAX * 8 - 1`, the maximum bar
representable in a `PL_K_NAT` with sentinel `1`); reject excess before mutation.
Limit `BufferReadBar` results, `BufferWriteBar` / `BufferFromBar` source
payloads, and inline/atlas glyph blobs to 8,388,599 bytes; larger transfers use
chunks or `BufferCopy`. Capacity rounding must fit the
budget or fall back to the exact requested capacity. Report limit and actual
allocation failures distinctly. These limits bound native work; argument
normalization still uses the evaluator's normal fuel/heap rules.

## Bulk typed packing

`fields` is a row of `[byte_offset_within_record, type]` pairs; `rows` is a row
of records, each having exactly one value per field, in field order.

| Type cord | Bytes | Input |
| --- | --- | --- |
| `"u8"` | 1 | natural < 2^8 |
| `"u16le"` | 2 | natural < 2^16 |
| `"u32le"` | 4 | natural < 2^32 |
| `"u64le"` | 8 | natural < 2^64 |
| `"f32le"` | 4 | exact scalar `[negative, magnitude, denominator]` or pre-encoded IEEE-754 `u32` bit pattern (`nat < 2^32`) |

For record `i`, field `j` starts at `offset + i*stride + fields[j].offset`.
Require nonempty fields, positive stride, nonoverlapping fields, and every
field entirely inside the stride. Require the full `row_count*stride` range
to fit the buffer. Empty rows are a validated no-op. Padding bytes are
unchanged, so explicitly fill reused records when deterministic padding is
needed. Endianness is explicit and independent of host architecture.

For `f32le`, negative is 0 or 1, magnitude is a natural, and denominator is a
positive natural. Reduced fractions are not required. Use exact IEEE-754
round-to-nearest, ties-to-even, including subnormals
and rounding carry; reject overflow to infinity. Exact zero becomes positive
zero; a negative nonzero value that underflows may become negative zero.
Do not convert through host double and introduce double rounding. NaN,
infinity, signed zero and other raw bit patterns can be written with `u32le`.
Signed integer wrappers encode checked two's-complement values into uints.

Example in call notation (each line is executed and checked before the next):

```text
b = BufferCreate([], [32]).handle
BufferPack([b], [0, 16,
  [[0, "f32le"], [4, "f32le"], [8, "u32le"]],
  [[[0, 10, 1], [0, 20, 1], 0xff0000ff],
   [[0, 30, 1], [0, 40, 1], 0x00ff00ff]]])
BufferWriteUint([b], [12, 4, 7])
snapshot = BufferReadBar([b], [0, 32]).data
```

This writes two 16-byte records in one packing call. PLAN convenience wrappers
can provide scalar stores, append, reset-and-size and contiguous typed arrays.
Append is an explicitly sequenced Resize plus Write, not an atomic transaction.
Avoid one primop per field in the renderer. A generic patch-command language,
compiled layouts and mutable slices are deferred until profiling warrants them.

## Graphics integration

Three coordinated operations retain the existing bar uploads unchanged:

| Primop | Handles | Data | Successful result |
| --- | --- | --- | --- |
| `GfxUploadBuffer` | [CpuGpuRange destination, ByteBuffer source] | [destination_offset, source_offset, count] | unit |
| `GfxUploadBufferRelocated` | [CpuGpuRange destination, ByteBuffer source, refs...] | [destination_offset, source_offset, count, relocations] | unit |
| `GfxUploadBufferBatch` | [CpuGpuRange destination, ByteBuffer source] | [ranges] (`[[dst_offset, src_offset, count], ...]`) | unit |

Both use `coord=true` and the existing graphics owner. Validate source range,
destination range, owning sessions, device relations and recorded/in-flight
GPU hazards before copying, exactly as for the current upload path. Graphics
failures use existing no-gfx error conventions; buffer validation uses the
buffer domain. Unsupported graphics builds retain registered unavailable stubs.

A relocation is `[byte_offset_within_uploaded_slice, gpu_range_handle_index]`.
Indices address the entire handle row: reference handles begin at index 2.
Match existing native pointer-width relocation encoding and alignment, check
both the relative relocation offset and its absolute destination alignment,
and require the patch to fit wholly in `count`. Reject overlapping patches.
Validate every reference and reserve dependency bookkeeping before copying.
Preserve existing cross-heap dependency retention and cycle rejection.

Copy source bytes directly to the destination, then patch the destination.
Never patch the source buffer, return GPU addresses as naturals, or construct
a temporary PLAN bar. CPU source bytes are consumed before the reply; GPU
destination allocations and relocated dependencies obey existing command and
submission lifetime rules. Mutation of the source after upload cannot alter
recorded GPU data. Upload success still does not mean GPU completion.

The existing no-gfx bridge accepts only no-gfx handles and serializes all
normal data. Add an explicit typed bridge path for these mixed-handle calls:
retain and validate the ByteBuffer separately, pass a scoped native byte span,
and serialize only the small descriptor/relocation data. Do not weaken general
wormhole validation or reinterpret a ByteBuffer as an existing no-gfx handle.
The buffer core must not depend on C++ graphics code. Establish one lock order
across the graphics bridge and buffer borrows and test close/upload contention.

## Errors, registration and replay

Buffer error codes are stable cord names: `"argument"` (shape/type/value),
`"bounds"`, `"closed"`, `"owner"`, `"limit"`, `"allocation"`,
`"float-overflow"`, and `"unavailable"`. Diagnostics are human-readable bars,
not an interface to parse. Errors return no handles. Wrong resource types
produce `argument`; never dereference an unchecked wormhole payload.

Append operations without changing established indices. Before appending,
replace the current `pl_nops - 2` / `pl_nops - 1` lookup assumptions for TryRecv
and TryTimed in `pkg/plan/src/op.c` with explicit stable indices or generated
family tables. Cover direct-known-op and name lookup paths in tests.

V1 rejects all buffer calls during resource-disabled RPLAN record/replay with
`unavailable`, before allocation or mutation, just as native resources are
currently gated. CPU buffers remain available without SDL, a graphics device,
or a UI-owner service. Explicit snapshots provide data persistence, not replay
of mutable host state. Replayable buffer effects are future work.

## Acceptance contract

1. Add the independent CPU resource implementation and declarations under
   `pkg/plan`, registration in `op.c`, and Reaver wrappers. Test zero-length
   buffers; every width and boundary; malformed bars; overflow naturals;
   growth and shrink/regrow zeroing; overlapping self-copy; alias invalidation;
   idempotent close; deterministic limit/allocation failure without mutation.
1. Add bulk packing. Compare bytes to existing CLIM encoders for realistic
   headers, scope records, instance tables and primitives. Cover ties, negative
   values, subnormals, exponent carry and overflow. Test invalid final records,
   overlapping fields, preserved padding, empty rows and size limits.
1. Test runtime integration under normal and GC-stress builds: resources survive
   moving GC, finalizers/close/teardown free exactly once, external accounting
   tracks capacity, Memo cannot hide fresh reads/writes, resource normalization
   and SendCaps reject buffers, RPLAN is gated, and `NOGFX=0` supports CPU calls.
   Exercise interpreted and compiled dispatch, including TryRecv/TryTimed.
1. Add the two uploads and test byte equality against existing uploads,
   relocation offsets with a nonzero source offset, source immutability,
   rejected late relocations leaving destination unchanged, GPU hazards,
   dependency lifetime, invalid mixed handles, and queued upload/close races.
   Verify no frame-sized buffer enters bridge serialization or a decode vector.
1. Migrate CLIM frame assembly to a reusable buffer. Preserve cached immutable
   primitive bars initially; bulk-pack changing headers, transforms and tables,
   copy cached payloads into final offsets, then upload once. Keep handles out
   of normalized scene caches and persistent namespace data. Close on teardown.
1. Compare existing and buffer paths on identical workbench scenes and input
   traces. Report packing, scalar conversion, bridge/CPU upload, GPU allocation,
   submission and input-to-present timings separately, with warm p50/p95 and
   cold startup distinguished. Report primop counts, bytes copied and memory
   allocations. Require equal rendered output and no leaks; document measured
   improvement without inventing a target speedup. If per-fragment calls or
   PLAN row construction dominate, use the measurements to scope the next step.

Direct mapped GPU writers, zero-copy GPU ownership, cross-actor sharing,
read-only views, immutable freeze-by-transfer and automatic dirty-range
uploads are deliberately outside this first API.

Implementation checks are in `tests/unit/test_plan_bytebuffer.c` and
`tests/unit/test_plan_nogfx.c`.
