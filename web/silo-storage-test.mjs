import assert from "node:assert/strict";

import {
  decodeSiloIndex,
  recoverSiloTail,
  SiloStorage,
  validateSiloRoot,
} from "./silo-storage.mjs";

const MAGIC = [112, 105, 110, 112, 97, 99, 107, 1];

function indexRecord(offset, length) {
  const bytes = new Uint8Array(24);
  bytes.set(MAGIC);
  const view = new DataView(bytes.buffer);
  view.setBigUint64(8, offset, true);
  view.setBigUint64(16, length, true);
  return bytes;
}

class FakeAccess {
  constructor(initial = new Uint8Array()) {
    this.bytes = initial.slice();
    this.events = [];
  }

  getSize() { return this.bytes.length; }

  write(source, { at }) {
    this.events.push(`append:${at}:${source.length}`);
    if (at + source.length > this.bytes.length) {
      const grown = new Uint8Array(at + source.length);
      grown.set(this.bytes);
      this.bytes = grown;
    }
    this.bytes.set(source, at);
    return source.length;
  }

  read(target, { at }) {
    const available = Math.max(0, Math.min(target.length, this.bytes.length - at));
    target.set(this.bytes.subarray(at, at + available));
    return available;
  }

  flush() { this.events.push("flush"); }

  truncate(length) {
    this.events.push(`truncate:${length}`);
    this.bytes = this.bytes.slice(0, length);
  }

  close() { this.events.push("access-close"); }
}

class FakeDatabase {
  constructor(events = [], durabilityError = null) {
    this.events = events;
    this.durabilityError = durabilityError;
    this.transactionOptions = [];
    this.objects = new Map();
    this.meta = new Map();
  }

  transaction(names, mode, options) {
    assert.equal(mode, "readwrite");
    this.transactionOptions.push(options);
    if (options !== undefined && this.durabilityError)
      throw this.durabilityError;
    const tx = {
      error: null,
      objectStore: (name) => ({
        put: (value, key) => {
          this.events.push(`idb:${name}:${String(key)}`);
          this[name].set(String(key), new Uint8Array(value));
        },
      }),
    };
    queueMicrotask(() => tx.oncomplete?.());
    return tx;
  }

  close() { this.events.push("idb-close"); }
}

class AtomicDatabase {
  constructor(failTransaction) {
    this.failTransaction = failTransaction;
    this.transactionCount = 0;
    this.objects = new Map();
    this.meta = new Map();
  }

  transaction(_names, mode) {
    assert.equal(mode, "readwrite");
    const number = ++this.transactionCount;
    const staged = { objects: new Map(), meta: new Map() };
    const tx = {
      error: null,
      objectStore: (name) => ({
        put: (value, key) => staged[name].set(
          String(key), new Uint8Array(value)),
      }),
    };
    queueMicrotask(() => {
      if (number === this.failTransaction) {
        tx.error = new Error(`atomic transaction ${number} failed`);
        tx.onabort?.();
        return;
      }
      for (const name of ["objects", "meta"])
        for (const [key, value] of staged[name]) this[name].set(key, value);
      tx.oncomplete?.();
    });
    return tx;
  }

  close() {}
}

class NullAbortDatabase extends AtomicDatabase {
  transaction(_names, mode) {
    assert.equal(mode, "readwrite");
    this.transactionCount++;
    const tx = {
      error: null,
      objectStore: () => ({ put: () => {} }),
    };
    queueMicrotask(() => tx.onabort?.());
    return tx;
  }
}

const wide = decodeSiloIndex(indexRecord((1n << 53n) + 17n, (1n << 40n) + 3n));
assert.equal(wide.offset, (1n << 53n) + 17n);
assert.equal(wide.length, (1n << 40n) + 3n);
assert.throws(() => decodeSiloIndex(indexRecord(0n, 0n)), /invalid Silo extent/);
assert.equal(validateSiloRoot(new Uint8Array(32)).byteLength, 32);
for (const length of [0, 31, 33])
  assert.throws(() => validateSiloRoot(new Uint8Array(length)),
    /invalid Silo root metadata/);

const orphaned = new FakeAccess(new Uint8Array(9));
recoverSiloTail(new Map([["object", indexRecord(0n, 5n)]]), orphaned);
assert.equal(orphaned.getSize(), 5);
assert.deepEqual(orphaned.events, ["truncate:5", "flush"]);
assert.throws(() => recoverSiloTail(
  new Map([["bad", indexRecord(6n, 4n)]]), new FakeAccess(new Uint8Array(8))),
/outside pins\.pack/);
for (const size of [-1, 0.5, Number.NaN, Number.POSITIVE_INFINITY,
  Number.MAX_SAFE_INTEGER + 1]) {
  const invalidSize = new FakeAccess();
  invalidSize.getSize = () => size;
  assert.throws(() => recoverSiloTail(new Map(), invalidSize),
    /pins\.pack size exceeds the OPFS exact-integer range/);
}
const largestExactSize = new FakeAccess();
largestExactSize.getSize = () => Number.MAX_SAFE_INTEGER;
assert.doesNotThrow(() => recoverSiloTail(new Map([
  ["largest", indexRecord(0n, BigInt(Number.MAX_SAFE_INTEGER))],
]), largestExactSize));

