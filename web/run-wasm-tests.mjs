#!/usr/bin/env node

import {readdir, readFile, stat} from "node:fs/promises";
import {relative, resolve} from "node:path";
import {WASI} from "node:wasi";

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]);

async function collectTests(input, tests) {
  const path = resolve(input);
  const info = await stat(path);
  if (info.isDirectory()) {
    const entries = await readdir(path);
    for (const entry of entries)
      await collectTests(resolve(path, entry), tests);
    return;
  }

  if (!info.isFile() || path.endsWith(".d") || path.endsWith(".o"))
    return;
  const bytes = await readFile(path);
  if (bytes.subarray(0, WASM_MAGIC.length).equals(WASM_MAGIC))
    tests.push({path, bytes});
}

function importsFor(module, wasi, path) {
  const imports = wasi.getImportObject();
  for (const entry of WebAssembly.Module.imports(module)) {
    if (entry.module === "wasi_snapshot_preview1")
      continue;
    if (entry.module !== "enki" || entry.kind !== "function")
      throw new Error(
        `${path}: unsupported ${entry.kind} import ${entry.module}.${entry.name}`,
      );
    imports.enki ??= {};
    imports.enki[entry.name] = () => {
      throw new Error(
        `${path}: test called unavailable host import enki.${entry.name}`,
      );
    };
  }
  return imports;
}

async function runTest(test) {
  const module = await WebAssembly.compile(test.bytes);
  const wasi = new WASI({
    version: "preview1",
    args: [test.path],
    env: {},
    returnOnExit: true,
  });
  const instance = await WebAssembly.instantiate(
    module,
    importsFor(module, wasi, test.path),
  );
  return wasi.start(instance);
}

if (process.argv.length < 3)
  throw new Error("usage: run-wasm-tests.mjs PATH...");

const tests = [];
for (const input of process.argv.slice(2))
  await collectTests(input, tests);
tests.sort((left, right) => left.path.localeCompare(right.path));
if (tests.length === 0)
  throw new Error("no WASM test binaries found");

let failures = 0;
for (const test of tests) {
  const label = relative(process.cwd(), test.path);
  console.error(`[wasm-test-runner] ${label}`);
  try {
    const status = await runTest(test);
    if (status !== 0) {
      console.error(`[wasm-test-runner] ${label} exited ${status}`);
      failures++;
    }
  } catch (error) {
    console.error(`[wasm-test-runner] ${label} failed:`, error);
    failures++;
  }
}

if (failures !== 0) {
  const noun = failures === 1 ? "binary" : "binaries";
  throw new Error(`${failures} WASM test ${noun} failed`);
}
console.error(`[wasm-test-runner] ${tests.length} binaries passed`);
