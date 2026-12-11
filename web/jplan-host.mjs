import { WormholeTable } from "./wormhole-table.mjs";
import { unavailableSiloImports } from "./silo-storage.mjs";

const decoder = new TextDecoder("utf-8", { fatal: true });

function thrownError(value) {
  if (value instanceof Error) return value;
  const error = new Error(String(value));
  error.cause = value;
  return error;
}

export class JPlanHost {
  constructor(memory, wormholes = new WormholeTable()) {
    this.memory = memory;
    this.wormholes = wormholes;
  }

  #resolve(token, label) {
    if (!this.wormholes.has(token))
      throw new Error(`JPLAN Eval received an unknown ${label} token`);
    return this.wormholes.get(token);
  }

  #eval(environmentToken, objectTokensPtr, objectCount, sourcePtr, sourceLen) {
    const environment = this.#resolve(environmentToken, "environment");
    if (
      environment === null ||
      (typeof environment !== "object" && typeof environment !== "function")
    )
      throw new TypeError("JPLAN Eval environment must be an object or function");

    const memory = this.memory();
    const view = new DataView(memory.buffer);
    const objects = [];
    for (let i = 0; i < objectCount; i++) {
      const token = view.getBigUint64(objectTokensPtr + i * 8, true);
      objects.push(this.#resolve(token, `object[${i}]`));
    }
    const source = decoder.decode(
      new Uint8Array(memory.buffer, sourcePtr, sourceLen),
    );
    let result;
    try {
      result = new Function(
        "environment",
        "objects",
        `"use strict";\n${source}`,
      ).call(environment, environment, objects);
    } catch (error) {
      result = thrownError(error);
    }
    return this.wormholes.adopt(result);
  }

  imports() {
    return {
      ...this.wormholes.imports(),
      ...unavailableSiloImports(),
      jplan_eval: (environmentToken, objectTokensPtr, objectCount, sourcePtr,
                   sourceLen) => {
        try {
          return this.#eval(
            environmentToken,
            objectTokensPtr,
            objectCount,
            sourcePtr,
            sourceLen,
          );
        } catch (error) {
          try {
            return this.wormholes.adopt(thrownError(error));
          } catch {
            return 0n;
          }
        }
      },
    };
  }
}
const CSS = `
:root{color-scheme:dark;--ink:#f3f7ff;--muted:#8492aa;--void:#05070c;--panel:#0d121ed9;--line:#9db1d92a;--mint:#75ffd4;--violet:#9a7cff;--blue:#4ca4ff;--coral:#ff7f93;--sun:#ffd166;font-family:Inter,ui-sans-serif,system-ui,sans-serif}*{box-sizing:border-box}body{margin:0;min-height:100vh;color:var(--ink);background:radial-gradient(circle at 15% 0,#4ca4ff2d,transparent 34rem),radial-gradient(circle at 90% 15%,#9a7cff29,transparent 30rem),var(--void)}button,textarea{font:inherit}.app-header{position:sticky;top:0;z-index:5;display:flex;justify-content:space-between;align-items:center;padding:18px clamp(20px,4vw,56px);border-bottom:1px solid var(--line);background:#05070cbb;backdrop-filter:blur(22px)}.brand{font-weight:800;letter-spacing:.16em;text-transform:uppercase}.subtitle,.muted{color:var(--muted);font:12px ui-monospace,monospace}.status{padding:8px 12px;border:1px solid #75ffd455;border-radius:999px;color:var(--mint);font:700 11px ui-monospace,monospace}.hero,.metrics,.av-shell,.workspace-grid{max-width:1500px;margin:auto;padding-left:clamp(20px,4vw,56px);padding-right:clamp(20px,4vw,56px)}.hero{display:grid;grid-template-columns:1.4fr .6fr;gap:50px;padding-top:70px;padding-bottom:32px}.hero h1{margin:0;font-size:clamp(3.2rem,7vw,7rem);line-height:.88;letter-spacing:-.07em}.hero h1 span{color:var(--mint)}.hero p{max-width:760px;color:#aab6ca;font-size:18px;line-height:1.6}.hero-rail{align-self:end;padding:24px;border-left:1px solid var(--line)}.metrics{display:grid;grid-template-columns:repeat(4,1fr);gap:10px;padding-bottom:18px}.metric,.window{border:1px solid var(--line);border-radius:16px;background:var(--panel);box-shadow:0 24px 70px #0005}.metric{padding:18px}.metric strong{display:block;margin-top:8px;font-size:30px}.titlebar{display:flex;justify-content:space-between;padding:12px 15px;border-bottom:1px solid var(--line);font:700 11px ui-monospace,monospace;letter-spacing:.1em;text-transform:uppercase}.av-shell{padding-bottom:18px}.av-console.live{border-color:#75ffd466;box-shadow:0 0 70px #75ffd416}.av-body{display:grid;grid-template-columns:1.5fr .7fr;min-height:430px}.av-visual{position:relative;min-height:430px;background:radial-gradient(circle,#9a7cff24,transparent 48%),#050811}.av-canvas{position:absolute;inset:0;width:100%;height:100%}.av-hud{position:absolute;inset:0;display:flex;justify-content:space-between;padding:24px;pointer-events:none}.scene-name{font-size:clamp(2rem,4vw,4rem);font-weight:800;text-transform:uppercase}.bpm{color:var(--mint);font:800 28px ui-monospace,monospace}.mixer{padding:16px;background:#0b101bcc}.stem-grid{display:grid;grid-template-columns:1fr 1fr;gap:8px}.stem,.action,.step,.object-row,.topology-node{color:var(--ink);border:1px solid var(--line);background:#ffffff0b;cursor:pointer}.stem{padding:11px;border-radius:9px;text-align:left;color:var(--muted)}.stem.active{color:var(--ink);border-color:var(--stem-color);box-shadow:inset 0 0 20px #ffffff08}.transport,.controls,.score-actions{display:flex;flex-wrap:wrap;gap:8px;margin-top:14px}.action{padding:9px 13px;border-radius:9px;font:700 11px ui-monospace,monospace}.action.primary{color:#06100d;border-color:var(--mint);background:var(--mint)}.action.violet{border-color:#9a7cff88;background:#9a7cff22}.score-console{margin-top:12px}.score-body{display:grid;grid-template-columns:minmax(320px,.72fr) minmax(560px,1.28fr)}.score-code{display:flex;flex-direction:column;border-right:1px solid var(--line)}.score-editor,.source{width:100%;min-height:280px;resize:vertical;padding:16px;color:#d8e6ff;border:0;outline:0;background:#070b13;font:13px/1.6 ui-monospace,monospace}.score-actions,.controls{margin:0;padding:11px;border-top:1px solid var(--line)}.sequence{padding:12px;overflow:auto}.sequence-row,.sequence-head{min-width:680px;display:grid;grid-template-columns:110px repeat(16,1fr);gap:5px;align-items:center}.sequence-head{color:var(--muted);font:10px ui-monospace,monospace;text-align:center}.sequence-row{margin-top:7px}.sequence-name{font:700 10px ui-monospace,monospace}.step{aspect-ratio:1;border-radius:5px}.step.hit{border-color:var(--step-color);background:color-mix(in srgb,var(--step-color) 28%,transparent)}.step.current{outline:1px solid white}.workspace-grid{display:grid;grid-template-columns:.75fr 1.5fr .9fr;gap:12px;padding-bottom:55px}.topology{grid-column:1/3}.mission{grid-column:3}.topology-stage{position:relative;min-height:360px;background:radial-gradient(circle,#4ca4ff1f,transparent 42%)}.topology-node{position:absolute;width:118px;transform:translate(-50%,-50%);padding:10px;border-radius:10px;text-align:left}.topology-node.focused{border-color:var(--mint)}.mission-body,.inspector-body{padding:16px}.objects{min-height:410px}.object-list{list-style:none;padding:8px;margin:0}.object-row{width:100%;padding:10px;margin-bottom:7px;border-radius:9px;text-align:left}.object-row.selected{border-color:#75ffd466;background:#75ffd416}.workspace{min-height:410px}.source{min-height:330px}.result-summary{padding:15px;border-bottom:1px solid var(--line)}.result-kind{color:var(--muted);text-transform:uppercase;font:12px ui-monospace,monospace}.properties{padding:8px;max-height:320px;overflow:auto}.property{display:flex;justify-content:space-between;gap:15px;padding:7px;border-bottom:1px solid var(--line);font:11px ui-monospace,monospace}.transcript{grid-column:1/-1}.transcript-output{min-height:170px;margin:0;padding:16px;color:#bdebdc;white-space:pre-wrap;font:12px/1.6 ui-monospace,monospace}@media(max-width:1000px){.hero,.av-body,.score-body{grid-template-columns:1fr}.metrics{grid-template-columns:1fr 1fr}.workspace-grid{grid-template-columns:1fr}.topology,.mission,.transcript{grid-column:1}.score-code{border-right:0}}@media(max-width:650px){.metrics{grid-template-columns:1fr}.hero{padding-top:42px}.hero h1{font-size:3.4rem}}
`;

