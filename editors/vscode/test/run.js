#!/usr/bin/env node
// Headless unit tests for the extension's hover/definition providers: run with
//   node editors/vscode/test/run.js
// The `vscode` module is replaced by test/stub/vscode.js; module headers resolve against
// test/fixtures (a generic `lab.sensor` user package pinning the token-module shape:
// descriptor struct + optional-returning opener + closer).
"use strict";

const path = require("path");
const Module = require("module");

// Route require("vscode") to the stub BEFORE loading the extension.
const stub = require("./stub/vscode.js");
const origLoad = Module._load;
Module._load = function (request, parent, isMain) {
  if (request === "vscode") return stub;
  return origLoad.call(this, request, parent, isMain);
};

const HERE = __dirname;
const EXT = path.dirname(HERE);
const FIXTURES = path.join(HERE, "fixtures");
stub.workspace._folders = [{ uri: { fsPath: FIXTURES } }];

const ext = require(path.join(EXT, "extension.js"));
ext.loadDb({ extensionPath: EXT });

// ---- a fake TextDocument over a .purr buffer -----------------------------------------
function makeDoc(text, fsPath) {
  const lines = text.split(/\r?\n/);
  return {
    languageId: "cheatah",
    version: 1,
    isClosed: false,
    uri: { fsPath, scheme: "file", toString: () => "file://" + fsPath },
    getText(range) {
      if (!range) return text;
      const lt = lines[range.start.line] || "";
      return lt.slice(range.start.character, range.end.character);
    },
    lineCount: lines.length,
    lineAt: (line) => ({ text: lines[line] || "" }),
    getWordRangeAtPosition(position, regex) {
      const lineText = lines[position.line] || "";
      const re = new RegExp(regex.source, "g");
      let m;
      while ((m = re.exec(lineText)) !== null) {
        if (m.index <= position.character && position.character <= m.index + m[0].length) {
          return new stub.Range(position.line, m.index, position.line, m.index + m[0].length);
        }
        if (m.index > position.character) break;
      }
      return undefined;
    },
  };
}

// Position of the Nth occurrence of `needle` in `text` (1-based), as a stub Position.
function at(text, needle, occurrence = 1) {
  const lines = text.split(/\r?\n/);
  let seen = 0;
  for (let i = 0; i < lines.length; i++) {
    let from = 0;
    for (;;) {
      const idx = lines[i].indexOf(needle, from);
      if (idx === -1) break;
      seen += 1;
      if (seen === occurrence) return new stub.Position(i, idx + 1);
      from = idx + 1;
    }
  }
  throw new Error(`fixture text is missing occurrence ${occurrence} of "${needle}"`);
}

// ---- the .purr program under test ----------------------------------------------------
const PURR = `import io
import lab.sensor as sensor

let count = 0
let dev = sensor.open_sensor(sensor.SensorDesc({
    .streaming = true,
    .tag_count = count,
}))
if dev.has_value() == false {
    io.print("no sensor")
} else {
    let d = dev.value()
    io.print(d.handle)
    sensor.close_sensor(d)
}
`;
const DOC = makeDoc(PURR, path.join(FIXTURES, "program.purr"));
const HDR = path.join(FIXTURES, "lab", "sensor", "sensor.hpp");
const hdrText = require("fs").readFileSync(HDR, "utf8");
const hdrLineOf = (needle) => hdrText.split(/\r?\n/).findIndex((l) => l.includes(needle));

// ---- tiny checker ---------------------------------------------------------------------
let failures = 0;
function check(name, fn) {
  try {
    fn();
    console.log(`  PASS ${name}`);
  } catch (e) {
    failures += 1;
    console.log(`  FAIL ${name}: ${e.message}`);
  }
}
function hoverText(pos) {
  const h = ext.hoverProvider.provideHover(DOC, pos);
  if (!h) return null;
  const c = h.contents;
  return (Array.isArray(c) ? c : [c]).map((x) => (x && x.value) || String(x)).join("\n");
}
function defAt(pos) {
  return ext.definitionProvider.provideDefinition(DOC, pos);
}
function expectHover(name, needlePos, mustContain) {
  check(`hover ${name}`, () => {
    const t = hoverText(needlePos);
    if (!t) throw new Error("no hover");
    for (const s of mustContain) {
      if (!t.includes(s)) throw new Error(`hover lacks "${s}" — got:\n${t.slice(0, 400)}`);
    }
  });
}
function expectDef(name, needlePos, file, line) {
  check(`definition ${name}`, () => {
    const d = defAt(needlePos);
    if (!d) throw new Error("no definition");
    const uri = d.uri || (d[0] && d[0].uri);
    const got = uri && uri.fsPath;
    if (got !== file) throw new Error(`lands in ${got}, want ${file}`);
    if (line != null) {
      const gotLine = (d.range && d.range.start.line) != null ? d.range.start.line : d.pos.line;
      if (gotLine !== line) throw new Error(`lands on line ${gotLine}, want ${line}`);
    }
  });
}

console.log("== extension provider tests (lab.sensor fixture) ==");

// 1. A module function call: `sensor.open_sensor(…)`.
expectHover("module fn open_sensor", at(PURR, "open_sensor"),
  ["open_sensor", "Open the first available sensor"]);
expectDef("module fn open_sensor", at(PURR, "open_sensor"),
  HDR, hdrLineOf("inline std::optional<Sensor> open_sensor"));

// 2. A struct constructed in a nested call: `sensor.SensorDesc({ … })`.
expectHover("module struct SensorDesc", at(PURR, "SensorDesc"),
  ["SensorDesc"]);
expectDef("module struct SensorDesc", at(PURR, "SensorDesc"),
  HDR, hdrLineOf("struct SensorDesc {"));

