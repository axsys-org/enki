#!/usr/bin/env node

import {
  chmod,
  cp,
  mkdir,
  mkdtemp,
  readFile,
  readdir,
  rm,
  stat,
  writeFile,
} from "node:fs/promises";
import { tmpdir } from "node:os";
import { basename, dirname, join, resolve } from "node:path";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const repoRoot = resolve(here, "..");
const [
  wispArg = "build/debug/bin/wisp",
  reaverArg = "reaver/src",
  outArg = "build/jplan-demo",
] = process.argv.slice(2);
const wisp = resolve(repoRoot, wispArg);
const reaver = resolve(repoRoot, reaverArg);
const source = resolve(here, "jplan-demo.rvr");
const outDir = resolve(repoRoot, outArg);
const outRoot = join(outDir, "jplan-demo.plan");
const outDispatch = join(outDir, "jplan-demo-dispatch.plan");
const outSnap = join(outDir, "jplan-demo-snap");

const temp = await mkdtemp(join(tmpdir(), "enki-jplan-"));
const work = join(temp, "src");

function run(args, options = {}) {
  return spawnSync(wisp, args, {
    cwd: work,
    encoding: "utf8",
    maxBuffer: 64 * 1024 * 1024,
    ...options,
  });
}

async function makeWritable(path) {
  const info = await stat(path);
  await chmod(path, info.mode | 0o200);
  if (!info.isDirectory()) return;
  for (const entry of await readdir(path))
    await makeWritable(join(path, entry));
}

try {
  await cp(reaver, work, { recursive: true });
  await makeWritable(work);
  await mkdir(join(work, "snap"), { recursive: true });
  await cp(source, join(work, "reaver", "jplan-demo.rvr"));

  // Current Wisp intentionally requires an installed compiler PIN to have a
  // stable Silo hash. This build-only path emits portable text snapshots, so
  // keep Reaver on the interpreter while producing the demo closure.
  const reaverPlanPath = join(work, "plan", "reaver.plan");
  const reaverPlan = await readFile(reaverPlanPath, "utf8");
  const installForm = "(bplan (Install compiler))";
  const compilerInstall = "((#pin \"B\") (\"Install\" compile))";
  const resumeInstall = "(Seq (Install compile)\n    (repl";
  if (!reaverPlan.includes(installForm) ||
      !reaverPlan.includes(compilerInstall) ||
      !reaverPlan.includes(resumeInstall))
    throw new Error("Reaver compiler installation form was not found");
  await writeFile(
    reaverPlanPath,
    reaverPlan
      .replace(installForm, "")
      .replace(compilerInstall, "")
      .replace(resumeInstall, "(Seq 0\n    (repl"),
    "utf8",
  );

  const boot = run([
    "--text-hash",
    "--file-root",
    work,
    join(work, "plan"),
    "reaver",
    "main",
  ]);
  if (boot.status !== 0)
    throw new Error(`could not boot Reaver:\n${boot.stderr || boot.stdout}`);

  const compileInput = `(#bind demo (#module jplan-demo))
(#import demo)
(Seq (Save (Pin main)) (Seq (Save (Pin dispatch)) (Recv 0)))
`;
  const compile = run(
    ["--text-hash", "--file-root", work, "snap", "root", "_"],
    { input: compileInput },
  );
  if (compile.status !== 1 || !compile.stderr.includes("deadlock"))
    throw new Error(
      `Reaver compilation did not stop at the snapshot barrier:\n${compile.stderr || compile.stdout}`,
    );

  const rootLines = (await readFile(join(work, "snap", "root.plan"), "utf8"))
    .trim()
    .split("\n");
  const rootHashes = rootLines.slice(-2).map((line) =>
    line.match(/^@([1-9A-HJ-NP-Za-km-z]+)$/)?.[1],
  );
  if (rootHashes.some((hash) => !hash))
    throw new Error("Reaver did not save both JPLAN entry pins");

  const closure = new Map();
  const pending = [...rootHashes];
  while (pending.length > 0) {
    const hash = pending.pop();
    if (closure.has(hash)) continue;
    const text = await readFile(join(work, "snap", `${hash}.plan`), "utf8");
    closure.set(hash, text);
    for (const match of text.matchAll(
      /^@([1-9A-HJ-NP-Za-km-z]+)(?:\s|$)/gm,
    ))
      pending.push(match[1]);
  }

  const mainHash = rootHashes.find((hash) => closure.get(hash).includes('#law "main"'));
  const dispatchHash = rootHashes.find((hash) => closure.get(hash).includes('#law "dispatch"'));
  if (!mainHash || !dispatchHash)
    throw new Error("saved JPLAN roots are not main and dispatch functions");

  await rm(outDir, { recursive: true, force: true });
  await mkdir(outSnap, { recursive: true });
  for (const [hash, text] of [...closure].sort(([a], [b]) =>
    a.localeCompare(b),
  ))
    await writeFile(join(outSnap, `${hash}.plan`), text, "utf8");
  await writeFile(outRoot, `@${mainHash}\n`, "utf8");
  await writeFile(outDispatch, `@${dispatchHash}\n`, "utf8");

  const generated = (await readdir(outSnap)).length;
  console.log(
    `compiled ${basename(source)} to ${basename(outRoot)} with ${generated} snapshot pins`,
  );
} finally {
  await rm(temp, { recursive: true, force: true });
}
