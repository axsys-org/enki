import { Buffer } from "node:buffer";
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";
import { JPlanHost, installJPlanUI } from "./jplan-host.mjs";

const encoder = new TextEncoder();
const decoder = new TextDecoder();

const wasmPath = resolve(process.argv[2] ?? "build/wasm/browser/wisp.wasm");
const repoRoot = resolve(process.argv[3] ?? ".");

let instance;
const jplanHost = new JPlanHost(() => memory());
const wormholes = jplanHost.wormholes;

function memory() {
  return instance.exports.memory;
}

function u8() {
  return new Uint8Array(memory().buffer);
}

function dv() {
  return new DataView(memory().buffer);
}

function allocBytes(bytes, nul = false) {
  const ptr = instance.exports.wisp_alloc(bytes.length + (nul ? 1 : 0));
  u8().set(bytes, ptr);
  if (nul) u8()[ptr + bytes.length] = 0;
  return ptr;
}

function allocString(text) {
  return allocBytes(encoder.encode(text), true);
}

function free(ptr, len) {
  instance.exports.wisp_free(ptr, len);
}

function readString(ptr, len) {
  return ptr && len ? decoder.decode(u8().slice(ptr, ptr + len)) : "";
}

function output(channel) {
  return readString(
    instance.exports.wisp_output_ptr(channel),
    instance.exports.wisp_output_len(channel),
  );
}

function errors() {
  return readString(
    instance.exports.wisp_error_ptr(),
    instance.exports.wisp_error_len(),
  );
}