const DEFAULT_SOURCE = `const counter = objects[0];
counter.value += counter.step;
environment.print('counter is now ' + counter.value);
return {
  thesis: 'Capabilities are the new API surface',
  signal: counter.value,
  moat: 'process-local wormholes',
  valuationMultiple: '∞',
  updatedAt: new Date(),
};`;

const DEFAULT_SCORE = `;; Reaver actor score — wave note gain 16-step pattern
(tempo 118)
(scene neural-dusk)
(instrument atlas-01 sine C3 0.82 x...x...x...x...)
(instrument muse-07 triangle G3 0.58 ..x...x...x...x.)
(instrument hermes-03 sawtooth C4 0.42 x.x.x.x.x.x.x.x.)
(instrument oracle-11 sine E4 0.52 ....x.......x...)
(instrument forge-02 square G4 0.28 x.......x.......)
(instrument echo-09 triangle C5 0.34 ...x...x...x...x)`;

function initialState(environment) {
  const counter = { value: 0, step: 1 };
  const workspace = { name: "JPLAN workspace", runs: 0 };
  const nodes = [
    ["atlas-01", "planner", 18, 23, 67, "#75ffd4", "sine", "C3", 130.81, .82, "x...x...x...x..."],
    ["muse-07", "synthesis", 78, 19, 42, "#9a7cff", "triangle", "G3", 196, .58, "..x...x...x...x."],
    ["hermes-03", "routing", 86, 65, 81, "#4ca4ff", "sawtooth", "C4", 261.63, .42, "x.x.x.x.x.x.x.x."],
    ["oracle-11", "simulation", 66, 82, 54, "#ff7f93", "sine", "E4", 329.63, .52, "....x.......x..."],
    ["forge-02", "execution", 31, 81, 73, "#ffd166", "square", "G4", 392, .28, "x.......x......."],
    ["echo-09", "memory", 11, 58, 36, "#8ce8ff", "triangle", "C5", 523.25, .34, "...x...x...x...x"],
  ].map(([id, role, x, y, load, color, wave, note, frequency, gain, pattern]) =>
    ({ id, role, x, y, load, active: true, color, wave, note, frequency, gain, pattern }));
  const scenes = [
    ["Neural dusk", "neural-dusk", "#75ffd4", "#4ca4ff", 1],
    ["Violet singularity", "violet-singularity", "#c2a8ff", "#8a4fff", 1.12246],
    ["Solar consensus", "solar-consensus", "#ffd166", "#ff7f93", .8909],
    ["Zero-copy dream", "zero-copy-dream", "#8ce8ff", "#75ffd4", 1.3348],
  ].map(([name, slug, accent, glow, ratio]) => ({ name, slug, accent, glow, ratio }));
  return {
    counter, workspace, nodes, scenes, sceneIndex: 0, bpm: 118,
    mashupPlaying: false, scoreRevision: 1, playhead: -1, selected: 0,
    result: undefined, renders: 0, focusedNode: null, autopilot: true,
    throughput: 12840, uptime: 99.97, deployments: 17,
    source: DEFAULT_SOURCE, score: DEFAULT_SCORE,
    transcript: ["workspace mounted by Reaver"],
    namedObjects: [
      { name: "counter", value: counter },
      { name: "workspace", value: workspace },
      { name: "document.body", value: environment.root },
    ],
  };
}

