import { SiloStorage } from "./silo-storage.mjs";
import { WormholeTable } from "./wormhole-table.mjs";

const encoder = new TextEncoder();
const decoder = new TextDecoder();
let instance;
let storage;

function memory() { return instance.exports.memory; }
function bytes() { return new Uint8Array(memory().buffer); }
function view() { return new DataView(memory().buffer); }

function wasiImports() {
  return {
    args_get: () => 0,
    args_sizes_get: (argc, size) => {
      view().setUint32(argc, 0, true);
      view().setUint32(size, 0, true);
      return 0;
    },
    environ_get: () => 0,
    environ_sizes_get: (count, size) => {
      view().setUint32(count, 0, true);
      view().setUint32(size, 0, true);
      return 0;
    },
    clock_time_get: (_id, _precision, out) => {
      view().setBigUint64(out, BigInt(Date.now()) * 1000000n, true);
      return 0;
    },
    fd_close: () => 0,
    fd_fdstat_get: () => 8,
    fd_fdstat_set_flags: () => 0,
    fd_filestat_get: () => 8,
    fd_prestat_get: () => 8,
    fd_prestat_dir_name: () => 8,
    fd_read: () => 8,
    fd_seek: () => 8,
    fd_sync: () => 0,
    fd_write: (_fd, iovs, count, written) => {
      let total = 0;
      for (let index = 0; index < count; index++)
        total += view().getUint32(iovs + index * 8 + 4, true);
      view().setUint32(written, total, true);
      return 0;
    },
    proc_exit: (code) => { throw new Error(`WASI proc_exit(${code})`); },
    poll_oneoff: () => 52,
    random_get: (pointer, length) => {
      crypto.getRandomValues(bytes().subarray(pointer, pointer + length));
      return 0;
    },
    path_create_directory: () => 8,
    path_filestat_get: () => 8,
    path_open: () => 8,
    path_readlink: () => 8,
    path_remove_directory: () => 8,
    path_rename: () => 8,
    path_symlink: () => 8,
    path_unlink_file: () => 8,
  };
}

function hostImports(activeStorage) {
  const wormholes = new WormholeTable();
  return {
    ...wormholes.imports(),
    jplan_eval: () => { throw new Error("JPLAN is unavailable in storage Worker"); },
    ...activeStorage.imports(),
  };
}

/* Browser persistence tests inject one deterministic failure into the real
 * OPFS/IndexedDB adapters.  Production callers omit fault entirely. */
function installStorageFault(activeStorage, fault) {
  if (!fault) return;
  if (!activeStorage.name.startsWith("enki-silo-smoke-"))
    throw new Error("Silo test faults require an isolated smoke-test store");
  const supported = new Set([
    "append-throw",
    "append-short",
    "flush-throw",
    "idb-abort",
    "crash-before-index",
  ]);
  if (!supported.has(fault)) throw new Error(`unknown Silo test fault ${fault}`);

  let armed = true;
  const hit = () => {
    if (!armed) return false;
    armed = false;
    return true;
  };

  if (fault.startsWith("append-") || fault === "flush-throw") {
    const access = activeStorage.access;
    activeStorage.access = {
      getSize: () => access.getSize(),
      read: (...args) => access.read(...args),
      write: (source, options) => {
        if (fault === "append-throw" && hit())
          throw new DOMException("injected append failure", "QuotaExceededError");
        if (fault === "append-short" && hit()) {
          if (source.length <= 1) return 0;
          return access.write(source.subarray(0, source.length - 1), options);
        }
        return access.write(source, options);
      },
      flush: () => {
        if (fault === "flush-throw" && hit())
          throw new DOMException("injected flush failure", "NotReadableError");
        return access.flush();
      },
      truncate: (...args) => access.truncate(...args),
      close: () => access.close(),
    };
    return;
  }

  const database = activeStorage.db;
  activeStorage.db = {
    transaction: (...args) => {
      const mode = args[1];
      if (mode !== "readwrite" || !hit()) return database.transaction(...args);
      if (fault === "idb-abort") {
        const transaction = database.transaction(...args);
        queueMicrotask(() => transaction.abort());
        return transaction;
      }

      self.postMessage({ event: "fault", point: "before-index-commit" });
      return {
        error: null,
        objectStore: () => ({ put: () => {} }),
      };
    },
    close: () => database.close(),
  };
}

export async function disposeRuntimeResources(activeInstance, activeStorage) {
  let closeError;
  try {
    activeInstance?.exports.wisp_dispose?.();
  } catch (error) {
    closeError = error;
  }
  try {
    await activeStorage?.close();
  } catch (error) {
    closeError ??= error;
  }
  if (closeError !== undefined) throw closeError;
}