function wasiImports() {
  return {
    enki: jplanHost.imports(),
    wasi_snapshot_preview1: {
      args_get: () => 0,
      args_sizes_get: (argc, argvBufSize) => {
        dv().setUint32(argc, 0, true);
        dv().setUint32(argvBufSize, 0, true);
        return 0;
      },
      environ_get: () => 0,
      environ_sizes_get: (count, size) => {
        dv().setUint32(count, 0, true);
        dv().setUint32(size, 0, true);
        return 0;
      },
      clock_time_get: (_id, _precision, out) => {
        dv().setBigUint64(out, BigInt(Date.now()) * 1000000n, true);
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
      fd_write: (fd, iovs, iovsLen, nwritten) => {
        let written = 0;
        let text = "";
        for (let i = 0; i < iovsLen; i++) {
          const base = dv().getUint32(iovs + i * 8, true);
          const len = dv().getUint32(iovs + i * 8 + 4, true);
          written += len;
          text += decoder.decode(u8().slice(base, base + len));
        }
        if (text.length > 0) {
          if (fd === 2) process.stderr.write(text);
          else process.stdout.write(text);
        }
        dv().setUint32(nwritten, written, true);
        return 0;
      },
      proc_exit: (code) => {
        throw new Error(`WASI proc_exit(${code})`);
      },
      poll_oneoff: () => 52,
      random_get: (ptr, len) => {
        crypto.getRandomValues(u8().subarray(ptr, ptr + len));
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
    },
  };
}

async function load() {
  const wasm = await readFile(wasmPath);
  const result = await WebAssembly.instantiate(wasm, wasiImports());
  instance = result.instance;
}

function mount(path, text, mtime = 1n) {
  const pathBytes = encoder.encode(path);
  const dataBytes = encoder.encode(text);
  const pathPtr = allocBytes(pathBytes);
  const dataPtr = allocBytes(dataBytes);
  try {
    const rc = instance.exports.wisp_mount_file(
      pathPtr,
      pathBytes.length,
      dataPtr,
      dataBytes.length,
      mtime,
    );
    if (rc !== 0) throw new Error(`mount failed: ${path}`);
  } finally {
    free(pathPtr, pathBytes.length);
    free(dataPtr, dataBytes.length);
  }
}

function setInput(text) {
  const bytes = encoder.encode(text);
  const ptr = allocBytes(bytes);
  try {
    instance.exports.wisp_set_input(ptr, bytes.length);
  } finally {
    free(ptr, bytes.length);
  }
}

function setFileRoot(path) {
  const bytes = encoder.encode(path);
  const ptr = allocBytes(bytes);
  try {
    instance.exports.wisp_set_file_root(ptr, bytes.length);
  } finally {
    free(ptr, bytes.length);
  }
}

function run(srcDir, mod, fn = "", args = []) {
  const strings = [srcDir, mod, fn, ...args];
  const ptrs = strings.map(allocString);
  const argvPtr = instance.exports.wisp_alloc(args.length * 4 || 4);
  try {
    args.forEach((_, i) => dv().setUint32(argvPtr + i * 4, ptrs[3 + i], true));
    instance.exports.wisp_set_now(1234n);
    return instance.exports.wisp_run(ptrs[0], ptrs[1], ptrs[2], args.length, argvPtr);
  } finally {
    ptrs.forEach((ptr, i) => free(ptr, encoder.encode(strings[i]).length + 1));
    free(argvPtr, args.length * 4 || 4);
  }
}

function runJplan(environment, objects, source) {
  const environmentToken = wormholes.adopt(environment);
  const objectTokens = objects.map((object) => wormholes.adopt(object));
  const objectTokensPtr = instance.exports.wisp_alloc(
    objectTokens.length * 8 || 8,
  );
  const sourceBytes = encoder.encode(source);
  const sourcePtr = allocBytes(sourceBytes);
  try {
    objectTokens.forEach((token, i) =>
      dv().setBigUint64(objectTokensPtr + i * 8, token, true),
    );
    return instance.exports.wisp_jplan_run(
      environmentToken,
      objectTokensPtr,
      objectTokens.length,
      sourcePtr,
      sourceBytes.length,
    );
  } finally {
    free(objectTokensPtr, objectTokens.length * 8 || 8);
    free(sourcePtr, sourceBytes.length);
  }
}

function runJplanDispatch(environment, action, payload = "") {
  environment.pendingAction = action;
  environment.pendingPayload = payload;
  const environmentToken = wormholes.adopt(environment);
  const actionBytes = encoder.encode(action);
  const payloadBytes = encoder.encode(payload);
  const actionPtr = instance.exports.wisp_alloc(actionBytes.length || 1);
  const payloadPtr = instance.exports.wisp_alloc(payloadBytes.length || 1);
  u8().set(actionBytes, actionPtr);
  u8().set(payloadBytes, payloadPtr);
  try {
    return instance.exports.wisp_jplan_dispatch(
      environmentToken,
      actionPtr,
      actionBytes.length,
      payloadPtr,
      payloadBytes.length,
    );
  } finally {
    free(actionPtr, actionBytes.length || 1);
    free(payloadPtr, payloadBytes.length || 1);
  }
}

class FakeNode {
  constructor(tagName) {
    this.tagName = tagName;
    this.children = [];
    this.dataset = {};
    this.className = "";
    this.textContent = "";
    this.innerHTML = "";
    this.value = "";
    this.id = "";
    this.listeners = new Map();
  }

  append(...children) {
    for (const child of children) {
      if (child.tagName === "#fragment") this.children.push(...child.children);
      else this.children.push(child);
    }
  }

  replaceChildren(...children) {
    this.children = [];
    this.append(...children);
  }

  addEventListener(name, listener) {
    this.listeners.set(name, listener);
  }

  setAttribute(name, value) {
    this[name] = value;
  }

  querySelector(selector) {
    if (selector.startsWith("#") && this.id === selector.slice(1)) return this;
    for (const child of this.children) {
      const found = child.querySelector(selector);
      if (found) return found;
    }
    return null;
  }
}

function findTestId(node, testId) {
  if (!(node instanceof FakeNode)) {
    throw new Error(
      `JPLAN rendered a non-DOM value: ${node?.stack ?? node?.message ?? String(node)}`,
    );
  }
  if (node.dataset.testid === testId) return node;
  for (const child of node.children) {
    const found = findTestId(child, testId);
    if (found) return found;
  }
  return null;
}

function assert(condition, message) {
  if (!condition) throw new Error(message);
}

function written(path) {
  const count = Number(instance.exports.wisp_file_count());
  for (let i = 0; i < count; i++) {
    const p = readString(
      instance.exports.wisp_file_path_ptr(i),
      instance.exports.wisp_file_path_len(i),
    );
    if (p === path) return instance.exports.wisp_file_written(i) === 1;
  }
  return false;
}

function fileText(path) {
  const count = Number(instance.exports.wisp_file_count());
  for (let i = 0; i < count; i++) {
    const p = readString(
      instance.exports.wisp_file_path_ptr(i),
      instance.exports.wisp_file_path_len(i),
    );
    if (p !== path) continue;
    const ptr = instance.exports.wisp_file_data_ptr(i);
    const len = Number(instance.exports.wisp_file_data_len(i));
    return decoder.decode(u8().slice(ptr, ptr + len));
  }
  return null;
}

await load();

const boundaryErrorToken = jplanHost.imports().jplan_eval(0n, 0, 0, 0, 0);
const boundaryError = wormholes.get(boundaryErrorToken);
assert(boundaryError instanceof Error, "JPLAN boundary exception escaped WASM");
assert(boundaryError.message.includes("unknown environment token"),
  "JPLAN boundary exception lost its diagnostic");
wormholes.release(boundaryErrorToken);

const held = { kind: "js-object" };
const heldToken = wormholes.adopt(held);
instance.exports.wisp_wormhole_heap_new();
const heldSlot = instance.exports.wisp_wormhole_adopt(heldToken);
assert(wormholes.get(heldToken) === held, "wormhole lost adopted object");
instance.exports.wisp_wormhole_collect();
assert(wormholes.refCount(heldToken) === 1, "live wormhole was released");
const cloneSlot = instance.exports.wisp_wormhole_clone(heldSlot);
assert(wormholes.refCount(heldToken) === 2, "wormhole clone did not retain");
instance.exports.wisp_wormhole_drop(heldSlot);
instance.exports.wisp_wormhole_collect();
assert(wormholes.refCount(heldToken) === 1, "dead wormhole was not released");
instance.exports.wisp_wormhole_close(cloneSlot);
instance.exports.wisp_wormhole_close(cloneSlot);
assert(!wormholes.has(heldToken), "closed wormhole retained its JS object");

const teardownToken = wormholes.adopt({ kind: "heap-teardown" });
instance.exports.wisp_wormhole_adopt(teardownToken);
instance.exports.wisp_wormhole_heap_dispose();
assert(!wormholes.has(teardownToken), "heap teardown retained its JS object");

instance.exports.wisp_clear_files();
setFileRoot("files");
setInput("");
mount(
  "src/simple.plan",
  `"top-level"\n` +
    `(#bind Print (#pin (#law "Print" (Print x) ((#pin "R") ("Print" x)))))\n` +
    `(#bind main (#pin (#law "main" (main args) ((#pin "R") ("Print" "ok")))))\n`,
);
let rc = run("src", "simple", "main");
assert(rc === 0, `simple failed: ${errors()}`);
assert(output(1) === "ok", `Print stdout mismatch: ${output(1)}`);
assert(output(2).includes("top-level"), `top-level stderr missing: ${output(2)}`);

instance.exports.wisp_clear_files();
setFileRoot("reaver/src");
mount(
  "src/save1.plan",
  `(#bind Save (#pin (#law "Save" (Save x) ((#pin "B") ("Save" x)))))\n` +
    `(#bind prog (#pin (#law "prog" (prog args) 0)))\n` +
    `(Save prog)\n`,
);
rc = run("src", "save1");
const rootSnapshot = fileText("snap/root.plan");
assert(rc === 0, `Save failed: ${errors()}`);
assert(written("snap/root.plan"), "Save did not write snap/root.plan");
assert(rootSnapshot !== null && rootSnapshot.includes("@"), "Save root snapshot is empty");

instance.exports.wisp_clear_files();
setFileRoot("files");
mount(
  "snap/root.plan",
  `(#bind Output (#pin (#law "Output" (Output x) ((#pin "R") ("Output" x)))))\n` +
    `(#bind Input (#pin (#law "Input" (Input x) ((#pin "R") ("Input" x)))))\n` +
    `(#bind ReadFile (#pin (#law "ReadFile" (ReadFile x) ((#pin "R") ("ReadFile" x)))))\n` +
    `(#bind WriteFile (#pin (#law "WriteFile" (WriteFile p b) ((#pin "R") ("WriteFile" p b)))))\n` +
    `(#bind inside (#pin (#law "inside" (inside args) ((#pin "R") ("Output" ((#pin "R") ("ReadFile" "allowed.txt")))))))\n` +
    `(#bind escape (#pin (#law "escape" (escape args) ((#pin "R") ("Output" ((#pin "R") ("ReadFile" "../secret.txt")))))))\n` +
    `(#bind write (#pin (#law "write" (write args) ((#pin "R") ("WriteFile" "out.txt" ((#pin "R") ("Input" 64)))))))\n` +
    `(#bind read-written (#pin (#law "read-written" (read-written args) ((#pin "R") ("Output" ((#pin "R") ("ReadFile" "out.txt")))))))\n`,
);
mount("files/allowed.txt", "inside-ok");
mount("secret.txt", "outside-secret");
rc = run("snap", "root", "inside");
assert(rc === 0 && output(1) === "inside-ok", `ReadFile failed: ${output(1)} ${errors()}`);
rc = run("snap", "root", "escape");
assert(rc === 0 && !output(1).includes("outside-secret"), "ReadFile escaped root");
setInput("x");
rc = run("snap", "root", "write");
assert(rc === 0 && written("files/out.txt"), `WriteFile did not write: ${errors()}`);
setInput("");
rc = run("snap", "root", "read-written");
assert(rc === 0 && output(1) === "x", `written file did not persist: ${output(1)} ${errors()}`);

instance.exports.wisp_clear_files();
setFileRoot("");
mount("tests/plan/actors.plan", await readFile(resolve(repoRoot, "tests/plan/actors.plan"), "utf8"));
for (const [fn, want] of [
  ["ping", "hello-via-echo"],
  ["count", "3"],
  ["tryrecv", "tm"],
]) {
  rc = run("tests/plan", "actors", fn);
  assert(rc === 0, `${fn} failed: ${errors()}`);
  assert(output(1) === want, `${fn} stdout mismatch: ${output(1)}`);
}
rc = run("tests/plan", "actors", "stuck");
assert(rc !== 0 && errors().includes("deadlock"), "stuck did not report deadlock");

instance.exports.wisp_clear_files();
setFileRoot("reaver/src");
const browserBundle = JSON.parse(
  await readFile(resolve(wasmPath, "..", "reaver-src.json"), "utf8"),
);
for (const file of browserBundle.files)
  mount(
    file.path,
    decoder.decode(Buffer.from(file.base64, "base64")),
    BigInt(file.mtime || 0),
  );
const environment = {
  result: undefined,
  acceptResult(value) {
    this.result = value;
  },
};
const model = { value: 40, label: "π" };
rc = runJplan(
  environment,
  [model],
  `if (this !== environment) throw new Error("wrong this");
objects[0].value += 2;
return { value: objects[0].value, label: objects[0].label };`,
);
assert(rc === 0, `JPLAN demo failed: ${errors()}`);
assert(environment.result?.value === 42, "JPLAN result was not published");
assert(environment.result.label === "π", "JPLAN UTF-8 source/object mismatch");
assert(wormholes.size === 0, "JPLAN demo leaked wormhole table entries");

rc = runJplan(environment, [], `throw new TypeError("demo boom");`);
assert(rc === 0, `JPLAN Error result failed: ${errors()}`);
assert(environment.result instanceof TypeError, "JPLAN did not publish an Error value");
assert(environment.result.message === "demo boom", "JPLAN Error message mismatch");
assert(wormholes.size === 0, "JPLAN Error result leaked wormholes");

rc = runJplan(environment, [], "return 7;");
assert(rc === 0 && environment.result === 7, "JPLAN primitive result failed");
assert(wormholes.size === 0, "JPLAN primitive result leaked wormholes");

const document = {
  body: new FakeNode("body"),
  createElement: (tagName) => new FakeNode(tagName),
  createDocumentFragment: () => new FakeNode("#fragment"),
};
globalThis.document = document;
const uiEnvironment = {
  root: document.body,
  pendingAction: "",
  pendingPayload: "",
  dispatched: null,
  dispatch(action, payload) {
    this.dispatched = { action, payload };
  },
};
installJPlanUI(uiEnvironment);

rc = runJplanDispatch(uiEnvironment, "mount");
assert(rc === 0, `JPLAN Reaver mount failed: ${errors()}`);
assert(
  findTestId(document.body, "reaver-app") !== null,
  "Reaver did not instantiate the UI tree",
);
assert(
  findTestId(document.body, "status")?.textContent.includes("Reaver"),
  "Reaver status component was not rendered",
);
assert(
  findTestId(document.body, "sequence-grid") !== null &&
    findTestId(document.body, "reaver-score")?.value.includes(
      "(instrument atlas-01 sine C3",
    ),
  "Reaver did not render its score editor and step sequencer",
);
assert(wormholes.size === 0, "Reaver mount leaked wormholes");

findTestId(document.body, "seq-atlas-01-0").listeners.get("click")();
assert(
  uiEnvironment.dispatched.action === "toggle-step" &&
    uiEnvironment.dispatched.payload === "atlas-01:0",
  "Reaver did not wire a sequence step",
);
rc = runJplanDispatch(uiEnvironment, "toggle-step", "atlas-01:0");
assert(rc === 0, `JPLAN sequence step failed: ${errors()}`);
assert(
  uiEnvironment.state.nodes[0].pattern.startsWith(".") &&
    !findTestId(document.body, "seq-atlas-01-0").className.includes("hit") &&
    findTestId(document.body, "reaver-score").value.includes(
      "(instrument atlas-01 sine C3 0.82 ....x...x...x...)",
    ),
  "Reaver step edit did not round-trip into the score",
);

findTestId(document.body, "toggle-mashup").listeners.get("click")();
assert(
  uiEnvironment.dispatched.action === "toggle-mashup",
  "Reaver did not wire the audiovisual transport",
);
rc = runJplanDispatch(uiEnvironment, "toggle-mashup");
assert(rc === 0, `JPLAN mashup launch failed: ${errors()}`);
assert(
  uiEnvironment.state.mashupPlaying === true &&
    findTestId(document.body, "mashup-console").className.includes("live"),
  "Reaver did not launch the actor mashup",
);

findTestId(document.body, "stem-atlas-01").listeners.get("click")();
assert(
  uiEnvironment.dispatched.action === "toggle-stem" &&
    uiEnvironment.dispatched.payload === "atlas-01",
  "Reaver did not wire an actor stem",
);
rc = runJplanDispatch(uiEnvironment, "toggle-stem", "atlas-01");
assert(rc === 0, `JPLAN stem toggle failed: ${errors()}`);
assert(
  uiEnvironment.state.nodes[0].active === false &&
    !findTestId(document.body, "stem-atlas-01").className.includes("active"),
  "Reaver did not mute the actor stem",
);

rc = runJplanDispatch(uiEnvironment, "tempo-up");
assert(rc === 0 && uiEnvironment.state.bpm === 124, "JPLAN tempo did not advance");
rc = runJplanDispatch(uiEnvironment, "next-scene");
assert(
  rc === 0 && uiEnvironment.state.sceneIndex === 1,
  "JPLAN generative scene did not mutate",
);

const customScore = `;; compiled by the smoke test
(tempo 132)
(scene solar-consensus)
(instrument atlas-01 square D3 0.70 .x.x.x.x.x.x.x.x)
(instrument muse-07 sine A3 0.40 x...x...x...x...)
(instrument hermes-03 triangle D4 0.50 ..x...x...x...x.)
(instrument oracle-11 sawtooth F4 0.30 ....x.......x...)
(instrument forge-02 square A4 0.20 x.......x.......)
(instrument echo-09 sine D5 0.60 ...x...x...x...x)`;
rc = runJplanDispatch(uiEnvironment, "compile-score", customScore);
assert(rc === 0, `JPLAN Reaver score compile failed: ${errors()}`);
assert(
  uiEnvironment.state.bpm === 132 &&
    uiEnvironment.state.sceneIndex === 2 &&
    uiEnvironment.state.nodes[0].wave === "square" &&
    uiEnvironment.state.nodes[0].note === "D3" &&
    uiEnvironment.state.nodes[0].pattern === ".x.x.x.x.x.x.x.x" &&
    findTestId(document.body, "transcript").textContent.includes(
      "REAVER SCORE",
    ),
  "Reaver score did not compile into the live actor instruments",
);
rc = runJplanDispatch(
  uiEnvironment,
  "compile-score",
  "(instrument atlas-01 noise C3 1 x...............)",
);
assert(
  rc === 0 &&
    uiEnvironment.state.result instanceof Error &&
    findTestId(document.body, "transcript").textContent.includes(
      "REAVER SCORE ERROR",
    ),
  "Reaver did not publish a malformed score as an inspectable error",
);
assert(wormholes.size === 0, "Reaver mashup controls leaked wormholes");

findTestId(document.body, "deploy-swarm").listeners.get("click")();
assert(
  uiEnvironment.dispatched.action === "deploy-swarm",
  "Reaver did not wire the swarm deployment action",
);
rc = runJplanDispatch(uiEnvironment, "deploy-swarm");
assert(rc === 0, `JPLAN Reaver deployment failed: ${errors()}`);
assert(
  uiEnvironment.state.deployments === 18 &&
    findTestId(document.body, "transcript").textContent.includes("DEPLOY #0018"),
  "Reaver deployment did not advance and rerender the control plane",
);
assert(wormholes.size === 0, "Reaver deployment leaked wormholes");

const demoSource = findTestId(document.body, "source").value;
findTestId(document.body, "do-it").listeners.get("click")();
assert(
  uiEnvironment.dispatched.action === "do-it" &&
    uiEnvironment.dispatched.payload === demoSource,
  "Reaver did not wire the Do It event through its dispatch bridge",
);
rc = runJplanDispatch(uiEnvironment, "do-it", demoSource);
assert(rc === 0, `JPLAN Reaver Do It failed: ${errors()}`);
assert(uiEnvironment.state.counter.value === 1, "Reaver Do It did not mutate the model");
assert(
  findTestId(document.body, "result-kind").textContent === "object" &&
    findTestId(document.body, "result-properties").dataset.count === "5",
  "Reaver did not publish the Do It result",
);
assert(
  findTestId(document.body, "transcript").textContent.includes("counter is now 1"),
  "Reaver transcript did not receive environment.print",
);
assert(wormholes.size === 0, "Reaver Do It leaked wormholes");

// Exercise the browser entry point itself, including its WASI shims, queued
// dispatch bridge, packaged source bundle, and event listener.  The direct
// calls above intentionally remain lower-level runtime tests.
const bootstrapDocument = {
  body: new FakeNode("body"),
  createElement: (tagName) => new FakeNode(tagName),
  createDocumentFragment: () => new FakeNode("#fragment"),
};
globalThis.document = bootstrapDocument;
const realFetch = globalThis.fetch;
globalThis.fetch = async (input) => {
  const url = String(input);
  if (url.endsWith("/wisp.wasm"))
    return new Response(await readFile(wasmPath), {
      headers: { "content-type": "application/wasm" },
    });
  if (url.endsWith("/reaver-src.json"))
    return new Response(
      await readFile(resolve(wasmPath, "..", "reaver-src.json")),
      { headers: { "content-type": "application/json" } },
    );
  return realFetch(input);
};

const { createSerialDispatcher } = await import(
  new URL("./jplan.js?smoke", import.meta.url)
);

const queueEvents = [];
const queuedDispatch = createSerialDispatcher(async (action) => {
  queueEvents.push(action);
  if (action === "fail") throw new Error("expected dispatch failure");
  return action;
});
const failedDispatch = queuedDispatch("fail");
const recoveredDispatch = queuedDispatch("recover");
let dispatchRejected = false;
try {
  await failedDispatch;
} catch (error) {
  dispatchRejected = error.message === "expected dispatch failure";
}
assert(dispatchRejected, "JPLAN dispatch did not report the failing action");
assert(
  (await recoveredDispatch) === "recover" &&
    queueEvents.join(",") === "fail,recover",
  "JPLAN dispatch queue remained rejected after an action failed",
);

for (
  let i = 0;
  i < 200 && findTestId(bootstrapDocument.body, "reaver-app") === null;
  i++
)
  await new Promise((done) => setTimeout(done, 10));
assert(
  findTestId(bootstrapDocument.body, "reaver-app") !== null,
  `JPLAN browser bootstrap did not render: ${bootstrapDocument.body.textContent}`,
);

findTestId(bootstrapDocument.body, "seq-atlas-01-0").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("SEQUENCE · atlas-01 step 01 OFF")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  !findTestId(bootstrapDocument.body, "seq-atlas-01-0").className.includes(
    "hit",
  ) &&
    findTestId(bootstrapDocument.body, "reaver-score").value.includes(
      "(instrument atlas-01 sine C3 0.82 ....x...x...x...)",
    ),
  "JPLAN browser step sequencer did not update the Reaver score",
);

findTestId(bootstrapDocument.body, "reaver-score").value = customScore;
findTestId(bootstrapDocument.body, "compile-score").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("REAVER SCORE")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "reaver-score").value.includes(
    "(tempo 132)",
  ) &&
    findTestId(bootstrapDocument.body, "transcript").textContent.includes(
      "REAVER SCORE",
    ),
  "JPLAN browser score editor did not compile through the dispatch bridge",
);