function shortValue(value) {
  if (value instanceof Error) return `${value.name}: ${value.message}`;
  if (typeof value === "string") return JSON.stringify(value);
  if (typeof value === "function") return `[Function ${value.name || "anonymous"}]`;
  if (typeof value === "symbol") return String(value);
  if (value === null || typeof value !== "object") return String(value);
  try {
    const json = JSON.stringify(value);
    return json && json.length <= 140 ? json : `[${Object.prototype.toString.call(value).slice(8, -1)}]`;
  } catch {
    return `[${Object.prototype.toString.call(value).slice(8, -1)}]`;
  }
}

function noteFrequency(note) {
  const semitones = { C: 0, D: 2, E: 4, F: 5, G: 7, A: 9, B: 11 };
  const letter = note[0], octave = Number(note.at(-1));
  const accidental = note.length === 3 ? note[1] : "";
  if (!(letter in semitones) || !Number.isInteger(octave) || octave < 0 || octave > 8 || !["", "#", "b"].includes(accidental))
    throw new Error(`invalid note ${note}`);
  const midi = (octave + 1) * 12 + semitones[letter] + (accidental === "#" ? 1 : accidental === "b" ? -1 : 0);
  return 440 * 2 ** ((midi - 69) / 12);
}

function formatScore(state) {
  return [
    ";; Reaver actor score — wave note gain 16-step pattern",
    `(tempo ${state.bpm})`, `(scene ${state.scenes[state.sceneIndex].slug})`,
    ...state.nodes.map((node) => `(instrument ${node.id} ${node.wave} ${node.note} ${node.gain.toFixed(2)} ${node.pattern})`),
  ].join("\n");
}

