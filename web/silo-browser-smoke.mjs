const status = document.querySelector("#status");
const name = `enki-silo-smoke-${Date.now()}`;

function sourceFor(value) {
  return `(#bind Save (#pin (#law "Save" (Save x) ((#pin "B") ("Save" x)))))\n` +
    `(#bind prog (#pin (#law "prog-${value}" (prog args) ${value})))\n` +
    `(Save prog)\n`;
}

function check(condition, message) {
  if (!condition) throw new Error(message);
}

function createClient() {
  const worker = new Worker("./silo-worker.mjs", { type: "module" });
  const pending = new Map();
  const events = [];
  const eventWaiters = [];
  let nextId = 1;

  function rejectPending(error) {
    for (const request of pending.values()) request.reject(error);
    pending.clear();
    for (const waiter of eventWaiters.splice(0)) waiter.reject(error);
  }

  worker.onmessage = ({ data }) => {
    if (data.event) {
      events.push(data);
      for (let index = eventWaiters.length - 1; index >= 0; index--) {
        const waiter = eventWaiters[index];
        if (waiter.point !== data.point) continue;
        eventWaiters.splice(index, 1);
        waiter.resolve(data);
      }
      return;
    }
    const request = pending.get(data.id);
    if (!request) return;
    pending.delete(data.id);
    if (data.ok) request.resolve(data.value);
    else request.reject(new Error(data.error));
  };
  worker.onerror = (event) => rejectPending(event.error ?? new Error(event.message));

  return {
    request(type, payload = {}) {
      const id = nextId++;
      return new Promise((resolve, reject) => {
        pending.set(id, { resolve, reject });
        worker.postMessage({ id, type, payload });
      });
    },
    waitFor(point) {
      const found = events.find((event) => event.point === point);
      if (found) return Promise.resolve(found);
      return new Promise((resolve, reject) => {
        eventWaiters.push({ point, resolve, reject });
      });
    },
    terminate() {
      rejectPending(new Error("storage Worker terminated"));
      worker.terminate();
    },
  };
}

async function cleanup() {
  await new Promise((resolve) => {
    const request = indexedDB.deleteDatabase(`${name}-index`);
    request.onsuccess = resolve;
    request.onerror = resolve;
    request.onblocked = resolve;
  });
  const root = await navigator.storage.getDirectory();
  await root.removeEntry(name, { recursive: true }).catch(() => {});
}

async function initialize(client, value, fault = "") {
  await client.request("init", {
    wasmURL: "/wisp.wasm",
    name,
    fault,
    files: { "src/save.plan": sourceFor(value) },
  });
}

async function close(client) {
  if (!client) return;
  try { await client.request("close"); } catch {}
  client.terminate();
}

async function reopen(value = 0) {
  let lastError;
  for (let attempt = 0; attempt < 20; attempt++) {
    const client = createClient();
    try {
      await initialize(client, value);
      return client;
    } catch (error) {
      lastError = error;
      client.terminate();
      if (!String(error).includes("already has a writer")) throw error;
      await new Promise((resolve) => setTimeout(resolve, 25));
    }
  }
  throw lastError;
}

async function expectRecovered(expected, label) {
  const client = await reopen();
  try {
    const recovered = await client.request("stats");
    check(recovered.packSize === expected.packSize,
      `${label}: recovery changed committed pack size`);
    check(recovered.objectCount === expected.objectCount,
      `${label}: recovery changed committed object count`);
    check(recovered.hasRoot, `${label}: recovery lost the root`);
  } finally {
    await close(client);
  }
}

async function expectRunFailure(fault, value, pattern, expected) {
  const client = createClient();
  try {
    await initialize(client, value, fault);
    let detail = "";
    try {
      const result = await client.request("run", {
        srcDir: "src", module: "save",
      });
      detail = `${result.error}\n${result.stderr}`;
      check(result.status !== 0, `${fault}: unexpectedly succeeded`);
    } catch (error) {
      detail = String(error);
    }
    check(pattern.test(detail), `${fault}: unexpected failure: ${detail}`);
  } finally {
    await close(client);
  }
  await expectRecovered(expected, fault);
}

const clients = new Set();
try {
  const first = createClient();
  clients.add(first);
  await initialize(first, 0);
  const result = await first.request("run", { srcDir: "src", module: "save" });
  check(result.status === 0, `WASM Save failed: ${result.error}`);
  const committed = await first.request("stats");
  check(BigInt(committed.packSize) > 0n, "Save did not append to pins.pack");
  check(committed.objectCount > 0, "Save did not commit object index entries");
  check(committed.hasRoot, "Save did not commit a root hash");

  const second = createClient();
  clients.add(second);
  let refused = false;
  try {
    await initialize(second, 0);
  } catch (error) {
    refused = String(error).includes("already has a writer");
  }
  check(refused, "a second browser writer acquired the store");
  second.terminate();
  clients.delete(second);

  await close(first);
  clients.delete(first);

  const dedup = await reopen(0);
  clients.add(dedup);
  const recovered = await dedup.request("stats");
  check(recovered.packSize === committed.packSize,
    "reopen changed committed pack size");
  check(recovered.objectCount === committed.objectCount,
    "reopen lost index entries");
  const repeated = await dedup.request("run", { srcDir: "src", module: "save" });
  check(repeated.status === 0, `repeated WASM Save failed: ${repeated.error}`);
  const deduplicated = await dedup.request("stats");
  check(deduplicated.packSize === committed.packSize,
    "saving known objects appended duplicate pack data");
  await close(dedup);
  clients.delete(dedup);

  await expectRunFailure("append-throw", 1, /injected append failure/, committed);
  await expectRunFailure("append-short", 2,
    /cannot append pins\.pack|Silo output write failed/, committed);
  await expectRunFailure("flush-throw", 3, /injected flush failure/, committed);
  await expectRunFailure("idb-abort", 4, /AbortError|aborted/i, committed);

  const crashing = createClient();
  clients.add(crashing);
  await initialize(crashing, 5, "crash-before-index");
  const boundary = crashing.waitFor("before-index-commit");
  const unfinished = crashing.request("run", { srcDir: "src", module: "save" });
  await boundary;
  crashing.terminate();
  clients.delete(crashing);
  await unfinished.catch(() => {});
  await expectRecovered(committed, "crash-before-index");

  status.textContent =
    `PASS pack=${committed.packSize} objects=${committed.objectCount} faults=5`;
} catch (error) {
  status.textContent = `FAIL ${error?.stack ?? error}`;
} finally {
  for (const client of clients) await close(client);
  await cleanup();
}