findTestId(bootstrapDocument.body, "toggle-mashup").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("AV FABRIC · LIVE")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "mashup-console").className.includes("live") &&
    findTestId(bootstrapDocument.body, "transcript").textContent.includes(
      "AV FABRIC · LIVE",
    ),
  "JPLAN browser transport did not launch the actor mashup",
);

findTestId(bootstrapDocument.body, "stem-muse-07").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  if (
    !findTestId(bootstrapDocument.body, "stem-muse-07")?.className.includes(
      "active",
    )
  )
    break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  !findTestId(bootstrapDocument.body, "stem-muse-07").className.includes("active") &&
    findTestId(bootstrapDocument.body, "transcript").textContent.includes(
      "STEM · muse-07 MUTED",
    ),
  "JPLAN browser mixer did not mute an actor stem",
);

findTestId(bootstrapDocument.body, "next-scene").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("SCENE · ZERO-COPY DREAM")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent.includes(
    "SCENE · ZERO-COPY DREAM",
  ),
  "JPLAN browser scene mutation did not reroute the actor mesh",
);

findTestId(bootstrapDocument.body, "do-it").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("counter is now 1")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent.includes(
    "counter is now 1",
  ),
  "JPLAN browser bootstrap click did not dispatch and render",
);

findTestId(bootstrapDocument.body, "node-atlas-01").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("FOCUS · atlas-01")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent.includes(
    "FOCUS · atlas-01",
  ),
  "JPLAN topology node click did not focus an actor",
);