// 3. Optional methods on the opener's result: `dev.value()` / `dev.has_value()`.
expectHover("optional dev.value()", at(PURR, "value", 2),
  ["Sensor"]);
expectDef("optional dev.value()", at(PURR, "value", 2),
  HDR, hdrLineOf("struct Sensor {"));
expectHover("optional dev.has_value()", at(PURR, "has_value"),
  ["Sensor"]);

// 4. The closer, taking the unwrapped value: `sensor.close_sensor(d)`.
expectHover("module fn close_sensor", at(PURR, "close_sensor"),
  ["close_sensor", "Close an open sensor"]);
expectDef("module fn close_sensor", at(PURR, "close_sensor"),
  HDR, hdrLineOf("inline void close_sensor"));

// 5. A designated-init field inside the nested constructor: `.streaming = true`.
expectHover("designated-init field .streaming", at(PURR, "streaming"),
  ["streaming", "Stream continuously"]);
expectDef("designated-init field .streaming", at(PURR, "streaming"),
  HDR, hdrLineOf("bool streaming"));

// 6. A field of the unwrapped value: `d.handle` (d = dev.value()).
expectHover("unwrapped field d.handle", at(PURR, "handle"),
  ["handle"]);

// 7. MISS-THEN-CREATE: a header that appears AFTER the first (failed) lookup must resolve on the
// very next request — negative results are never cached (the stale-cache class of "no popup").
check("miss-then-create is not cached", () => {
  const os = require("os");
  const fs = require("fs");
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "cheatah-ext-test-"));
  try {
    stub.workspace._folders = [{ uri: { fsPath: tmp } }];
    if (ext.resolveModuleHeader("latemod") != null) throw new Error("resolved before creation");
    fs.mkdirSync(path.join(tmp, "latemod"));
    fs.writeFileSync(path.join(tmp, "latemod", "latemod.hpp"), "namespace cheatah { }\n");
    const got = ext.resolveModuleHeader("latemod");
    if (got !== path.join(tmp, "latemod", "latemod.hpp")) throw new Error(`still unresolved: ${got}`);
  } finally {
    stub.workspace._folders = [{ uri: { fsPath: FIXTURES } }];
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

// 8. ANCESTOR ROOTS: with the workspace pointing somewhere unrelated, a document INSIDE the
// package tree still resolves its module — the document's own ancestors are import roots,
// exactly like purrc treats the source tree.
check("document-ancestor roots resolve without a workspace", () => {
  const os = require("os");
  stub.workspace._folders = [{ uri: { fsPath: os.tmpdir() } }];
  ext._resetResolverCaches(); // a warm cache must not mask the root walk
  try {
    const t = hoverText(at(PURR, "open_sensor"));
    if (!t || !t.includes("Open the first available sensor")) {
      throw new Error(`no hover via ancestor roots — got: ${t && t.slice(0, 120)}`);
    }
  } finally {
    stub.workspace._folders = [{ uri: { fsPath: FIXTURES } }];
  }
});

// ---- from-import + interface: cheatah's `import Sym1, Sym2 from module` form --------------------
// The app imports RE-EXPORTED symbols from `pkg.textlex`. The tail (`textlex`) deliberately does NOT
// map to the physical file (pkg/text/lexer.purr) — resolution is by symbol UNDER the package, the
// re-exported-submodule scenario. Source-first: StrText/scan resolve to the .purr; a header-only helper (kind_name)
// and a concept (Drawable, a cheatah interface) fall through to the generated header.
const fs = require("fs");
function hoverTextOn(doc, pos) {
  const h = ext.hoverProvider.provideHover(doc, pos);
  if (!h) return null;
  const c = h.contents;
  return (Array.isArray(c) ? c : [c]).map((x) => (x && x.value) || String(x)).join("\n");
}
function expectDefOn(name, doc, needlePos, file, line) {
  check(`definition ${name}`, () => {
    const d = ext.definitionProvider.provideDefinition(doc, needlePos);
    if (!d) throw new Error("no definition");
    const uri = d.uri || (d[0] && d[0].uri);
    const got = uri && uri.fsPath;
    if (got !== file) throw new Error(`lands in ${got}, want ${file}`);
    if (line != null) {
      const gotLine = (d.range && d.range.start.line) != null ? d.range.start.line : d.pos.line;
      if (gotLine !== line) throw new Error(`lands on line ${gotLine}, want ${line}`);
    }
  });
}
function expectHoverOn(name, doc, needlePos, mustContain) {
  check(`hover ${name}`, () => {
    const t = hoverTextOn(doc, needlePos);
    if (!t) throw new Error("no hover");
    for (const s of mustContain) if (!t.includes(s)) throw new Error(`hover lacks "${s}" — got:\n${t.slice(0, 400)}`);
  });
}

console.log("== from-import + interface tests (pkg.textlex fixture) ==");

const APP = `import StrText, scan, kind_name from pkg.textlex
import Drawable from pkg.shapes

let x = scan(StrText({ .s = "hi" }))
`;
const APPDOC = makeDoc(APP, path.join(FIXTURES, "app.purr"));
const PKG_PURR = path.join(FIXTURES, "pkg", "text", "lexer.purr");
const PKG_GEN = path.join(FIXTURES, "pkg", "text", "lexer.gen.hpp");
const purrText = fs.readFileSync(PKG_PURR, "utf8");
const genText = fs.readFileSync(PKG_GEN, "utf8");
const purrLineOf = (needle) => purrText.split(/\r?\n/).findIndex((l) => l.includes(needle));
const genLineOf = (needle) => genText.split(/\r?\n/).findIndex((l) => l.includes(needle));

// A from-imported struct & function → their .purr definitions (source-first), on their usage sites.
expectDefOn("from-import struct StrText → .purr", APPDOC, at(APP, "StrText", 2),
  PKG_PURR, purrLineOf("struct StrText"));
expectDefOn("from-import fn scan → .purr", APPDOC, at(APP, "scan", 2),
  PKG_PURR, purrLineOf("fn scan"));
expectHoverOn("from-import hover scan", APPDOC, at(APP, "scan", 2),
  ["scan", "Scan a TextSource"]);
expectHoverOn("from-import hover StrText", APPDOC, at(APP, "StrText", 2), ["StrText"]);

// A header-only helper (no .purr definition) → the generated header (fallback), resolved by FIRST
// segment through the umbrella's #include — proving the tail need not map to a file.
expectDefOn("from-import header-only kind_name → .gen.hpp", APPDOC, at(APP, "kind_name", 1),
  PKG_GEN, genLineOf("kind_name"));

// A cheatah interface (a C++20 `concept`) imported from a different tail → the generated header.
expectDefOn("from-import concept Drawable → .gen.hpp", APPDOC, at(APP, "Drawable", 1),
  PKG_GEN, genLineOf("concept Drawable"));

// Interface navigation within a file: the base of `struct StrText: TextSource` and the `TextSource`
// parameter type both resolve to the `interface` declaration line.
const LEXDOC = makeDoc(purrText, PKG_PURR);
expectDefOn("interface base ref → interface decl", LEXDOC, at(purrText, "TextSource", 2),
  PKG_PURR, purrLineOf("interface TextSource"));
expectDefOn("interface param type → interface decl", LEXDOC, at(purrText, "TextSource", 3),
  PKG_PURR, purrLineOf("interface TextSource"));

// SECOND HOP: inside the .purr implementation, a symbol defined in the module's folded base header
// (same-stem .hpp/.gen.hpp) resolves to that header — an enum, a struct, and a helper function.
const HOP2 = `fn use() {
    let k = LexKind.WORD
    let s = StrText({ .s = "x" })
    return kind_name(k)
}`;
const HOP2DOC = makeDoc(HOP2, PKG_PURR);
expectDefOn("folded-base enum LexKind → .gen.hpp", HOP2DOC, at(HOP2, "LexKind", 1),
  PKG_GEN, genLineOf("enum class LexKind"));
expectDefOn("folded-base fn kind_name → .gen.hpp", HOP2DOC, at(HOP2, "kind_name", 1),
  PKG_GEN, genLineOf("kind_name"));

// Regression: a from-import must NOT poison the plain/aliased import parsing on other lines.
check("plain import unaffected by from-import", () => {
  const imp = ext.parseImports(APP);
  if (!imp.fromSym.has("StrText") || imp.fromSym.get("kind_name") !== "pkg.textlex")
    throw new Error("from-import symbols not collected");
  if (imp.locals.has("StrText")) throw new Error("from-import symbol wrongly treated as a module prefix");
});


// =======================================================================================
// Process supervision, hardened live errors, and C++ types (`purrc --types`).
//
// Everything below runs real child processes: test/fixtures/fake-purrc.js stands in for purrc
// and, in its `hang` mode, starts a child of its own the way purrc starts a C++ compiler. The
// assertions that matter are about PIDS: after a run is superseded, timed out, closed or the
// extension is deactivated, neither the stand-in nor its child may still be alive.
// =======================================================================================
// (`fs` is already required above.)
const os = require("os");
const cp = require("child_process");

const FAKE = path.join(FIXTURES, "fake-purrc.js");
const SAMPLE_PATH = path.join(FIXTURES, "types", "sample.purr");
const SAMPLE_PURR = fs.readFileSync(SAMPLE_PATH, "utf8");
const SAMPLE_JSON = path.join(FIXTURES, "types", "sample.types.json");
const SCRATCH = fs.mkdtempSync(path.join(os.tmpdir(), "cheatah-ext-test-"));

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
function expect(cond, msg) { if (!cond) throw new Error(msg); }

// Whether process `pid` is running. A zombie (exited, not yet reaped) is not.
function alive(pid) {
  try { process.kill(pid, 0); } catch (e) { return e.code === "EPERM"; }
  try { return fs.readFileSync(`/proc/${pid}/stat`, "utf8").split(") ")[1][0] !== "Z"; } catch (_e) { return true; }
}
async function waitFor(pred, ms) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) {
    if (pred()) return true;
    await sleep(15);
  }
  return !!pred();
}
async function asyncCheck(name, fn) {
  try {
    await fn();
    console.log(`  PASS ${name}`);
  } catch (e) {
    failures += 1;
    console.log(`  FAIL ${name}: ${e.message}`);
  }
}