function parseScore(state, source) {
  let bpm = state.bpm, sceneIndex = state.sceneIndex;
  const nodes = state.nodes.map((node) => ({ ...node }));
  let instruments = 0;
  for (const [offset, raw] of source.split("\n").entries()) {
    const line = raw.trim();
    if (!line || line.startsWith(";;")) continue;
    if (line.startsWith("(tempo ") && line.endsWith(")")) {
      bpm = Number(line.slice(7, -1));
      if (!Number.isInteger(bpm) || bpm < 40 || bpm > 240) throw new Error(`line ${offset + 1}: tempo must be 40..240`);
      continue;
    }
    if (line.startsWith("(scene ") && line.endsWith(")")) {
      const slug = line.slice(7, -1).trim();
      sceneIndex = state.scenes.findIndex((scene) => scene.slug === slug);
      if (sceneIndex < 0) throw new Error(`line ${offset + 1}: unknown scene ${slug}`);
      continue;
    }
    if (line.startsWith("(instrument ") && line.endsWith(")")) {
      const words = line.slice(12, -1).split(/\s+/);
      if (words.length !== 5) throw new Error(`line ${offset + 1}: expected actor wave note gain pattern`);
      const [id, wave, note, gainText, pattern] = words;
      if (!["sine", "triangle", "sawtooth", "square"].includes(wave)) throw new Error(`line ${offset + 1}: unknown wave ${wave}`);
      const gain = Number(gainText);
      if (!Number.isFinite(gain) || gain < 0 || gain > 1) throw new Error(`line ${offset + 1}: gain must be 0..1`);
      if (pattern.length !== 16 || ![...pattern].every((step) => step === "x" || step === ".")) throw new Error(`line ${offset + 1}: pattern must contain 16 x/. steps`);
      const index = nodes.findIndex((node) => node.id === id);
      if (index < 0) throw new Error(`line ${offset + 1}: unknown actor ${id}`);
      nodes[index] = { ...nodes[index], wave, note, gain, frequency: noteFrequency(note), pattern };
      instruments++;
      continue;
    }
    throw new Error(`line ${offset + 1}: unknown Reaver score form`);
  }
  if (!instruments) throw new Error("score defines no instruments");
  return { bpm, sceneIndex, nodes, score: source, scoreRevision: state.scoreRevision + 1 };
}

function make(tag, className = "", text = "") {
  const out = document.createElement(tag);
  out.className = className;
  out.textContent = text;
  return out;
}

function titled(title, detail, className = "window") {
  const box = make("section", className);
  const bar = make("div", "titlebar");
  bar.append(make("span", "", title), make("span", "muted", detail));
  box.append(bar);
  return box;
}

function action(environment, label, name, payload = "", classes = "") {
  const out = make("button", `action ${classes}`.trim(), label);
  out.type = "button";
  out.dataset.testid = name;
  out.addEventListener("click", () => environment.dispatch(name, typeof payload === "function" ? payload() : payload));
  return out;
}