findTestId(bootstrapDocument.body, "deploy-swarm").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("DEPLOY #0018")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent.includes(
    "DEPLOY #0018",
  ),
  "JPLAN browser deployment click did not mutate the swarm",
);

findTestId(bootstrapDocument.body, "object-1").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  if (
    findTestId(bootstrapDocument.body, "object-1")?.className.includes(
      "selected",
    )
  )
    break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "object-1").className.includes("selected"),
  "JPLAN browser object selection did not rerender",
);

findTestId(bootstrapDocument.body, "inspect").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text.includes("Inspect")) break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent.includes("Inspect"),
  "JPLAN browser Inspect click did not dispatch and render",
);

findTestId(bootstrapDocument.body, "reset").listeners.get("click")();
for (let i = 0; i < 200; i++) {
  const text =
    findTestId(bootstrapDocument.body, "transcript")?.textContent ?? "";
  if (text === "workspace mounted by Reaver") break;
  await new Promise((done) => setTimeout(done, 10));
}
assert(
  findTestId(bootstrapDocument.body, "transcript").textContent ===
    "workspace mounted by Reaver",
  "JPLAN browser Reset click did not restore the workspace",
);
globalThis.fetch = realFetch;

// Verify >63-bit timestamps in Now/Stamp box cleanly without corrupting pl_val tags.
{
  instance.exports.wisp_clear_files();
  setFileRoot("files");
  const bigTs = (1n << 63n) + 42n;
  mount("files/hi.txt", "x", bigTs);
  mount(
    "src/bigts.plan",
    `(#bind main (#pin (#law "main" (main args)\n` +
      `  ((#pin "R") ("Print"\n` +
      `    ((#pin "B") ("If"\n` +
      `      ((#pin "B") ("Eq" ((#pin "R") ("Now" 0)) ((#pin "R") ("Stamp" "hi.txt"))))\n` +
      `      "ok" "bad")))))))\n`,
  );
  const strings = ["src", "bigts", "main"];
  const ptrs = strings.map(allocString);
  const argvPtr = instance.exports.wisp_alloc(4);
  try {
    instance.exports.wisp_set_now(bigTs);
    const bigRc = instance.exports.wisp_run(ptrs[0], ptrs[1], ptrs[2], 0, argvPtr);
    assert(bigRc === 0, `bigts failed: ${errors()}`);
    assert(output(1) === "ok", `bigts stdout mismatch: ${output(1)}`);
  } finally {
    ptrs.forEach((ptr, i) => free(ptr, encoder.encode(strings[i]).length + 1));
    free(argvPtr, 4);
  }
}