// One scenario's stand-in settings: a fresh log, and the env vars fake-purrc.js reads.
let scenario = 0;
function fakeEnv(mode, extra = {}) {
  scenario += 1;
  const log = path.join(SCRATCH, `log-${scenario}.jsonl`);
  for (const k of Object.keys(process.env)) if (k.startsWith("FAKE_PURRC_")) delete process.env[k];
  Object.assign(process.env, { FAKE_PURRC_MODE: mode, FAKE_PURRC_LOG: log }, extra);
  return log;
}
const readLog = (log) => {
  try { return fs.readFileSync(log, "utf8").split("\n").filter(Boolean).map((l) => JSON.parse(l)); }
  catch (_e) { return []; }
};
const eventsOf = (log, event) => readLog(log).filter((e) => e.event === event);
// The pids of every hung stand-in in `log`, each with the child it started.
const hungPids = (log) => eventsOf(log, "hung").flatMap((e) => [e.pid, e.child]);
const allDead = (pids) => pids.every((p) => !alive(p));
const fakeRun = (args, input) => ({ command: process.execPath, args: [FAKE, ...args], input });

async function supervisionTests() {
  console.log("== process supervision (fake purrc) ==");
  const { ProcessRunner } = ext;

  await asyncCheck("a run returns the process's output", async () => {
    const log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON });
    const runner = new ProcessRunner();
    const r = await runner.submit("types", "doc", fakeRun(["--types", "x.purr", "--stdin"], "let a = 1\n"));
    expect(r && r.code === 0 && !r.timedOut && !r.overflow && !r.failed, `unexpected result ${JSON.stringify(r)}`);
    expect(r.stdout === fs.readFileSync(SAMPLE_JSON, "utf8"), "stdout is not what the process wrote");
    const start = eventsOf(log, "start");
    expect(start.length === 1 && start[0].stdin === "let a = 1\n", "the input did not reach the process's stdin");
    await runner.dispose();
  });

  await asyncCheck("a newer request stops the old run AND its child before running", async () => {
    const log = fakeEnv("hang");
    const runner = new ProcessRunner();
    const first = runner.submit("types", "doc", fakeRun(["--types"], ""));
    expect(await waitFor(() => hungPids(log).length === 2, 20000), "the stand-in never started its child");
    const pids = hungPids(log);
    expect(pids.every(alive), "nothing to test: the hung processes are not running");
    process.env.FAKE_PURRC_MODE = "answer";
    const second = runner.submit("types", "doc", fakeRun(["--types"], ""));
    expect((await first) === null, "a superseded run must resolve null, never a result");
    const r = await second;
    expect(r && r.code === 0, "the newer request did not run");
    expect(await waitFor(() => allDead(pids), 10000), `left behind: ${pids.filter(alive).join(", ")}`);
    await runner.dispose();
  });

  await asyncCheck("a run past its time limit is stopped, and says so", async () => {
    const log = fakeEnv("hang");
    const runner = new ProcessRunner({ timeoutMs: 400 });
    const r = await runner.submit("check", "doc", fakeRun(["--check", "x.purr"], ""));
    expect(r && r.timedOut === true, `expected timedOut, got ${JSON.stringify(r)}`);
    const pids = hungPids(log);
    expect(pids.length === 2, "the stand-in never started its child");
    expect(await waitFor(() => allDead(pids), 10000), `left behind: ${pids.filter(alive).join(", ")}`);
    await runner.dispose();
  });

  await asyncCheck("a run that floods its output is stopped, and says so", async () => {
    const log = fakeEnv("flood");
    const runner = new ProcessRunner({ maxBytes: 1 << 20 });
    const r = await runner.submit("types", "doc", fakeRun(["--types"], ""));
    expect(r && r.overflow === true, `expected overflow, got ${JSON.stringify(r && { ...r, stdout: "…" })}`);
    const pid = eventsOf(log, "start")[0].pid;
    expect(await waitFor(() => !alive(pid), 3000), "the flooding process is still running");
    await runner.dispose();
  });

  await asyncCheck("one run at a time per kind, however many documents ask", async () => {
    const log = fakeEnv("slow", { FAKE_PURRC_SLOW_MS: "60", FAKE_PURRC_JSON: SAMPLE_JSON });
    const runner = new ProcessRunner();
    const asks = [];
    for (const doc of ["a", "b", "c", "d"]) asks.push(runner.submit("types", doc, fakeRun(["--types"], "")));
    for (const doc of ["a", "b", "c"]) asks.push(runner.submit("check", doc, fakeRun(["--check", "x.purr"], "")));
    const results = await Promise.all(asks);
    expect(results.every((r) => r && r.code === 0), "a request for a DIFFERENT document must not be dropped");
    const live = { types: 0, check: 0 };
    const most = { types: 0, check: 0 };
    for (const e of readLog(log)) {
      if (e.event === "start") { live[e.kind] += 1; most[e.kind] = Math.max(most[e.kind], live[e.kind]); }
      if (e.event === "end") live[e.kind] -= 1;
    }
    expect(eventsOf(log, "start").length === 7, "not every request ran");
    expect(most.types === 1 && most.check === 1, `ran ${most.types} types / ${most.check} check at once`);
    await runner.dispose();
  });

  await asyncCheck("a waiting request replaced by a newer one never starts", async () => {
    const log = fakeEnv("slow", { FAKE_PURRC_SLOW_MS: "120" });
    const runner = new ProcessRunner();
    const busy = runner.submit("types", "a", fakeRun(["--types", "A"], ""));
    const stale = runner.submit("types", "b", fakeRun(["--types", "B-old"], ""));
    const fresh = runner.submit("types", "b", fakeRun(["--types", "B-new"], ""));
    expect((await stale) === null, "the replaced request must resolve null");
    await Promise.all([busy, fresh]);
    const ran = eventsOf(log, "start").map((e) => e.args[1]);
    expect(ran.join(",") === "A,B-new", `ran ${ran.join(",")}`);
    await runner.dispose();
  });

  await asyncCheck("cancel stops a document's run and its child", async () => {
    const log = fakeEnv("hang");
    const runner = new ProcessRunner();
    const run = runner.submit("types", "doc", fakeRun(["--types"], ""));
    expect(await waitFor(() => hungPids(log).length === 2, 20000), "the stand-in never started its child");
    const pids = hungPids(log);
    runner.cancel("doc");
    expect((await run) === null, "a cancelled run must resolve null");
    expect(await waitFor(() => allDead(pids), 10000), `left behind: ${pids.filter(alive).join(", ")}`);
    await runner.dispose();
  });

  await asyncCheck("dispose stops every run and child, and nothing starts afterwards", async () => {
    const log = fakeEnv("hang");
    const runner = new ProcessRunner();
    const a = runner.submit("types", "a", fakeRun(["--types"], ""));
    const b = runner.submit("check", "b", fakeRun(["--check", "x.purr"], ""));
    const queued = runner.submit("types", "c", fakeRun(["--types"], ""));
    expect(await waitFor(() => hungPids(log).length === 4, 20000), "the stand-ins never started their children");
    const pids = hungPids(log);
    await runner.dispose();
    expect(allDead(pids), `dispose() returned with ${pids.filter(alive).join(", ")} still running`);
    expect((await a) === null && (await b) === null && (await queued) === null, "stopped runs must resolve null");
    expect((await runner.submit("types", "a", fakeRun(["--types"], ""))) === null, "a disposed runner started a process");
    expect(eventsOf(log, "start").length === 2, "the queued request ran");
  });

  // The stand-in exits normally but leaves its child running — a run that "finished" with
  // something still alive in its group. The run is not over until that is gone too.
  await asyncCheck("a run is over only when everything it started is gone", async () => {
    const log = fakeEnv("leak");
    const runner = new ProcessRunner();
    const r = await runner.submit("check", "doc", fakeRun(["--check", "x.purr"], ""));
    const left = eventsOf(log, "leaked");
    expect(left.length === 1, "nothing to test: the stand-in did not leave a child behind");
    expect(r && r.code === 0, `the run itself ended normally: ${JSON.stringify(r)}`);
    expect(!alive(left[0].child), "the run resolved while a process it started was still running");
    await runner.dispose();
  });

  await asyncCheck("a missing executable is a result, not an exception", async () => {
    fakeEnv("answer");
    const runner = new ProcessRunner();
    const r = await runner.submit("check", "doc", { command: path.join(SCRATCH, "no-such-purrc"), args: ["--check"] });
    expect(r && r.failed === true, `expected failed, got ${JSON.stringify(r)}`);
    await runner.dispose();
  });

  await asyncCheck("session directories of dead editors are swept, live ones are not", async () => {
    const root = fs.mkdtempSync(path.join(SCRATCH, "tmp-"));
    const dead = cp.spawnSync(process.execPath, ["-e", ""]).pid;   // a pid that has just exited
    const gone = path.join(root, `cheatah-vscode-${dead}-AbC123`);
    const mine = path.join(root, `cheatah-vscode-${process.pid}-XyZ789`);
    const other = path.join(root, "cheatah-ext-test-unrelated");
    for (const d of [gone, mine, other]) { fs.mkdirSync(path.join(d, "check-1"), { recursive: true }); fs.writeFileSync(path.join(d, "check-1", "buffer.purr"), "x"); }
    const removed = ext.sweepStaleSessions(root);
    expect(removed === 1, `swept ${removed} directories, want 1`);
    expect(!fs.existsSync(gone), "a dead editor's directory is still there");
    expect(fs.existsSync(mine) && fs.existsSync(other), "swept a directory that was not a dead editor's");
  });
}

