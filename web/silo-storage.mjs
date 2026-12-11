const INDEX_BYTES = 24;
const ROOT_BYTES = 32;
const MAGIC = new Uint8Array([112, 105, 110, 112, 97, 99, 107, 1]);
const MAX_IO_OFFSET = BigInt(Number.MAX_SAFE_INTEGER);

function keyOf(bytes) {
  return Array.from(bytes, (byte) => byte.toString(16).padStart(2, "0")).join("");
}

function copyFrom(memory, pointer, length) {
  return new Uint8Array(memory().buffer, pointer, length).slice();
}

function copyTo(memory, pointer, bytes) {
  new Uint8Array(memory().buffer, pointer, bytes.length).set(bytes);
}

export function decodeSiloIndex(bytes) {
  if (bytes.length !== INDEX_BYTES ||
      !MAGIC.every((byte, index) => bytes[index] === byte))
    throw new Error("invalid Silo index record");
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const offset = view.getBigUint64(8, true);
  const length = view.getBigUint64(16, true);
  if (length === 0n || offset + length > 0xffffffffffffffffn)
    throw new Error("invalid Silo extent");
  return { offset, length };
}

export function validateSiloRoot(bytes) {
  if (!(bytes instanceof Uint8Array) || bytes.byteLength !== ROOT_BYTES)
    throw new Error("invalid Silo root metadata");
  return bytes;
}

function ioNumber(value, label) {
  if (value < 0n || value > MAX_IO_OFFSET)
    throw new RangeError(`${label} exceeds the OPFS exact-integer range`);
  return Number(value);
}

function packSize(access) {
  const size = access.getSize();
  if (!Number.isSafeInteger(size) || size < 0)
    throw new RangeError("pins.pack size exceeds the OPFS exact-integer range");
  return BigInt(size);
}

export function recoverSiloTail(objects, access) {
  const size = packSize(access);
  let indexedEnd = 0n;
  for (const value of objects.values()) {
    const extent = decodeSiloIndex(value);
    if (extent.offset + extent.length > size)
      throw new Error("Silo index points outside pins.pack");
    if (extent.offset + extent.length > indexedEnd)
      indexedEnd = extent.offset + extent.length;
  }
  if (indexedEnd < size) {
    access.truncate(ioNumber(indexedEnd, "recovery offset"));
    access.flush();
  }
}