function render(environment) {
  const state = environment.state;
  const fragment = document.createDocumentFragment();
  const style = make("style");
  style.textContent = CSS;
  fragment.append(style);
  const app = make("div");
  app.dataset.testid = "reaver-app";

  const header = make("header", "app-header");
  const brand = make("div", "brand", "Wormhole Systems");
  brand.append(make("div", "subtitle", "Process-local intelligence fabric · JPLAN / Reaver"));
  const status = make("div", "status", "Live · Reaver kernel");
  status.dataset.testid = "status";
  header.append(brand, status);

  const hero = make("section", "hero");
  const pitch = make("div");
  const headline = make("h1", "", "Ship intelligence. ");
  headline.append(make("span", "", "Not infrastructure."));
  pitch.append(headline, make("p", "", "A live actor mesh where JavaScript capabilities become opaque PLAN values, orchestration is code, and the interface is emitted by the runtime itself."));
  const rail = make("aside", "hero-rail");
  rail.append(make("div", "muted", "CURRENT THESIS"), make("h2", "", "One runtime. Every environment."), action(environment, "Deploy swarm ↗", "deploy-swarm", "", "primary"), action(environment, "Toggle autopilot", "toggle-autopilot", "", "violet"));
  hero.append(pitch, rail);

  const metrics = make("section", "metrics");
  for (const [label, value] of [["Live actors", state.nodes.length], ["Inference events", state.throughput.toLocaleString()], ["Fabric uptime", `${state.uptime.toFixed(2)}%`], ["Swarm deploys", state.deployments]]) {
    const metric = make("div", "metric", label);
    metric.append(make("strong", "", String(value)));
    metrics.append(metric);
  }

  const avShell = make("section", "av-shell");
  const av = titled("Inter-actor audiovisual fabric", "six voices · generative canvas", `window av-console${state.mashupPlaying ? " live" : ""}`);
  av.dataset.testid = "mashup-console";
  const avBody = make("div", "av-body");
  const visual = make("div", "av-visual");
  const canvas = make("canvas", "av-canvas");
  canvas.id = "av-canvas";
  canvas.dataset.testid = "av-canvas";
  const hud = make("div", "av-hud");
  hud.append(make("div", "scene-name", state.scenes[state.sceneIndex].name), make("div", "bpm", `${state.bpm} BPM`));
  visual.append(canvas, hud);
  const mixer = make("aside", "mixer");
  mixer.append(make("h3", "", "Actor stem matrix"));
  const stems = make("div", "stem-grid");
  for (const node of state.nodes) {
    const stem = make("button", `stem${node.active ? " active" : ""}`, `${node.id}\n${node.wave} · ${node.frequency.toFixed(1)}hz`);
    stem.type = "button";
    stem.dataset.testid = `stem-${node.id}`;
    stem.setAttribute("style", `--stem-color:${node.color}`);
    stem.addEventListener("click", () => environment.dispatch("toggle-stem", node.id));
    stems.append(stem);
  }
  const transport = make("div", "transport");
  transport.append(action(environment, state.mashupPlaying ? "Silence mesh" : "Launch AV mesh", "toggle-mashup", "", "primary"), action(environment, "− BPM", "tempo-down"), action(environment, "+ BPM", "tempo-up"), action(environment, "Mutate scene ↗", "next-scene", "", "violet"));
  mixer.append(stems, transport);
  avBody.append(visual, mixer);
  av.append(avBody);

  const score = titled("Reaver instrument foundry", "write · compile · sequence", "window score-console");
  const scoreBody = make("div", "score-body");
  const scoreCode = make("div", "score-code");
  const scoreEditor = make("textarea", "score-editor");
  scoreEditor.id = "reaver-score";
  scoreEditor.dataset.testid = "reaver-score";
  scoreEditor.value = state.score;
  const scoreActions = make("div", "score-actions");
  scoreActions.append(action(environment, "Compile Reaver score", "compile-score", () => environment.root.querySelector("#reaver-score")?.value ?? "", "primary"), action(environment, "Evolve patterns", "evolve-pattern", "", "violet"), action(environment, "Clear", "clear-pattern"));
  scoreCode.append(scoreEditor, scoreActions);
  const sequence = make("div", "sequence");
  sequence.dataset.testid = "sequence-grid";
  const seqHead = make("div", "sequence-head");
  seqHead.append(make("span", "", "ACTOR / 1⁄16"));
  for (let i = 0; i < 16; i++) seqHead.append(make("span", "", String(i + 1).padStart(2, "0")));
  sequence.append(seqHead);
  for (const node of state.nodes) {
    const row = make("div", "sequence-row");
    row.append(make("div", "sequence-name", `${node.id}\n${node.note} · ${node.wave}`));
    for (let i = 0; i < 16; i++) {
      const step = make("button", `step${node.pattern[i] === "x" ? " hit" : ""}`);
      step.type = "button";
      step.dataset.testid = `seq-${node.id}-${i}`;
      step.dataset.seqStep = String(i);
      step.setAttribute("style", `--step-color:${node.color}`);
      step.addEventListener("click", () => environment.dispatch("toggle-step", `${node.id}:${i}`));
      row.append(step);
    }
    sequence.append(row);
  }
  scoreBody.append(scoreCode, sequence);
  score.append(scoreBody);
  avShell.append(av, score);

  const grid = make("main", "workspace-grid");
  const topology = titled("Actor topology", "wormhole fabric · live", "window topology");
  const stage = make("div", "topology-stage");
  for (const node of state.nodes) {
    const card = make("button", `topology-node${state.focusedNode === node.id ? " focused" : ""}`, `${node.id}\n${node.role} · ${node.load}% load`);
    card.type = "button";
    card.dataset.testid = `node-${node.id}`;
    card.setAttribute("style", `left:${node.x}%;top:${node.y}%`);
    card.addEventListener("click", () => environment.dispatch("focus-node", node.id));
    stage.append(card);
  }
  topology.append(stage);
  const mission = titled("Mission control", "series ∞", "window mission");
  const missionBody = make("div", "mission-body");
  missionBody.append(make("h2", "", state.autopilot ? "Autopilot is compounding." : "Human taste required."), make("p", "muted", `Focused actor: ${state.focusedNode || "mesh core"}`), action(environment, "Deploy intelligence", "deploy-swarm", "", "primary"), action(environment, "Flip autopilot", "toggle-autopilot", "", "violet"));
  mission.append(missionBody);

  const objects = titled("Named objects", "argument row", "window objects");
  const objectList = make("ul", "object-list");
  state.namedObjects.forEach((entry, index) => {
    const item = make("li");
    const row = make("button", `object-row${state.selected === index ? " selected" : ""}`, `${entry.name}\n${shortValue(entry.value)}`);
    row.type = "button";
    row.dataset.testid = `object-${index}`;
    row.addEventListener("click", () => environment.dispatch(["select-counter", "select-workspace", "select-root"][index], ""));
    item.append(row);
    objectList.append(item);
  });
  objects.append(objectList);

  const workspace = titled("Workspace", "JavaScript function body", "window workspace");
  const source = make("textarea", "source");
  source.id = "source";
  source.dataset.testid = "source";
  source.value = state.source;
  const controls = make("div", "controls");
  const sourceValue = () => environment.root.querySelector("#source")?.value ?? "";
  controls.append(action(environment, "Do It", "do-it", sourceValue, "primary"), action(environment, "Inspect", "inspect", sourceValue), action(environment, "Reset", "reset"));
  workspace.append(source, controls);

  const inspector = titled("Inspector", "result properties", "window inspector");
  const summary = make("div", "result-summary");
  const kind = make("div", "result-kind", state.result instanceof Error ? state.result.name : state.result === null ? "null" : typeof state.result);
  kind.dataset.testid = "result-kind";
  summary.append(kind, make("div", "", shortValue(state.result)));
  const properties = make("div", "properties");
  properties.dataset.testid = "result-properties";
  let keys = [];
  if (state.result !== null && (typeof state.result === "object" || typeof state.result === "function")) {
    try { keys = Reflect.ownKeys(state.result); } catch { keys = []; }
  }
  properties.dataset.count = String(keys.length);
  for (const key of keys) {
    const row = make("div", "property");
    let value = "<accessor>";
    try {
      const descriptor = Object.getOwnPropertyDescriptor(state.result, key);
      if (descriptor && "value" in descriptor) value = shortValue(descriptor.value);
    } catch (error) { value = `<unavailable: ${error}>`; }
    row.append(make("span", "", String(key)), make("span", "", value));
    properties.append(row);
  }
  inspector.append(summary, properties);

  const transcript = titled("Transcript", "temporary PLAN handles: 0", "window transcript");
  const transcriptOutput = make("pre", "transcript-output", state.transcript.join("\n"));
  transcriptOutput.dataset.testid = "transcript";
  transcript.append(transcriptOutput);
  grid.append(topology, mission, objects, workspace, inspector, transcript);

  app.append(header, hero, metrics, avShell, grid);
  fragment.append(app);
  environment.root.replaceChildren(fragment);
  state.renders++;
}