// Verify syncAudio cancels the previous animation loop instead of stacking RAF loops.
{
  const prevRaf = globalThis.requestAnimationFrame;
  const prevCancel = globalThis.cancelAnimationFrame;
  const prevAudio = globalThis.AudioContext;
  const scheduled = new Map();
  let nextRaf = 1;
  globalThis.requestAnimationFrame = (fn) => {
    const id = nextRaf++;
    scheduled.set(id, fn);
    return id;
  };
  globalThis.cancelAnimationFrame = (id) => {
    scheduled.delete(id);
  };
  globalThis.AudioContext = class FakeAudioContext {
    constructor() { this.currentTime = 0; this.destination = {}; }
    createGain() {
      return {
        gain: { value: 0, setTargetAtTime() {} },
        connect() {},
      };
    }
    createOscillator() {
      return {
        type: "sine",
        frequency: { value: 0, setTargetAtTime() {} },
        connect() {},
        start() {},
        stop() {},
      };
    }
    resume() {}
    close() {}
  };
  const prevDoc = globalThis.document;
  try {
    const rafDoc = {
      body: new FakeNode("body"),
      createElement(tag) {
        const node = new FakeNode(tag);
        if (tag === "canvas") {
          node.getContext = () => ({
            fillRect() {},
            beginPath() {},
            moveTo() {},
            lineTo() {},
            stroke() {},
            arc() {},
            fill() {},
          });
          node.getBoundingClientRect = () => ({ width: 200, height: 100 });
        }
        return node;
      },
      createDocumentFragment() {
        return new FakeNode("fragment");
      },
    };
    globalThis.document = rafDoc;
    const rafEnv = { root: rafDoc.body, dispatch() {} };
    installJPlanUI(rafEnv);
    rafEnv.handleAction("mount");
    rafEnv.handleAction("toggle-mashup");
    rafEnv.handleAction("tempo-up");
    rafEnv.handleAction("next-scene");
    rafEnv.handleAction("tempo-down");
    assert(
      scheduled.size === 1,
      `expected 1 active animation loop, got ${scheduled.size}`,
    );
    rafEnv.handleAction("toggle-mashup");
    assert(
      scheduled.size === 0,
      `expected 0 animation loops after stop, got ${scheduled.size}`,
    );
  } finally {
    globalThis.document = prevDoc;
    globalThis.requestAnimationFrame = prevRaf;
    globalThis.cancelAnimationFrame = prevCancel;
    globalThis.AudioContext = prevAudio;
  }
}

console.log("wisp browser smoke: OK");