function allocate(data, nul = false) {
  const pointer = instance.exports.wisp_alloc(data.length + (nul ? 1 : 0));
  bytes().set(data, pointer);
  if (nul) bytes()[pointer + data.length] = 0;
  return pointer;
}

function output(channel) {
  const pointer = instance.exports.wisp_output_ptr(channel);
  const length = instance.exports.wisp_output_len(channel);
  return pointer && length ? decoder.decode(bytes().slice(pointer, pointer + length)) : "";
}

function mount(path, source, mtime = 1n) {
  const pathBytes = encoder.encode(path);
  const sourceBytes = encoder.encode(source);
  const pathPointer = allocate(pathBytes);
  const sourcePointer = allocate(sourceBytes);
  try {
    return instance.exports.wisp_mount_file(pathPointer, pathBytes.length,
      sourcePointer, sourceBytes.length, mtime);
  } finally {
    instance.exports.wisp_free(pathPointer, pathBytes.length);
    instance.exports.wisp_free(sourcePointer, sourceBytes.length);
  }
}

async function initialize({
  wasmURL, name = "enki-silo", files = {}, fault = "",
}) {
  if (instance || storage)
    throw new Error("storage Worker is already initialized");
  let candidateInstance;
  let candidateStorage;
  try {
    candidateStorage = await SiloStorage.open(
      () => candidateInstance.exports.memory, name);
    installStorageFault(candidateStorage, fault);
    const imports = {
      enki: hostImports(candidateStorage),
      wasi_snapshot_preview1: wasiImports(),
    };
    const result = await WebAssembly.instantiateStreaming(fetch(wasmURL), imports);
    candidateInstance = result.instance;
    instance = candidateInstance;
    storage = candidateStorage;
    instance.exports.wisp_set_persistent_store(1);
    for (const [path, source] of Object.entries(files)) {
      if (mount(path, source) !== 0) throw new Error(`cannot mount ${path}`);
    }
  } catch (error) {
    if (instance === candidateInstance) instance = undefined;
    if (storage === candidateStorage) storage = undefined;
    try {
      await disposeRuntimeResources(candidateInstance, candidateStorage);
    } catch {}
    throw error;
  }
}

async function closeRuntime() {
  const activeInstance = instance;
  const activeStorage = storage;
  instance = undefined;
  storage = undefined;
  await disposeRuntimeResources(activeInstance, activeStorage);
}

async function run({ srcDir, module, fn = "", args = [] }) {
  const strings = [srcDir, module, fn, ...args];
  const pointers = strings.map((text) => allocate(encoder.encode(text), true));
  const argv = instance.exports.wisp_alloc(Math.max(4, args.length * 4));
  try {
    args.forEach((_arg, index) => view().setUint32(argv + index * 4,
      pointers[index + 3], true));
    storage.beginBoundary();
    let status;
    try {
      status = instance.exports.wisp_run(
        pointers[0], pointers[1], pointers[2], args.length, argv);
    } catch (error) {
      storage.abortActiveTransactions();
      throw storage.takeBoundaryError() ?? error;
    }
    if (status !== 0) storage.abortActiveTransactions();
    const boundaryError = storage.takeBoundaryError();
    if (boundaryError !== null) {
      storage.abortActiveTransactions();
      throw boundaryError;
    }
    await storage.drain();
    return { status, stdout: output(1), stderr: output(2), error: output(0) };
  } finally {
    pointers.forEach((pointer, index) =>
      instance.exports.wisp_free(pointer, encoder.encode(strings[index]).length + 1));
    instance.exports.wisp_free(argv, Math.max(4, args.length * 4));
  }
}

async function handleMessage(data) {
  const { id, type, payload = {} } = data;
  try {
    if (type === "init") await initialize(payload);
    else if (type === "mount") {
      if (mount(payload.path, payload.source, BigInt(payload.mtime ?? 1)) !== 0)
        throw new Error(`cannot mount ${payload.path}`);
    } else if (type === "run") {
      self.postMessage({ id, ok: true, value: await run(payload) });
      return;
    } else if (type === "stats") {
      await storage.drain();
      self.postMessage({ id, ok: true, value: storage.stats() });
      return;
    } else if (type === "close") {
      await closeRuntime();
    }
    else throw new Error(`unknown storage-worker message ${type}`);
    self.postMessage({ id, ok: true });
  } catch (error) {
    self.postMessage({ id, ok: false, error: String(error?.stack ?? error) });
  }
}

let messageQueue = Promise.resolve();
self.onmessage = ({ data }) => {
  messageQueue = messageQueue.then(() => handleMessage(data));
};