function disposeAudio(environment) {
  const audio = environment.audio;
  environment.audio = null;
  if (!audio) return;
  if (audio.timer) clearInterval(audio.timer);
  if (audio.raf && globalThis.cancelAnimationFrame) cancelAnimationFrame(audio.raf);
  for (const voice of audio.voices ?? []) {
    try { voice.osc.stop(); } catch {}
  }
  try { audio.context.close(); } catch {}
}

function syncAudio(environment) {
  const state = environment.state;
  const Audio = globalThis.AudioContext || globalThis.webkitAudioContext;
  if (!state.mashupPlaying) {
    disposeAudio(environment);
    return;
  }
  if (!environment.audio && Audio) {
    try {
      const context = new Audio();
      const master = context.createGain();
      master.gain.value = .9;
      master.connect(context.destination);
      const voices = state.nodes.map((node, index) => {
        const osc = context.createOscillator();
        const gain = context.createGain();
        const panner = context.createStereoPanner?.();
        osc.type = node.wave;
        osc.frequency.value = node.frequency;
        gain.gain.value = node.active ? .055 * node.gain : 0;
        osc.connect(gain);
        if (panner) { gain.connect(panner); panner.pan.value = -.85 + index * .34; panner.connect(master); }
        else gain.connect(master);
        osc.start();
        return { osc, gain, panner };
      });
      const audio = { context, master, voices, timer: 0, raf: 0 };
      audio.timer = setInterval(() => {
        const step = Math.floor(context.currentTime / (60 / state.bpm / 4)) % 16;
        if (step === state.playhead) return;
        state.playhead = step;
        voices.forEach((voice, index) => {
          const node = state.nodes[index];
          const hit = node.active && node.pattern[step] === "x";
          voice.osc.type = node.wave;
          voice.osc.frequency.setTargetAtTime(node.frequency * state.scenes[state.sceneIndex].ratio, context.currentTime, .02);
          voice.gain.gain.setTargetAtTime(hit ? .16 * node.gain : .0001, context.currentTime, hit ? .004 : .035);
        });
      }, 20);
      environment.audio = audio;
      context.resume?.();
    } catch (error) {
      state.mashupPlaying = false;
      state.transcript.push(`AUDIO ENGINE · ${error.message}`);
    }
  }
  const canvas = environment.root.querySelector("#av-canvas");
  if (!canvas || typeof canvas.getContext !== "function" || !globalThis.requestAnimationFrame) return;
  const context = canvas.getContext("2d");
  if (!context) return;
  const audio = environment.audio;
  if (!audio) return;
  if (audio.raf && globalThis.cancelAnimationFrame)
    cancelAnimationFrame(audio.raf);
  audio.raf = 0;
  const gen = (audio.rafGen = (audio.rafGen ?? 0) + 1);
  const draw = (time) => {
    if (environment.audio !== audio || audio.rafGen !== gen) return;
    const rect = canvas.getBoundingClientRect();
    canvas.width = Math.max(1, rect.width);
    canvas.height = Math.max(1, rect.height);
    const scene = state.scenes[state.sceneIndex];
    context.fillStyle = "#050811";
    context.fillRect(0, 0, canvas.width, canvas.height);
    state.nodes.forEach((node, index) => {
      const angle = time / 9000 + index * Math.PI * 2 / state.nodes.length;
      const radius = Math.min(canvas.width, canvas.height) * .32;
      const x = canvas.width / 2 + Math.cos(angle) * radius;
      const y = canvas.height / 2 + Math.sin(angle) * radius * .6;
      context.strokeStyle = node.color;
      context.beginPath(); context.moveTo(canvas.width / 2, canvas.height / 2); context.lineTo(x, y); context.stroke();
      context.fillStyle = node.active ? node.color : "#263040";
      context.beginPath(); context.arc(x, y, node.active ? 7 : 4, 0, Math.PI * 2); context.fill();
    });
    context.fillStyle = scene.accent;
    context.beginPath(); context.arc(canvas.width / 2, canvas.height / 2, 18 + 6 * Math.sin(time / 250), 0, Math.PI * 2); context.fill();
    if (environment.audio === audio && audio.rafGen === gen)
      audio.raf = requestAnimationFrame(draw);
  };
  audio.raf = requestAnimationFrame(draw);
}