const memory = new WebAssembly.Memory({ initial: 1, maximum: 3 });
const access = new FakeAccess();
const database = new FakeDatabase(access.events);
const storage = new SiloStorage(() => memory, "test", database, access, null);
const imports = storage.imports();
const wasm = () => new Uint8Array(memory.buffer);
const hash = Uint8Array.from({ length: 32 }, (_, index) => index);
const rootPointer = 64;
const valuePointer = 128;
const objectPointer = 256;
wasm().set(hash, rootPointer);
wasm().set(indexRecord(0n, 5n), valuePointer);
wasm().set([10, 20, 30, 40, 50], objectPointer);

const transaction = imports.silo_begin();
assert.notEqual(transaction, 0);
assert.equal(imports.silo_begin(), 0);
assert.equal(imports.silo_pack_append(transaction, 1n, objectPointer, 5), 0);
assert.equal(imports.silo_pack_append(transaction, 0n, objectPointer, 5), 1);
assert.equal(imports.silo_index_put(transaction, rootPointer, valuePointer), 1);
assert.equal(imports.silo_root_put(transaction, rootPointer), 1);
assert.equal(imports.silo_pack_flush(transaction), 1);
assert.equal(imports.silo_commit(transaction), 1);
await storage.drain();
assert.deepEqual(database.transactionOptions, [{ durability: "strict" }]);
assert.deepEqual(access.events.slice(0, 2), ["append:0:5", "flush"]);
assert.match(access.events[2], /^idb:objects:/);
assert.equal(access.events[3], "idb:meta:root");

function stageSingleByte(candidate) {
  const candidateImports = candidate.imports();
  wasm().set(indexRecord(0n, 1n), valuePointer);
  wasm().set([99], objectPointer);
  const candidateTransaction = candidateImports.silo_begin();
  assert.notEqual(candidateTransaction, 0);
  assert.equal(candidateImports.silo_pack_append(
    candidateTransaction, 0n, objectPointer, 1), 1);
  assert.equal(candidateImports.silo_index_put(
    candidateTransaction, rootPointer, valuePointer), 1);
  assert.equal(candidateImports.silo_root_put(
    candidateTransaction, rootPointer), 1);
  assert.equal(candidateImports.silo_pack_flush(candidateTransaction), 1);
  assert.equal(candidateImports.silo_commit(candidateTransaction), 1);
}

const legacyDatabase = new FakeDatabase([], new TypeError("unsupported options"));
const legacyStorage = new SiloStorage(
  () => memory, "legacy", legacyDatabase, new FakeAccess(), null);
stageSingleByte(legacyStorage);
await legacyStorage.drain();
assert.deepEqual(legacyDatabase.transactionOptions,
  [{ durability: "strict" }, undefined]);

const failedDatabase = new FakeDatabase([], new Error("transaction failed"));
const failedStorage = new SiloStorage(
  () => memory, "failed", failedDatabase, new FakeAccess(), null);
stageSingleByte(failedStorage);
await assert.rejects(failedStorage.drain(), /transaction failed/);
assert.deepEqual(failedDatabase.transactionOptions,
  [{ durability: "strict" }]);
assert.throws(() => failedStorage.beginBoundary(), /closed and reopened/);

function queueByte(candidate, keyByte, byte) {
  const candidateImports = candidate.imports();
  const start = BigInt(candidate.access.getSize());
  wasm().fill(keyByte, rootPointer, rootPointer + 32);
  wasm().set(indexRecord(start, 1n), valuePointer);
  wasm()[objectPointer] = byte;
  const candidateTransaction = candidateImports.silo_begin();
  assert.notEqual(candidateTransaction, 0);
  assert.equal(candidateImports.silo_pack_append(
    candidateTransaction, start, objectPointer, 1), 1);
  assert.equal(candidateImports.silo_index_put(
    candidateTransaction, rootPointer, valuePointer), 1);
  assert.equal(candidateImports.silo_root_put(
    candidateTransaction, rootPointer), 1);
  assert.equal(candidateImports.silo_pack_flush(candidateTransaction), 1);
  assert.equal(candidateImports.silo_commit(candidateTransaction), 1);
}

