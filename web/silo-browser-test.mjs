import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { resolve } from "node:path";

const playwright = await import(process.env.ENKI_PLAYWRIGHT_MODULE ?? "playwright");
const wasm = resolve(process.env.ENKI_WASM_BROWSER ??
  "build/wasm/browser/wisp.wasm");
const server = spawn(process.execPath, [
  "web/wisp-devserver.mjs",
  "--host", "127.0.0.1",
  "--port", "0",
  "--root", "web",
  "--wasm", wasm,
], { stdio: ["ignore", "pipe", "pipe"] });

async function serverOrigin() {
  return new Promise((resolveOrigin, reject) => {
    let stdout = "";
    let stderr = "";
    const timeout = setTimeout(() => {
      reject(new Error(`browser test server did not start: ${stdout}${stderr}`));
    }, 10_000);
    server.stdout.on("data", (chunk) => {
      stdout += chunk;
      const match = stdout.match(/Wisp browser devserver: (http:\/\/[^\s]+\/)/);
      if (!match) return;
      clearTimeout(timeout);
      resolveOrigin(match[1]);
    });
    server.stderr.on("data", (chunk) => { stderr += chunk; });
    server.on("exit", (code) => {
      clearTimeout(timeout);
      reject(new Error(`browser test server exited ${code}: ${stdout}${stderr}`));
    });
  });
}

async function stopServer() {
  if (server.exitCode !== null) return;
  server.kill("SIGTERM");
  await new Promise((resolveExit) => server.once("exit", resolveExit));
}

let browser;
try {
  const origin = await serverOrigin();
  browser = await playwright.chromium.launch({ headless: true });
  const page = await browser.newPage();
  const browserErrors = [];
  page.on("console", (message) => {
    if (message.type() === "error") browserErrors.push(message.text());
  });
  page.on("pageerror", (error) => browserErrors.push(String(error)));

  await page.goto(`${origin}silo-smoke.html`);
  await page.waitForFunction(() => {
    const text = document.querySelector("#status")?.textContent ?? "";
    return text.startsWith("PASS ") || text.startsWith("FAIL ");
  }, null, { timeout: 110_000 });
  const result = await page.locator("#status").textContent();
  assert.match(result, /^PASS .* faults=5$/,
    browserErrors.length === 0 ? result : browserErrors.join("\n"));
  console.log(`silo browser tests: ${result}`);
} finally {
  await browser?.close();
  await stopServer();
}