function requestResult(request) {
  return new Promise((resolve, reject) => {
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}

async function openDatabase(name) {
  const request = indexedDB.open(name, 1);
  request.onupgradeneeded = () => {
    request.result.createObjectStore("objects");
    request.result.createObjectStore("meta");
  };
  return requestResult(request);
}

async function readStore(db, name) {
  const tx = db.transaction(name, "readonly");
  const store = tx.objectStore(name);
  const keys = await requestResult(store.getAllKeys());
  const values = await requestResult(store.getAll());
  await new Promise((resolve, reject) => {
    tx.oncomplete = resolve;
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error);
  });
  return keys.map((key, index) => [key, new Uint8Array(values[index])]);
}

function openWriteTransaction(db) {
  const stores = ["objects", "meta"];
  try {
    return db.transaction(stores, "readwrite", { durability: "strict" });
  } catch (error) {
    if (!(error instanceof TypeError)) throw error;
    return db.transaction(stores, "readwrite");
  }
}

/* IndexedDB is initialized asynchronously before WASM starts.  Thereafter the
 * WASM imports are synchronous: OPFS writes happen immediately and index
 * mutations are staged in a mirror.  drain() is the external commit boundary;
 * a Worker must await it before reporting a successful PLAN invocation. */
export class SiloStorage {
  constructor(memory, name, db, access, releaseLock) {
    this.memory = memory;
    this.name = name;
    this.db = db;
    this.access = access;
    this.releaseLock = releaseLock;
    this.objects = new Map();
    this.root = null;
    this.transactions = new Map();
    this.nextTransaction = 1;
    this.pending = Promise.resolve();
    this.commitFailure = null;
    this.closed = false;
    this.boundaryError = null;
  }

  static async open(memory, name = "enki-silo") {
    if (typeof WorkerGlobalScope === "undefined" ||
        !(globalThis instanceof WorkerGlobalScope))
      throw new Error("persistent Silo storage must run in a dedicated Worker");
    if (!navigator.storage?.getDirectory)
      throw new Error("OPFS is unavailable");

    if (!navigator.locks)
      throw new Error("Web Locks are required for browser Silo storage");
    let acquired;
    const ready = new Promise((resolve) => { acquired = resolve; });
    let releaseHeld;
    const held = new Promise((resolve) => { releaseHeld = resolve; });
    const lockRequest = navigator.locks.request(`enki-silo:${name}`,
      { mode: "exclusive", ifAvailable: true }, async (lock) => {
        acquired(Boolean(lock));
        if (lock) await held;
      }).catch(() => acquired(false));
    if (!(await ready)) {
      await lockRequest;
      throw new Error("Silo store already has a writer");
    }
    let releasePromise;
    const releaseLock = () => {
      if (!releasePromise) {
        releaseHeld();
        releasePromise = lockRequest;
      }
      return releasePromise;
    };

    let access;
    let db;
    try {
      const root = await navigator.storage.getDirectory();
      const dir = await root.getDirectoryHandle(name, { create: true });
      const file = await dir.getFileHandle("pins.pack", { create: true });
      access = await file.createSyncAccessHandle();
      db = await openDatabase(`${name}-index`);
      const storage = new SiloStorage(memory, name, db, access, releaseLock);
      for (const [key, value] of await readStore(db, "objects"))
        storage.objects.set(String(key), value);
      const roots = await readStore(db, "meta");
      const rootEntry = roots.find(([key]) => key === "root");
      storage.root = rootEntry ? validateSiloRoot(rootEntry[1]) : null;
      storage.#recoverTail();
      return storage;
    } catch (error) {
      try { access?.close(); } catch {}
      try { db?.close(); } catch {}
      try { await releaseLock(); } catch {}
      throw error;
    }
  }

  #recoverTail() {
    recoverSiloTail(this.objects, this.access);
  }

  #transaction(id) {
    const tx = this.transactions.get(id);
    if (!tx) throw new Error("unknown Silo transaction");
    return tx;
  }

  #recordBoundaryError(operation, error) {
    if (this.boundaryError !== null) return;
    const detail = String(error?.stack ?? error);
    this.boundaryError = new Error(`${operation} failed: ${detail}`,
      { cause: error });
  }

  #persistenceFailure() {
    return new Error(
      "Silo persistence failed; the store must be closed and reopened",
      { cause: this.commitFailure },
    );
  }

  #guard(operation, fallback, fn) {
    return (...args) => {
      try {
        if (this.commitFailure !== null) throw this.#persistenceFailure();
        return fn(...args);
      } catch (error) {
        this.#recordBoundaryError(operation, error);
        return fallback;
      }
    };
  }

  beginBoundary() {
    if (this.commitFailure !== null) throw this.#persistenceFailure();
    this.boundaryError = null;
  }

  takeBoundaryError() {
    const error = this.boundaryError;
    this.boundaryError = null;
    return error;
  }

  abortActiveTransactions() {
    const transactions = Array.from(this.transactions.values());
    this.transactions.clear();
    for (const transaction of transactions) {
      try {
        this.access.truncate(ioNumber(transaction.start, "rollback offset"));
      } catch (error) {
        this.#recordBoundaryError("silo_abort", error);
      }
    }
  }

  imports() {
    return {
      silo_begin: this.#guard("silo_begin", 0, () => {
        if (this.transactions.size !== 0) return 0;
        const id = this.nextTransaction++ >>> 0 || this.nextTransaction++ >>> 0;
        const start = packSize(this.access);
        this.transactions.set(id, {
          start, end: start, objects: new Map(), root: null,
        });
        return id;
      }),
      silo_index_get: this.#guard("silo_index_get", -1,
        (id, hashPointer, valuePointer) => {
          const hash = copyFrom(this.memory, hashPointer, 32);
          const tx = id === 0 ? null : this.#transaction(id);
          const value = tx?.objects.get(keyOf(hash)) ??
            this.objects.get(keyOf(hash));
          if (!value) return 0;
          copyTo(this.memory, valuePointer, value);
          return 1;
        }),
      silo_index_put: this.#guard("silo_index_put", 0,
        (id, hashPointer, valuePointer) => {
          const hash = copyFrom(this.memory, hashPointer, 32);
          const value = copyFrom(this.memory, valuePointer, INDEX_BYTES);
          const extent = decodeSiloIndex(value);
          const transaction = this.#transaction(id);
          if (extent.offset + extent.length > transaction.end)
            throw new Error("Silo index extent has not been appended");
          transaction.objects.set(keyOf(hash), value);
          return 1;
        }),
      silo_root_get: this.#guard("silo_root_get", -1, (id, pointer) => {
        const tx = id === 0 ? null : this.#transaction(id);
        const root = tx?.root ?? this.root;
        if (!root) return 0;
        if (!(root instanceof Uint8Array) || root.byteLength !== ROOT_BYTES)
          return -1;
        copyTo(this.memory, pointer, root);
        return 1;
      }),
      silo_root_put: this.#guard("silo_root_put", 0, (id, pointer) => {
        this.#transaction(id).root = copyFrom(this.memory, pointer, ROOT_BYTES);
        return 1;
      }),
      silo_pack_size: this.#guard("silo_pack_size", 0xffffffffffffffffn,
        (id) => {
          if (id !== 0) this.#transaction(id);
          return packSize(this.access);
        }),
      silo_pack_append: this.#guard("silo_pack_append", 0,
        (id, offset, pointer, length) => {
          const transaction = this.#transaction(id);
          if (offset !== transaction.end) return 0;
          const bytes = new Uint8Array(this.memory().buffer, pointer, length);
          const written = this.access.write(bytes,
            { at: ioNumber(offset, "pack offset") });
          if (written !== length) return 0;
          transaction.end += BigInt(length);
          return 1;
        }),
      silo_pack_read: this.#guard("silo_pack_read", 0,
        (offset, pointer, length) => {
          const bytes = new Uint8Array(this.memory().buffer, pointer, length);
          const read = this.access.read(bytes,
            { at: ioNumber(offset, "pack offset") });
          return read === length ? 1 : 0;
        }),
      silo_pack_flush: this.#guard("silo_pack_flush", 0, (id) => {
        this.#transaction(id);
        this.access.flush();
        return 1;
      }),
      silo_pack_truncate: this.#guard("silo_pack_truncate", 0,
        (id, length) => {
          const transaction = this.#transaction(id);
          if (length < transaction.start || length > transaction.end) return 0;
          this.access.truncate(ioNumber(length, "pack length"));
          transaction.end = length;
          return 1;
        }),
      silo_commit: this.#guard("silo_commit", 0, (id) => {
        const staged = this.#transaction(id);
        this.transactions.delete(id);
        for (const [key, value] of staged.objects) this.objects.set(key, value);
        if (staged.root) this.root = staged.root;
        this.pending = this.pending.then(() => this.#persist(staged)).catch((error) => {
          this.commitFailure ??= error;
          throw this.commitFailure;
        });
        return 1;
      }),
      silo_abort: this.#guard("silo_abort", undefined, (id) => {
        const staged = this.transactions.get(id);
        if (!staged) return;
        this.transactions.delete(id);
        this.access.truncate(ioNumber(staged.start, "rollback offset"));
      }),
      silo_close: this.#guard("silo_close", undefined, () => {}),
    };
  }

  async #persist(staged) {
    const tx = openWriteTransaction(this.db);
    const objects = tx.objectStore("objects");
    for (const [key, value] of staged.objects) objects.put(value, key);
    if (staged.root) tx.objectStore("meta").put(staged.root, "root");
    await new Promise((resolve, reject) => {
      tx.oncomplete = resolve;
      const failure = () => tx.error ??
        new DOMException("IndexedDB transaction aborted", "AbortError");
      tx.onerror = () => reject(failure());
      tx.onabort = () => reject(failure());
    });
  }

  async drain() { await this.pending; }

  stats() {
    return {
      packSize: packSize(this.access).toString(),
      objectCount: this.objects.size,
      hasRoot: this.root !== null,
    };
  }

  async close() {
    if (this.closed) return;
    this.closed = true;
    const errors = [];
    try { await this.drain(); } catch (error) { errors.push(error); }

    const transactions = Array.from(this.transactions.values());
    this.transactions.clear();
    for (const transaction of transactions) {
      try {
        this.access.truncate(ioNumber(transaction.start, "rollback offset"));
      } catch (error) {
        errors.push(error);
      }
    }
    try { this.access.flush(); } catch (error) { errors.push(error); }
    try { this.access.close(); } catch (error) { errors.push(error); }
    try { this.db.close(); } catch (error) { errors.push(error); }
    try { await this.releaseLock?.(); } catch (error) { errors.push(error); }

    if (errors.length === 1) throw errors[0];
    if (errors.length > 1)
      throw new AggregateError(errors, "failed to close Silo storage cleanly");
  }
}

/* Main-thread JPLAN/Wisp instances use memory stores.  These imports only make
 * the optional persistent backend linkable; attempting to open it fails with
 * the normal "writer busy" boundary error. */
export function unavailableSiloImports() {
  return {
    silo_begin: () => 0,
    silo_index_get: () => -1,
    silo_index_put: () => 0,
    silo_root_get: () => 0,
    silo_root_put: () => 0,
    silo_commit: () => 0,
    silo_abort: () => {},
    silo_pack_size: () => 0n,
    silo_pack_append: () => 0,
    silo_pack_read: () => 0,
    silo_pack_flush: () => 0,
    silo_pack_truncate: () => 0,
    silo_close: () => {},
  };
}