const firstAbortAccess = new FakeAccess();
const firstAbortDatabase = new AtomicDatabase(1);
const firstAbortStorage = new SiloStorage(
  () => memory, "first-abort", firstAbortDatabase, firstAbortAccess, null);
queueByte(firstAbortStorage, 0xa1, 1);
queueByte(firstAbortStorage, 0xb2, 2);
await assert.rejects(firstAbortStorage.drain(), /atomic transaction 1 failed/);
assert.equal(firstAbortDatabase.transactionCount, 1);
assert.equal(firstAbortDatabase.objects.size, 0);
assert.equal(firstAbortStorage.objects.size, 2);
assert.equal(firstAbortAccess.getSize(), 2);
assert.throws(() => firstAbortStorage.beginBoundary(), /closed and reopened/);
assert.equal(firstAbortStorage.imports().silo_begin(), 0);
assert.match(firstAbortStorage.takeBoundaryError().message,
  /closed and reopened/);
recoverSiloTail(firstAbortDatabase.objects, firstAbortAccess);
assert.equal(firstAbortAccess.getSize(), 0);

const secondAbortAccess = new FakeAccess();
const secondAbortDatabase = new AtomicDatabase(2);
const secondAbortStorage = new SiloStorage(
  () => memory, "second-abort", secondAbortDatabase, secondAbortAccess, null);
queueByte(secondAbortStorage, 0xc3, 3);
queueByte(secondAbortStorage, 0xd4, 4);
await assert.rejects(secondAbortStorage.drain(), /atomic transaction 2 failed/);
assert.equal(secondAbortDatabase.transactionCount, 2);
assert.equal(secondAbortDatabase.objects.size, 1);
assert.equal(secondAbortStorage.objects.size, 2);
assert.equal(secondAbortAccess.getSize(), 2);
recoverSiloTail(secondAbortDatabase.objects, secondAbortAccess);
assert.equal(secondAbortAccess.getSize(), 1);

const nullAbortStorage = new SiloStorage(
  () => memory, "null-abort", new NullAbortDatabase(), new FakeAccess(), null);
queueByte(nullAbortStorage, 0xe5, 5);
await assert.rejects(nullAbortStorage.drain(),
  /AbortError: IndexedDB transaction aborted/);
assert.throws(() => nullAbortStorage.beginBoundary(), /closed and reopened/);

memory.grow(1);
const outputPointer = 70000;
assert.equal(imports.silo_pack_read(0n, outputPointer, 5), 1);
assert.deepEqual(Array.from(wasm().slice(outputPointer, outputPointer + 5)),
  [10, 20, 30, 40, 50]);

const rootOutput = 1024;
wasm().fill(0x7e, rootOutput, rootOutput + 40);
for (const length of [31, 33]) {
  storage.root = new Uint8Array(length);
  assert.equal(imports.silo_root_get(0, rootOutput + 4), -1);
  assert.deepEqual(Array.from(wasm().slice(rootOutput, rootOutput + 40)),
    new Array(40).fill(0x7e));
}
storage.root = hash.slice();
assert.equal(imports.silo_root_get(0, rootOutput + 4), 1);
assert.deepEqual(Array.from(wasm().slice(rootOutput + 4, rootOutput + 36)),
  Array.from(hash));

function boundaryStorage() {
  const boundaryAccess = new FakeAccess();
  const boundaryDatabase = new FakeDatabase(boundaryAccess.events);
  return {
    access: boundaryAccess,
    storage: new SiloStorage(
      () => memory, "boundary", boundaryDatabase, boundaryAccess, null),
  };
}

const sizeFailure = boundaryStorage();
sizeFailure.access.getSize = () => {
  throw new DOMException("size denied", "NotReadableError");
};
sizeFailure.storage.beginBoundary();
const sizeImports = sizeFailure.storage.imports();
assert.equal(sizeImports.silo_begin(), 0);
assert.equal(sizeImports.silo_pack_size(0), 0xffffffffffffffffn);
assert.match(sizeFailure.storage.takeBoundaryError().message,
  /silo_begin failed:.*NotReadableError: size denied/s);

const writeFailure = boundaryStorage();
const writeImports = writeFailure.storage.imports();
const writeTransaction = writeImports.silo_begin();
writeFailure.access.write = () => {
  throw new DOMException("quota denied", "QuotaExceededError");
};
writeFailure.storage.beginBoundary();
assert.equal(writeImports.silo_pack_append(
  writeTransaction, 0n, objectPointer, 1), 0);
assert.doesNotThrow(() => writeImports.silo_abort(writeTransaction));
assert.equal(writeFailure.storage.transactions.size, 0);
assert.match(writeFailure.storage.takeBoundaryError().message,
  /silo_pack_append failed:.*QuotaExceededError: quota denied/s);