// ---- the extension as a whole: activate it against the stub, with the stand-in as purrc ------
const wholeFile = new stub.Range(0, 0, 100000, 0);
const hintsFor = (doc) => stub.languages._inlay.provideInlayHints(doc, wholeFile);
const labelOf = (h) => (typeof h.label === "string" ? h.label : h.label.map((p) => p.value).join(""));
function hoverOn(doc, text, needle, occurrence = 1) {
  const h = ext.hoverProvider.provideHover(doc, at(text, needle, occurrence));
  if (!h) return null;
  const c = h.contents;
  return (Array.isArray(c) ? c : [c]).map((x) => (x && x.value) || String(x)).join("\n");
}
function show(doc) { stub.window.visibleTextEditors = [{ document: doc }]; }

async function typesTests() {
  console.log("== C++ types and hardened live errors (fake purrc as cheatah.purrc) ==");
  stub.workspace._config.set("purrc", FAKE);
  const diagKey = (doc) => String(doc.uri);

  // -- the whole flow, once -------------------------------------------------------------
  const doc = makeDoc(SAMPLE_PURR, SAMPLE_PATH);
  let log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON, FAKE_PURRC_STDERR: "buffer.purr:3:1: error: boom\n" });
  show(doc);
  ext.activate({ extensionPath: EXT, subscriptions: [] });
  const fired0 = ext._hintsChanged.fired;

  await asyncCheck("a visible document is checked and typed, each by one run", async () => {
    expect(await waitFor(() => hintsFor(doc).length > 0, 20000), "no inlay hints ever arrived");
    expect(await waitFor(() => stub.languages._diagnostics._sets.has(diagKey(doc)), 20000), "no diagnostics ever arrived");
    const starts = eventsOf(log, "start");
    expect(starts.filter((e) => e.kind === "types").length === 1, "expected exactly one types run");
    expect(starts.filter((e) => e.kind === "check").length === 1, "expected exactly one check run");
    expect(ext._hintsChanged.fired > fired0, "the editor was not told the hints changed");
  });

  await asyncCheck("types run: the real path, the buffer on stdin, the import roots", () => {
    const t = eventsOf(log, "start").find((e) => e.kind === "types");
    expect(t.args[0] === "--types" && t.args[1] === SAMPLE_PATH && t.args[2] === "--stdin", `args: ${t.args.join(" ")}`);
    expect(t.stdin === SAMPLE_PURR, "the buffer text did not go to stdin");
    const roots = t.args.filter((_a, i) => t.args[i - 1] === "--import-root");
    expect(roots.includes(FIXTURES), `the workspace folder is not an import root: ${roots.join(", ")}`);
    expect(roots.every((r) => fs.existsSync(r)), "an import root does not exist");
    expect(!roots.some((r) => r.endsWith(path.join("vscode", "headers"))), "the bundled headers are not an import root");
    expect(!t.args.includes("--prelude-cache"), "a cache was passed although the editor gave the extension no storage");
  });

  await asyncCheck("check run: a private copy, removed when the run ends", () => {
    const c = eventsOf(log, "start").find((e) => e.kind === "check");
    expect(c.args[0] === "--check" && c.args.length === 2, `args: ${c.args.join(" ")}`);
    const copy = c.args[1];
    expect(c.stdin === "", "the check takes its text from the copy, not stdin");
    const runDir = path.dirname(copy);
    const sessionDir = path.dirname(runDir);
    expect(new RegExp(`^cheatah-vscode-${process.pid}-`).test(path.basename(sessionDir)), `not in a session directory: ${copy}`);
    expect(!fs.existsSync(runDir), "the run's directory was left behind");
    expect(fs.existsSync(sessionDir), "the session directory should last until deactivation");
    if (process.platform !== "win32") expect((fs.statSync(sessionDir).mode & 0o077) === 0, "the session directory is readable by others");
    const d = stub.languages._diagnostics._sets.get(diagKey(doc));
    expect(d.length === 1 && d[0].message === "boom" && d[0].range.start.line === 2, "the diagnostic was not parsed as before");
  });

  await asyncCheck("inline hints: the deduced type after each unannotated declaration", () => {
    const hints = new Map(hintsFor(doc).map((h) => [`${h.position.line + 1}:${h.position.character}`, labelOf(h)]));
    const want = {
      "26:10": ": std::vector<Student>",   // let roster  (name ends at column 10)
      "27:9": ": double",                  // let total
      "28:5": ": Student&",                // for s
      "31:5": ": long long",               // for i
      "34:11": ": long long",              // let doubled
      "17:11": ": long long | double",     // let out, in a generic function called two ways
      "22:9": ": double",                  // let a, typed from area's annotations
      "11:18": ": double",                 // let raised, in a method nothing calls
    };
    for (const [where, label] of Object.entries(want)) {
      expect(hints.get(where) === label, `at ${where}: got ${JSON.stringify(hints.get(where))}, want ${JSON.stringify(label)}`);
    }
    expect(![...hints.values()].includes(": std::string"), "an annotated declaration (label) got a hint");
    expect(hints.size === 10, `expected 10 hints (let/for only, no parameters), got ${hints.size}`);
    expect(hintsFor(doc).every((h) => h.kind === stub.InlayHintKind.Type), "hints must be type hints");
  });

  await asyncCheck("hover: a variable shows its C++ type, at its declaration and at a use", () => {
    expect((hoverOn(doc, SAMPLE_PURR, "roster", 1) || "").includes("std::vector<Student> roster"), "declaration");
    expect((hoverOn(doc, SAMPLE_PURR, "roster", 2) || "").includes("std::vector<Student> roster"), "use (line 28)");
    expect((hoverOn(doc, SAMPLE_PURR, "label", 2) || "").includes("std::string label"), "annotated variable, at a use");
    const s = hoverOn(doc, SAMPLE_PURR, "s.score") || "";
    expect(s.includes("Student& s"), `loop variable: ${s}`);
  });

  await asyncCheck("hover: a generic function's variable lists one type per call", () => {
    const out = hoverOn(doc, SAMPLE_PURR, "out", 2) || "";   // `return out`
    expect(out.includes("long long out") && out.includes("double out"), out);
    expect(out.includes("generic") && out.includes("twice"), out);
    const v = hoverOn(doc, SAMPLE_PURR, "v + v") || "";      // the parameter, at a use
    expect(v.includes("long long v") && v.includes("double v"), v);
  });

  await asyncCheck("hover: a function nothing calls is typed from its annotations, and says so", () => {
    const a = hoverOn(doc, SAMPLE_PURR, "a = r") || "";
    expect(a.includes("double a"), a);
    expect(a.includes("annotations") && a.includes("area"), a);
    const sides = hoverOn(doc, SAMPLE_PURR, "sides", 2) || "";
    expect(sides.includes("long long sides"), sides);
    const plain = hoverOn(doc, SAMPLE_PURR, "roster", 1) || "";
    expect(!plain.includes("annotations"), "a call-derived type must not be labelled as assumed");
  });

  await asyncCheck("hover: names that are not variables keep their old hover", () => {
    const sqrt = hoverOn(doc, SAMPLE_PURR, "sqrt") || "";
    expect(sqrt.includes("sqrt") && !sqrt.includes("double root"), `a stdlib function was treated as a variable: ${sqrt.slice(0, 120)}`);
    expect(hoverOn(doc, SAMPLE_PURR, "Student", 1) !== null, "the struct hover is gone");
  });

  await asyncCheck("a hint is dropped when its line no longer holds the declaration", () => {
    const shifted = makeDoc("# a new first line\n" + SAMPLE_PURR, SAMPLE_PATH);   // same document, edited
    shifted.version = 2;
    const labels = hintsFor(shifted).map(labelOf);
    expect(!labels.includes(": std::vector<Student>"), "a stale hint was drawn on the wrong line");
    expect(hoverOn(shifted, "# a new first line\n" + SAMPLE_PURR, "roster", 2) === null
           || !(hoverOn(shifted, "# a new first line\n" + SAMPLE_PURR, "roster", 2) || "").includes("std::vector"),
           "a stale type was shown for moved text");
    expect(hintsFor(doc).length === 10, "the unedited document lost its hints");   // the companion
  });

  // -- scoping, on a hand-written table --------------------------------------------------
  await asyncCheck("a use resolves by C++ block scope: shadowing, block ends, function boundary", () => {
    const info = {
      functions: [{ name: "f", line: 2, end: 8 }],
      variables: [
        { name: "n", kind: "let", line: 1, col: 5, end: 12, fn: -1, annotated: false, types: ["long long"], assumed: [] },
        { name: "n", kind: "let", line: 4, col: 9, end: 8, fn: 0, annotated: false, types: ["double"], assumed: [] },
        { name: "a", kind: "let", line: 5, col: 13, end: 6, fn: 0, annotated: false, types: ["bool"], assumed: [] },
      ],
    };
    const typeAt = (name, line) => { const v = ext.resolveVariable(info, name, line); return v ? v.types[0] : null; };
    expect(typeAt("n", 5) === "double", "inside f, after its own `let n`: the inner one");
    expect(typeAt("n", 10) === "long long", "after f: the top-level one");
    expect(typeAt("n", 3) === null, "inside f BEFORE its `let n`: the top-level n is not visible in a function");
    expect(typeAt("a", 6) === "bool" && typeAt("a", 7) === null, "a block-local name ends at its block's brace");
    expect(typeAt("zzz", 5) === null, "an unknown name is not a variable");
  });

  await asyncCheck("a keyword-argument or designated-init name is not a variable", () => {
    const text = "let count = 3\nlet d = make(count = 1)\nlet e = Thing({\n    .count = 2,\n})\nlet f = count\n";
    const d2 = makeDoc(text, path.join(FIXTURES, "kw.purr"));
    ext._setTypeInfo(d2, { functions: [], variables: [
      { name: "count", kind: "let", line: 1, col: 5, end: 7, fn: -1, annotated: false, types: ["long long"], assumed: [] },
    ] });
    expect((hoverOn(d2, text, "count", 1) || "").includes("long long count"), "the declaration");
    expect((hoverOn(d2, text, "count", 4) || "").includes("long long count"), "a real use (`let f = count`)");
    expect(!(hoverOn(d2, text, "count", 2) || "").includes("long long"), "`make(count = 1)` names a parameter");
    expect(!(hoverOn(d2, text, "count", 3) || "").includes("long long"), "`.count = 2` names a field");
  });

  await asyncCheck("a variable with no type says why", () => {
    const text = "fn never(v) {\n    let out = v + v\n    return out\n}\nlet bad = nope(1)\n";
    const d3 = makeDoc(text, path.join(FIXTURES, "none.purr"));
    ext._setTypeInfo(d3, { functions: [{ name: "never", line: 1, end: 4 }], variables: [
      { name: "v", kind: "param", line: 1, col: 10, end: 4, fn: 0, annotated: false, types: [], assumed: [] },
      { name: "out", kind: "let", line: 2, col: 9, end: 4, fn: 0, annotated: false, types: [], assumed: [] },
      { name: "bad", kind: "let", line: 5, col: 5, end: 6, fn: -1, annotated: false, types: [], assumed: [] },
    ] });
    const out = hoverOn(d3, text, "out", 1) || "";
    expect(out.includes("nothing in this file calls") && out.includes("never"), out);
    const bad = hoverOn(d3, text, "bad", 1) || "";
    expect(bad.includes("does not compile"), bad);
    expect(hintsFor(d3).length === 0, "a variable with no type must not get a hint");
  });

  // -- results that arrive too late, or not at all --------------------------------------
  await asyncCheck("a result for text that has since changed is dropped", async () => {
    const d4 = makeDoc("let a = 1\n", path.join(FIXTURES, "late.purr"));
    log = fakeEnv("slow", { FAKE_PURRC_SLOW_MS: "250", FAKE_PURRC_JSON: SAMPLE_JSON, FAKE_PURRC_STDERR: "x:1:1: error: old\n" });
    show(d4);
    stub.workspace._on.save(d4);
    expect(await waitFor(() => eventsOf(log, "start").length === 2, 20000), "the runs never started");
    d4.version = 2;                                   // the user typed while the runs were out
    expect(await waitFor(() => eventsOf(log, "end").length === 2, 20000), "the runs never finished");
    await sleep(60);
    expect(hintsFor(d4).length === 0, "types for the old text were applied to the new");
    expect(!stub.languages._diagnostics._sets.has(diagKey(d4)), "errors for the old text were applied to the new");
    // The companion: the same sequence WITHOUT the edit is applied.
    log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON, FAKE_PURRC_STDERR: "x:1:1: error: fresh\n" });
    stub.workspace._on.save(d4);
    expect(await waitFor(() => stub.languages._diagnostics._sets.has(diagKey(d4)), 20000), "a current result was dropped too");
    expect(stub.languages._diagnostics._sets.get(diagKey(d4))[0].message === "fresh", "wrong diagnostics");
    stub.workspace._on.close(d4);
  });

  await asyncCheck("a run that fails keeps the last good types", async () => {
    log = fakeEnv("fail");
    show(doc);
    doc.version = 3;
    stub.workspace._on.save(doc);
    expect(await waitFor(() => eventsOf(log, "start").length === 2, 20000), "the runs never started");
    await sleep(120);
    expect(hintsFor(doc).length === 10, "a failed types run threw away the previous answer");
  });

  // A run that was stopped found nothing — which is not the same as finding the file clean.
  await asyncCheck("a run that times out keeps the errors and types already shown", async () => {
    log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON, FAKE_PURRC_STDERR: "x:2:1: error: still broken\n" });
    show(doc);
    doc.version = 30;
    stub.workspace._on.save(doc);
    const shownNow = () => stub.languages._diagnostics._sets.get(diagKey(doc)) || [];
    expect(await waitFor(() => shownNow().length === 1 && shownNow()[0].message === "still broken", 5000),
           "nothing to test: the error never showed");
    log = fakeEnv("hang");
    ext._runner().timeoutMs = 300;
    try {
      doc.version = 31;
      stub.workspace._on.save(doc);
      expect(await waitFor(() => hungPids(log).length === 4, 20000), "the stand-ins never started their children");
      const pids = hungPids(log);
      expect(await waitFor(() => allDead(pids), 10000), "the timed-out runs were not stopped");
      await sleep(100);
      const shown = stub.languages._diagnostics._sets.get(diagKey(doc)) || [];
      expect(shown.length === 1 && shown[0].message === "still broken", "a timeout was shown as a file with no errors");
      expect(hintsFor(doc).length === 10, "a timeout threw away the types");
    } finally {
      ext._runner().timeoutMs = 10000;
    }
  });

  await asyncCheck("only documents in a visible editor are run", async () => {
    const hidden = makeDoc("let h = 1\n", path.join(FIXTURES, "hidden.purr"));
    log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON });
    show(doc);                                         // `hidden` is open, but not shown
    stub.workspace._on.save(hidden);
    await sleep(200);
    expect(eventsOf(log, "start").length === 0, "a document nobody is looking at was run");
    show(hidden);                                      // the companion: now it is shown
    stub.window._on.visible(stub.window.visibleTextEditors);
    expect(await waitFor(() => eventsOf(log, "start").length === 2, 20000), "a newly shown document was not run");
    stub.workspace._on.close(hidden);
  });

  await asyncCheck("cheatah.types.enable = false: no types run, no hints", async () => {
    stub.workspace._config.set("types.enable", false);
    log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON });
    show(doc);
    doc.version = 4;
    stub.workspace._on.save(doc);
    expect(await waitFor(() => eventsOf(log, "start").length >= 1, 20000), "the check should still run");
    await sleep(150);
    expect(eventsOf(log, "start").every((e) => e.kind === "check"), "a types run started while disabled");
    expect(hintsFor(doc).length === 0, "hints shown while disabled");
    stub.workspace._config.delete("types.enable");
    doc.version = 5;
    stub.workspace._on.save(doc);
    expect(await waitFor(() => hintsFor(doc).length === 10, 20000), "types did not come back when re-enabled");
  });

  // -- closing and shutting down --------------------------------------------------------
  await asyncCheck("closing a document stops its runs and their children, and drops its results", async () => {
    log = fakeEnv("hang");
    show(doc);
    doc.version = 6;
    stub.workspace._on.save(doc);
    expect(await waitFor(() => hungPids(log).length === 4, 20000), "the stand-ins never started their children");
    const pids = hungPids(log);
    doc.isClosed = true;
    stub.workspace._on.close(doc);
    expect(await waitFor(() => allDead(pids), 10000), `left behind: ${pids.filter(alive).join(", ")}`);
    expect(hintsFor(doc).length === 0, "a closed document kept its types");
    expect(!stub.languages._diagnostics._sets.has(diagKey(doc)), "a closed document kept its diagnostics");
    await sleep(700);                                  // past the debounce: nothing may restart
    expect(eventsOf(log, "start").length === 2, "something ran for a closed document");
    doc.isClosed = false;
  });

  await asyncCheck("deactivate stops everything, waits for it, and removes the session directory", async () => {
    log = fakeEnv("hang");
    show(doc);
    doc.version = 7;
    stub.workspace._on.save(doc);
    stub.workspace._on.change({ document: doc });      // a debounce timer is pending too
    expect(await waitFor(() => hungPids(log).length === 4, 20000), "the stand-ins never started their children");
    const pids = hungPids(log);
    const sessionDir = path.dirname(path.dirname(eventsOf(log, "start").find((e) => e.kind === "check").args[1]));
    expect(fs.existsSync(sessionDir), "nothing to test: no session directory");
    await ext.deactivate();
    expect(allDead(pids), `deactivate() returned with ${pids.filter(alive).join(", ")} still running`);
    expect(!fs.existsSync(sessionDir), "the session directory was left behind");
    await sleep(700);                                  // the pending debounce must be gone as well
    expect(eventsOf(log, "start").length === 2, "something ran after deactivation");
  });
}

