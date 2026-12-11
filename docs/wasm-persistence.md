# WASM persistence

## Existing architecture

Enki's Silo store is content-addressed. A canonical Silo byte stream is hashed
with SHA-256, the 32 raw hash bytes key an object index, and the index resolves
to immutable bytes in one append-only `pins.pack` file. The native index has
two LMDB named databases:

- `objects`: 32-byte hashes to 24-byte location records;
- `meta`: the five-byte format revision and the current 32-byte root hash.

A location record is the magic `pinpack\x01`, followed by a little-endian
unsigned 64-bit offset and length. It is encoded field by field, never by
serializing a C structure. There are no duplicate keys, cursors, range scans,
pack identifiers, pack rotation, compaction, deletion, rename, or directory
fsync in the current implementation.

The native backend starts one LMDB write transaction before measuring the pack.
That transaction is also its cross-process writer lock. It buffers and appends
Silo records with `pwrite`, flushes the pack with `fsync` (or `F_FULLFSYNC`),
then atomically publishes all object locations and the root by committing the
LMDB transaction. Abort best-effort truncates the pack to its starting size.
Reads validate the indexed extent against the file and expose a private
read-only `mmap`; neither the mapping nor file descriptor escapes the backend.
An unindexed native tail is safe and was historically retained. An indexed
extent outside the pack is corruption and load fails.

## Backend boundary

`store_silo_backend.h` defines the narrow object-index and append-pack
contracts. The shared index codec is used by both implementations. The native
adapter remains LMDB plus POSIX and keeps its existing public behavior. A WASM
adapter implements the same synchronous C batch and reader calls through
imports. IndexedDB transactions, promises, OPFS handles, and JavaScript views
do not enter the PLAN storage layer.

The current Silo format has exactly one pack and does not implement iteration,
deletion, rotation, or compaction, so the interfaces intentionally expose only
operations used by that format. Adding those lifecycle features requires a
format revision rather than browser-only behavior.

## Browser architecture

The persistent WASM module runs in `web/silo-worker.mjs`, a dedicated Worker.
Initialization is asynchronous: it acquires an exclusive Web Lock, opens the
IndexedDB index, and creates an OPFS `FileSystemSyncAccessHandle`. After that,
normal pack size, append, random read, flush, and truncate calls are synchronous
WASM imports. Main-thread modules receive unavailable persistence imports and
continue using memory stores.

The Worker accepts messages shaped as `{id, type, payload}` and replies with
`{id, ok, value}` or `{id, ok: false, error}`. Supported types are:

- `init`: `{wasmURL, name, files}`;
- `mount`: `{path, source, mtime}`;
- `run`: `{srcDir, module, fn, args}`;
- `stats`: returns decimal pack size, object count, and root presence for
  diagnostics;
- `close`.

Only one transaction and one writable Worker are allowed per named store.
Web Locks are required; a second tab or Worker receives a writer-held error.
Secondary clients must send requests to the owner rather than opening another
writable handle.

## IndexedDB and 64-bit values

The browser database is version 1 and contains `objects` and `meta` object
stores. Object payloads are never stored in IndexedDB. Hash keys are canonical
lowercase hex encodings of all 32 hash bytes, including zero bytes. Index
values use the same fixed 24-byte binary record as native. Offsets remain
JavaScript `BigInt` until the OPFS API boundary. Because the browser OPFS API
currently accepts `Number` positions, that boundary performs a checked
conversion and rejects values above `Number.MAX_SAFE_INTEGER`; it never
silently narrows an offset.

Typed-array views are recreated for every import, so WebAssembly memory growth
cannot leave a retained stale view.

## Commit and recovery

A browser save uses this order:

1. append every complete Silo object to `pins.pack`;
1. explicitly flush the OPFS synchronous access handle;
1. publish all object locations and the root in one IndexedDB transaction.

The synchronous import stages step 3 and the Worker awaits `storage.drain()`
before reporting a successful invocation. The write transaction requests
`strict` IndexedDB durability, so supporting browsers do not report completion
until the changes have been flushed to durable storage. Engines that reject the
transaction-options overload with a `TypeError` are retried with the legacy
two-argument form; on those engines, success has only the browser's default
durability guarantee. IndexedDB and OPFS are not claimed to be jointly atomic.

Failure behavior is:

- before or during append: no index is published; abort truncates to the batch
  start when possible;
- after append but before flush: no index is published; the bytes may be an
  orphan tail;
- after flush but before/during the IndexedDB transaction: durable orphan bytes
  may remain, but no committed index points at them;
- after IndexedDB commit: both the location and its already-flushed bytes are
  committed.

At startup every index record is decoded and checked against the actual pack
size. An out-of-range entry is reported as corruption. Bytes after the greatest
committed indexed extent are an orphan tail and are truncated and flushed
before WASM starts. Empty stores recover to a zero-length pack.

## Errors and limitations

Boundary errors distinguish missing records, corrupt records/extents,
unsupported OPFS or Web Locks, an existing writer, an unavailable persistent
host, and general transaction/I/O failures in their messages. Browser quota,
permission, and transaction exceptions retain their browser error text in the
Worker reply. The C storage API itself remains boolean plus its existing error
buffer.

Import/export and performance benchmarking are not yet provided. A browser
store can be migrated by copying `pins.pack` and rebuilding the logical index;
parsing LMDB in the browser is intentionally out of scope. The browser backend
does not reproduce LMDB multiprocess readers/writers, mmap-based reads, or
native offsets beyond the exact OPFS numeric range.

## Browser smoke test

`nix build .#checks.<system>.wasm` runs the WASM unit/property suite, browser
smoke tests, and (on Linux) `/silo-smoke.html` in the Nix-provided headless
Chromium; on macOS, run `node web/silo-browser-test.mjs` outside the Nix build
sandbox. The browser smoke test executes `Save` through the WASM Worker,
verifies that pack bytes, an index entry, and the root were committed, rejects a
second writer, reopens the store, and confirms saving the same object does not
append duplicate pack data. It then injects deterministic append, short-write,
flush, IndexedDB abort, and pre-index crash faults and verifies that every
reopen preserves the last committed state and removes any orphan pack tail.

To inspect the same test manually, run the packaged development server and open
`/silo-smoke.html`. Its timestamped test store is removed when the run finishes.