const readFailure = boundaryStorage();
readFailure.access.read = () => { throw new Error("read failed"); };
readFailure.storage.beginBoundary();
assert.equal(readFailure.storage.imports().silo_pack_read(
  0n, objectPointer, 1), 0);
assert.match(readFailure.storage.takeBoundaryError().message,
  /silo_pack_read failed:.*read failed/s);

const flushFailure = boundaryStorage();
const flushImports = flushFailure.storage.imports();
const flushTransaction = flushImports.silo_begin();
flushFailure.access.flush = () => { throw new Error("flush failed"); };
flushFailure.storage.beginBoundary();
assert.equal(flushImports.silo_pack_flush(flushTransaction), 0);
flushImports.silo_abort(flushTransaction);
assert.equal(flushFailure.storage.transactions.size, 0);
assert.match(flushFailure.storage.takeBoundaryError().message,
  /silo_pack_flush failed:.*flush failed/s);

const truncateFailure = boundaryStorage();
const truncateImports = truncateFailure.storage.imports();
const truncateTransaction = truncateImports.silo_begin();
truncateFailure.access.truncate = () => { throw new Error("truncate failed"); };
truncateFailure.storage.beginBoundary();
assert.equal(truncateImports.silo_pack_truncate(truncateTransaction, 0n), 0);
assert.doesNotThrow(() => truncateImports.silo_abort(truncateTransaction));
assert.equal(truncateFailure.storage.transactions.size, 0);
assert.notEqual(truncateImports.silo_begin(), 0);
truncateFailure.storage.abortActiveTransactions();
assert.equal(truncateFailure.storage.transactions.size, 0);
assert.match(truncateFailure.storage.takeBoundaryError().message,
  /silo_pack_truncate failed:.*truncate failed/s);

const rollback = imports.silo_begin();
wasm().set([60, 70], objectPointer);
assert.equal(imports.silo_pack_append(rollback, 5n, objectPointer, 2), 1);
imports.silo_abort(rollback);
assert.equal(access.getSize(), 5);
assert.equal(imports.silo_begin() !== 0, true);

const rejectedEvents = [];
const rejectedStorage = new SiloStorage(
  () => memory, "rejected", new FakeDatabase(rejectedEvents),
  new FakeAccess(), () => { rejectedEvents.push("unlock"); });
rejectedStorage.access.events = rejectedEvents;
rejectedStorage.pending = Promise.reject(new Error("persist failed"));
await assert.rejects(rejectedStorage.close(), /persist failed/);
assert.deepEqual(rejectedEvents,
  ["flush", "access-close", "idb-close", "unlock"]);
await rejectedStorage.close();
assert.deepEqual(rejectedEvents,
  ["flush", "access-close", "idb-close", "unlock"]);

class FailingRollbackAccess extends FakeAccess {
  truncate(length) {
    this.events.push(`truncate:${length}`);
    throw new Error("rollback failed");
  }
}

const rollbackEvents = [];
const rollbackAccess = new FailingRollbackAccess();
rollbackAccess.events = rollbackEvents;
const rollbackStorage = new SiloStorage(
  () => memory, "rollback", new FakeDatabase(rollbackEvents), rollbackAccess,
  () => { rollbackEvents.push("unlock"); });
const rollbackImports = rollbackStorage.imports();
assert.notEqual(rollbackImports.silo_begin(), 0);
await assert.rejects(rollbackStorage.close(), /rollback failed/);
assert.equal(rollbackStorage.transactions.size, 0);
assert.deepEqual(rollbackEvents,
  ["truncate:0", "flush", "access-close", "idb-close", "unlock"]);

globalThis.self = {};
const { disposeRuntimeResources } = await import("./silo-worker.mjs?test");
const disposeEvents = [];
await disposeRuntimeResources(
  { exports: { wisp_dispose: () => disposeEvents.push("wisp-dispose") } },
  { close: async () => disposeEvents.push("storage-close") },
);
assert.deepEqual(disposeEvents, ["wisp-dispose", "storage-close"]);

const failingDisposeEvents = [];
await assert.rejects(
  disposeRuntimeResources(
    {
      exports: {
        wisp_dispose: () => {
          failingDisposeEvents.push("wisp-dispose");
          throw new Error("dispose failed");
        },
      },
    },
    {
      close: async () => {
        failingDisposeEvents.push("storage-close");
        throw new Error("close failed");
      },
    },
  ),
  /dispose failed/,
);
assert.deepEqual(failingDisposeEvents, ["wisp-dispose", "storage-close"]);

console.log("silo storage tests: OK");