// The extension's storage directory is where purrc keeps the program's headers precompiled.
async function preludeCacheTests() {
  console.log("== the prelude cache (the extension's own storage) ==");
  const storage = path.join(SCRATCH, "global storage");   // a space, as real paths have
  const doc = makeDoc(SAMPLE_PURR, SAMPLE_PATH);
  const log = fakeEnv("answer", { FAKE_PURRC_JSON: SAMPLE_JSON });
  show(doc);
  ext.activate({ extensionPath: EXT, subscriptions: [], globalStorageUri: { fsPath: storage } });

  await asyncCheck("the types run is given a cache directory inside the extension's storage", async () => {
    expect(await waitFor(() => hintsFor(doc).length === 10, 20000), "no types arrived");
    const t = eventsOf(log, "start").find((e) => e.kind === "types");
    const at = t.args.indexOf("--prelude-cache");
    expect(at > 0, `no --prelude-cache in: ${t.args.join(" ")}`);
    expect(t.args[at + 1] === path.join(storage, "prelude"), `cache directory is ${t.args[at + 1]}`);
    expect(fs.statSync(t.args[at + 1]).isDirectory(), "the cache directory was not created");
    const c = eventsOf(log, "start").find((e) => e.kind === "check");
    expect(!c.args.includes("--prelude-cache"), "the check run must not change");
  });

  await ext.deactivate();
  await asyncCheck("deactivation leaves the cache for the next session", () => {
    expect(fs.existsSync(path.join(storage, "prelude")), "the cache directory was removed");
  });
}

(async () => {
  await supervisionTests();
  await typesTests();
  await preludeCacheTests();
  fs.rmSync(SCRATCH, { recursive: true, force: true });
  if (failures) {
    console.log(`RESULT: FAIL (${failures} case(s))`);
    process.exit(1);
  }
  console.log("RESULT: PASS");
})().catch((e) => {
  console.log(`RESULT: FAIL (the test run itself crashed: ${e && e.stack ? e.stack : e})`);
  process.exit(1);
});