function publish(state, result, label) {
  state.result = result;
  state.workspace.runs++;
  state.transcript.push(`${label} ← ${shortValue(result)}`);
}

function mutate(environment, actionName, payload) {
  const state = environment.state;
  if (actionName.startsWith("select-")) {
    state.selected = { "select-counter": 0, "select-workspace": 1, "select-root": 2 }[actionName];
    return;
  }
  switch (actionName) {
    case "deploy-swarm":
      state.deployments++; state.throughput += 420 + state.deployments * 7; state.uptime = Math.min(99.999, state.uptime + .003);
      state.nodes = state.nodes.map((node, i) => ({ ...node, load: 18 + ((node.load + 17 + i * 13 + state.deployments) % 78) }));
      state.focusedNode = state.nodes[state.deployments % state.nodes.length].id;
      state.result = { deployment: state.deployments, actors: state.nodes.length, events: state.throughput, authority: "process-local wormholes" };
      state.transcript.push(`DEPLOY #${String(state.deployments).padStart(4, "0")} · actor mesh converged in ${31 + state.deployments % 9}ms`);
      break;
    case "toggle-autopilot":
      state.autopilot = !state.autopilot; state.transcript.push(`AUTOPILOT · ${state.autopilot ? "engaged — compounding signal" : "paused — human taste online"}`); break;
    case "focus-node":
      state.focusedNode = payload; state.result = state.nodes.find((node) => node.id === payload); state.transcript.push(`FOCUS · ${payload} capability acquired through wormhole`); break;
    case "toggle-mashup":
      state.mashupPlaying = !state.mashupPlaying; state.result = { transport: state.mashupPlaying ? "playing" : "silent", scene: state.scenes[state.sceneIndex].name, bpm: state.bpm, voices: state.nodes.filter((node) => node.active).map((node) => node.id) };
      state.transcript.push(`AV FABRIC · ${state.mashupPlaying ? `LIVE — actors phase-locked at ${state.bpm} BPM` : "SILENCED — audio graph released"}`); break;
    case "tempo-down": state.bpm = Math.max(72, state.bpm - 6); state.scoreRevision++; state.score = formatScore(state); state.transcript.push(`TEMPO · ${state.bpm} BPM`); break;
    case "tempo-up": state.bpm = Math.min(168, state.bpm + 6); state.scoreRevision++; state.score = formatScore(state); state.transcript.push(`TEMPO · ${state.bpm} BPM`); break;
    case "next-scene": {
      state.sceneIndex = (state.sceneIndex + 1) % state.scenes.length; state.scoreRevision++; state.score = formatScore(state);
      const scene = state.scenes[state.sceneIndex]; state.result = { scene: scene.name, chromaticRatio: scene.ratio, palette: [scene.accent, scene.glow] };
      state.transcript.push(`SCENE · ${scene.name.toUpperCase()} routed across ${state.nodes.filter((node) => node.active).length} actors`); break;
    }
    case "toggle-stem": {
      state.nodes = state.nodes.map((node) => node.id === payload ? { ...node, active: !node.active } : node);
      const node = state.nodes.find((entry) => entry.id === payload); state.focusedNode = payload;
      state.result = { actor: payload, voice: node.wave, frequency: node.frequency, routed: node.active };
      state.transcript.push(`STEM · ${payload} ${node.active ? "ROUTED" : "MUTED"}`); break;
    }
    case "compile-score":
      try {
        Object.assign(state, parseScore(state, payload));
        state.result = { compiled: true, revision: state.scoreRevision, bpm: state.bpm, scene: state.scenes[state.sceneIndex].name, instruments: state.nodes };
        state.transcript.push(`REAVER SCORE · r${String(state.scoreRevision).padStart(2, "0")} compiled — ${state.nodes.length} instruments`);
      } catch (error) { state.score = payload; state.result = error; state.transcript.push(`REAVER SCORE ERROR · ${error.message}`); }
      break;
    case "toggle-step": {
      const colon = payload.lastIndexOf(":"), id = payload.slice(0, colon), index = Number(payload.slice(colon + 1));
      state.nodes = state.nodes.map((node) => {
        if (node.id !== id || !Number.isInteger(index) || index < 0 || index > 15) return node;
        const steps = [...node.pattern]; steps[index] = steps[index] === "x" ? "." : "x"; return { ...node, pattern: steps.join("") };
      });
      state.scoreRevision++; state.score = formatScore(state); const node = state.nodes.find((entry) => entry.id === id);
      state.result = { actor: id, step: index + 1, hit: node?.pattern[index] === "x", pattern: node?.pattern };
      state.transcript.push(`SEQUENCE · ${id} step ${String(index + 1).padStart(2, "0")} ${node?.pattern[index] === "x" ? "ON" : "OFF"}`); break;
    }
    case "evolve-pattern":
      state.nodes = state.nodes.map((node, i) => { const shift = (i * 2 + state.scoreRevision) % 16 || 1; return { ...node, pattern: node.pattern.slice(shift) + node.pattern.slice(0, shift) }; });
      state.scoreRevision++; state.score = formatScore(state); state.transcript.push(`SEQUENCE · EVOLVED r${String(state.scoreRevision).padStart(2, "0")} — deterministic phase mutation`); break;
    case "clear-pattern":
      state.nodes = state.nodes.map((node) => ({ ...node, pattern: "................" })); state.scoreRevision++; state.score = formatScore(state); state.transcript.push("SEQUENCE · all actor events cleared"); break;
    case "do-it": {
      state.source = payload;
      let result;
      try { result = new Function("environment", "objects", `"use strict";\n${payload}`).call(environment, environment, [state.namedObjects[state.selected].value]); }
      catch (error) { result = error; }
      publish(state, result, "Do It"); break;
    }
    case "inspect": publish(state, state.namedObjects[state.selected].value, "Inspect"); break;
    default: state.transcript.push(`unknown Reaver action: ${actionName}`);
  }
}

export function installJPlanUI(environment) {
  environment.shortValue = shortValue;
  environment.audio = null;
  environment.print = (value) => environment.state.transcript.push(String(value));
  environment.handleAction = (actionName, payload = "") => {
    if (actionName === "mount" || actionName === "reset") {
      disposeAudio(environment);
      environment.state = initialState(environment);
    } else {
      if (!environment.state) throw new Error("JPLAN workspace is not mounted");
      mutate(environment, actionName, payload);
    }
    render(environment);
    syncAudio(environment);
    return environment;
  };
  return environment;
}
