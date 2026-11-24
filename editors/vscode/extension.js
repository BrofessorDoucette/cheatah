// cheatah VS Code extension — IntelliSense for the cheatah language (.purr).
//
// Adds hover documentation and autocomplete for the stdlib + builtins, driven by
// `data/functions.json` (generated from the Doxygen XML by
// `scripts/gen-hover-docs.py`); live errors from `purrc --check`; and each variable's
// C++ type from `purrc --types`, as inline hints and hover. Highlighting, the icon theme,
// and the language configuration remain declarative in package.json. Every process this
// file starts goes through one supervised runner (see "Process supervision").

const vscode = require("vscode");
const fs = require("fs");
const path = require("path");
const os = require("os");
const cp = require("child_process");

const LANG = "cheatah";

/** @type {{byQualified: Map<string, any>, byModule: Map<string, any[]>, moduleHeader: Map<string,string>, modules: string[], perfMeta: any}} */
let db = { byQualified: new Map(), byModule: new Map(), moduleHeader: new Map(), modules: [], perfMeta: {} };

// If `word` (or `prefix.word`, for dotted modules like os.path) names a stdlib module,
// return that module key; else null. Lets hover/Ctrl-click treat a module name (in
// `import math` or the `math` of `math.sqrt`) as a link to the module's header.
function moduleKeyAt(word, prefix) {
  if (db.moduleHeader.has(word)) return word;
  const dotted = prefix ? prefix + "." + word : null;
  return dotted && db.moduleHeader.has(dotted) ? dotted : null;
}

// Set at activation — the extension's own folder, which bundles a copy of the stdlib
// headers (under `headers/`) so control-click works even outside the cheatah repo.
let EXT_ROOT = "";

function loadDb(context) {
  EXT_ROOT = context.extensionPath;
  const file = path.join(context.extensionPath, "data", "functions.json");
  const raw = JSON.parse(fs.readFileSync(file, "utf8"));
  const byQualified = new Map();
  const byModule = new Map();
  const moduleHeader = new Map(); // module name -> its C++ header (from any member's srcfile)
  for (const fn of raw.functions) {
    byQualified.set(fn.qualified, fn);
    const list = byModule.get(fn.module) || [];
    list.push(fn);
    byModule.set(fn.module, list);
    if (fn.module != null && fn.srcfile && !moduleHeader.has(fn.module)) {
      moduleHeader.set(fn.module, fn.srcfile);
    }
  }
  db = { byQualified, byModule, moduleHeader, modules: raw.modules || [], perfMeta: raw.perf_meta || {} };
}

// ---- USER MODULES: imports, aliases, and generic header resolution ------------------
// The stdlib lives in the prebuilt DB above. A USER's own cheatah modules (any header that
// carries the `namespace cheatah { namespace <m> = …; }` import bridge) are resolved live from
// the workspace / configured roots — generically, by import name, with NO project-specific
// paths baked in — so hover, Ctrl-click, and green module coloring work for them too.

// Scan a buffer's `import` statements. cheatah has TWO forms (note: the from-import puts the SYMBOLS
// BEFORE `from`, the opposite of Python):
//   import a.b.c              -> local "a.b.c" (and head "a") -> path "a.b.c"
//   import a.b.c as x         -> local "x" -> path "a.b.c"
//   import a                  -> local "a" -> path "a"
//   import Sym1, Sym2 from m   -> fromSym "Sym1"/"Sym2" -> path "m"  (re-exported symbols)
// `locals` is every name to treat as a module (green coloring); `pathOf` maps a local name to its
// dotted module path (for header resolution); `fromSym` maps a bare from-imported symbol to its
// source module path (resolved to the declaring .purr/header on hover / Ctrl-click).
function parseImports(text) {
  const pathOf = new Map();
  const locals = new Set();
  const fromSym = new Map();
  // from-import (symbols BEFORE `from`) — matched first; a plain `import a.b.c` never has `from`.
  const reFrom = /^\s*import\s+([A-Za-z_]\w*(?:\s*,\s*[A-Za-z_]\w*)*)\s+from\s+([A-Za-z_][\w.]*)/;
  const rePlain = /^\s*import\s+([A-Za-z0-9_.]+)(?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?/;
  for (const raw of text.split(/\r?\n/)) {
    const mf = raw.match(reFrom);
    if (mf) {
      const modPath = mf[2];
      for (const sym of mf[1].split(",").map((s) => s.trim()).filter(Boolean)) {
        fromSym.set(sym, modPath);
      }
      continue;
    }
    const m = raw.match(rePlain);
    if (!m) continue;
    const modPath = m[1];
    const alias = m[2];
    if (alias) {
      pathOf.set(alias, modPath);
      locals.add(alias);
    } else {
      pathOf.set(modPath, modPath);
      locals.add(modPath);
      locals.add(modPath.split(".")[0]); // the head is also a namespace prefix
    }
  }
  return { pathOf, locals, fromSym };
}

// Infer the module a local variable's TYPE comes from, by spotting its construction from an imported
// module: `let m = geometry.Mesh(cfg)` → `m` resolves against module `geometry`'s header. A
// var's methods/fields live in the same header as the constructor it was built from, so this lets
// Ctrl-click / hover on `m.method` land on that method's declaration. Returns var ->
// { modPath, fn } for every `let v = <importLocal>.<fnOrCtor>(…)` in the file — `fn` is the origin
// callable, so the resolver can read its RETURN TYPE (e.g. `std::optional<T>`, the optional
// pattern every fallible module call uses). A second form chains through the unwrap:
// `let d = v.value()` inherits v's module with `unwrapped: true`, so d's fields/methods resolve
// against the optional's inner type.
function parseModuleVars(text, imp) {
  const vars = new Map();
  const reMod = /^\s*let\s+([A-Za-z_]\w*)\s*=\s*([A-Za-z_]\w*)\.([A-Za-z_]\w*)\s*\(/;
  for (const raw of text.split(/\r?\n/)) {
    const m = raw.match(reMod);
    if (!m) continue;
    if (imp.pathOf.has(m[2])) vars.set(m[1], { modPath: imp.pathOf.get(m[2]), fn: m[3] });
    else if (m[3] === "value" && vars.has(m[2])) vars.set(m[1], { ...vars.get(m[2]), unwrapped: true });
  }
  return vars;
}

// The inner T of a `std::optional<T>` in a declaration's return position — the type a fallible
// module call actually yields once unwrapped.
function optionalInner(signature) {
  const m = /std::optional<\s*([A-Za-z_][\w:]*)\s*>/.exec(signature || "");
  return m ? m[1] : null;
}

// Resolve a module-built var to the TYPE NAME its members belong to: the origin callable's
// declaration is found in the module header, and an optional return unwraps to its inner type.
// Returns { typeName, hdr } (hdr = the header declaring the origin) or null.
function moduleVarType(v, docDir) {
  const hdr = resolveModuleHeader(v.modPath, docDir);
  if (!hdr) return null;
  const origin = findHeaderEntityDeep(hdr, v.fn, { call: true });
  if (!origin) return null;
  const inner = optionalInner(origin.ent.signature);
  if (inner) return { typeName: inner, hdr: origin.hdr, optional: true };
  // A constructor call (`geometry.Mesh(…)`) — the type IS the callable's name.
  if (origin.ent.kind === "constructor" || origin.ent.kind === "type") return { typeName: v.fn, hdr: origin.hdr };
  return null;
}

// Find ONE FIELD of `struct/class typeName` in a header: its declaration line, type text, and the
// doc comment above it. Line-scans the struct body by brace depth (fields are depth-1 lines that
// declare a name without parentheses).
function parseStructField(headerText, typeName, fieldName) {
  const lines = headerText.split(/\r?\n/);
  const headRe = new RegExp("\\b(struct|class)\\s+" + typeName + "\\b");
  const fieldRe = new RegExp("^\\s*[A-Za-z_][\\w:<>,*&\\s]*?[\\s*&]" + fieldName + "\\s*(=|;|\\[)");
  for (let i = 0; i < lines.length; i++) {
    if (/^\s*(\/\/|\*|#)/.test(lines[i]) || !headRe.test(lines[i])) continue;
    let depth = 0, started = false;
    for (let j = i; j < lines.length; j++) {
      const t = lines[j];
      if (depth === 1 && !/^\s*(\/\/|\*|#)/.test(t) && !t.includes("(") && fieldRe.test(t)) {
        const decl = t.trim().replace(/\s*;\s*(\/\/.*)?$/, "");
        return { name: fieldName, decl, line: j, doc: docAbove(lines, j), owner: typeName };
      }
      depth += (t.match(/{/g) || []).length - (t.match(/}/g) || []).length;
      if (depth > 0) started = true;
      if (started && depth <= 0) break;
    }
    break; // the first matching struct head is the one
  }
  return null;
}

// The struct a DESIGNATED-INIT field belongs to: hovering `streaming` in
//   let s = mod.ThingDesc({
//       .streaming = true,
//   })
// has no `obj.` prefix — the `.` hangs on its own — so walk UPWARD (brace-balanced, bounded) for
// the nearest still-open `<importLocal>.<Type>({` constructor head. Returns
// { modPath, type } or null.
function designatedInitType(document, position, imp) {
  let balance = 0; // net braces between the hover line and the candidate head, walking upward
  for (let i = position.line; i >= 0 && position.line - i < 60; i--) {
    const text = document.lineAt(i).text;
    const upto = i === position.line ? text.slice(0, position.character) : text;
    const heads = [...upto.matchAll(/([A-Za-z_]\w*)\.([A-Za-z_]\w*)\s*\(\s*\{/g)];
    if (heads.length) {
      const h = heads[heads.length - 1];
      const after = upto.slice(h.index + h[0].length);
      const net = 1 + (after.match(/{/g) || []).length - (after.match(/}/g) || []).length + balance;
      if (net > 0 && imp.pathOf.has(h[1])) return { modPath: imp.pathOf.get(h[1]), type: h[2] };
    }
    balance += (upto.match(/{/g) || []).length - (upto.match(/}/g) || []).length;
    if (balance > 0) return null; // the enclosing block opened above without a constructor head
  }
  return null;
}

// Is the word at `range` a designated-init field — preceded directly by `.` that does NOT chain
// off an identifier (`{ .field = … }` rather than `obj.field`)?
function isDesignatedInit(document, range) {
  const line = document.lineAt(range.start.line).text;
  const i = range.start.character;
  return i > 0 && line[i - 1] === "." && (i === 1 || !/[A-Za-z0-9_)\]]/.test(line[i - 2]));
}

// The resolver trace — an Output channel a user can actually see. Off by default; flip the
// `cheatah.trace.resolver` setting when hover/Go-to-Definition shows nothing to learn why.
let _traceChannel = null;
function trace(msg) {
  try {
    if (!vscode.workspace.getConfiguration("cheatah").get("trace.resolver", false)) return;
    if (!_traceChannel && vscode.window && vscode.window.createOutputChannel) {
      _traceChannel = vscode.window.createOutputChannel("cheatah");
    }
    if (_traceChannel) _traceChannel.appendLine(msg);
  } catch (_e) { /* tracing must never break resolution */ }
}

// The directories to resolve user module headers from: the `cheatah.root` install, any
// `cheatah.importRoots` the user configured (mirrors purrc's --import-root), each open
// workspace folder, the CURRENT DOCUMENT's own ancestor directories (purrc treats the source's
// tree as import roots, so an ad-hoc file resolves its own package even with no workspace),
// then the headers bundled in the extension.
function moduleRoots(docDir) {
  const roots = [];
  const cfg = vscode.workspace.getConfiguration("cheatah");
  const wsFolders = (vscode.workspace.workspaceFolders || []).map((wf) => wf.uri.fsPath);
  const r = cfg.get("root");
  if (r) roots.push(r);
  const extra = cfg.get("importRoots");
  // A configured importRoot may be ABSOLUTE or RELATIVE. A relative one is resolved against each
  // workspace folder (so a project nested in the workspace works portably, mirroring how purrc
  // takes --import-root paths). This is the knob for a monorepo whose cheatah modules don't sit
  // at the workspace root.
  if (Array.isArray(extra)) for (const e of extra) if (e) {
    if (path.isAbsolute(e)) roots.push(e);
    else if (wsFolders.length) for (const wf of wsFolders) roots.push(path.join(wf, e));
    else roots.push(e);
  }
  for (const wf of wsFolders) roots.push(wf);
  if (docDir) {
    let d = docDir;
    for (let i = 0; i < 8 && d && d !== path.dirname(d) && d !== os.homedir(); i++) {
      if (!roots.includes(d)) roots.push(d);
      let isRepoRoot = false;
      try { isRepoRoot = fs.existsSync(path.join(d, ".git")); } catch (_e) { /* ignore */ }
      if (isRepoRoot) break; // the repo root is included, and that's far enough up
      d = path.dirname(d);
    }
  }
  if (EXT_ROOT) roots.push(path.join(EXT_ROOT, "headers"));
  return roots;
}

const _headerCache = new Map(); // dotted module path -> absolute header path (HITS only)
const _hppIndex = new Map();    // root -> { at: Date.now(), out: [absolute .hpp/.h paths] }
const HPP_INDEX_TTL_MS = 15000; // newly created headers appear within this window

// Index every header under a root (skipping build/vendor dirs), cached briefly — a session-long
// cache made headers created AFTER activation invisible until a window reload.
function indexHeaders(root) {
  const hit = _hppIndex.get(root);
  if (hit && Date.now() - hit.at < HPP_INDEX_TTL_MS) return hit.out;
  const out = [];
  const SKIP = new Set([
    "node_modules", ".git", "build", "build-release", "build-headless",
    "dist", "out", ".cache", "cmake-build-debug", "cmake-build-release",
  ]);
  const walk = (dir, depth) => {
    if (depth > 9 || out.length > 40000) return;
    let ents;
    try { ents = fs.readdirSync(dir, { withFileTypes: true }); } catch (_e) { return; }
    for (const e of ents) {
      if (e.name.startsWith(".")) continue;
      const full = path.join(dir, e.name);
      if (e.isDirectory()) { if (!SKIP.has(e.name)) walk(full, depth + 1); }
      else if (e.isFile() && (e.name.endsWith(".hpp") || e.name.endsWith(".h"))) out.push(full);
    }
  };
  try { walk(root, 0); } catch (_e) { /* ignore */ }
  _hppIndex.set(root, { at: Date.now(), out });
  return out;
}

// Resolve a dotted module path (e.g. "neural", "information.autoencoder") to its C++ header,
// generically: first the conventional layouts under each root, then a briefly-cached recursive
// scan scored by directory layout / the cheatah import bridge. HITS are cached (and re-validated
// against the filesystem); MISSES never are — a header created a moment later must resolve on the
// very next hover, not after a window reload.
function resolveModuleHeader(modPath, docDir) {
  const cached = _headerCache.get(modPath);
  if (cached && fs.existsSync(cached)) return cached;
  _headerCache.delete(modPath);
  const segs = modPath.split(".");
  const last = segs[segs.length - 1];
  const parent = segs.length > 1 ? segs[segs.length - 2] : null;
  const roots = moduleRoots(docDir);
  // A module with folded hand-written C++ (foo.purr + foo.hpp) resolves to foo.gen.hpp, the merged
  // header that carries the namespace — prefer it over a plain foo.hpp (which may be the naked base).
  const rel = [
    segs.join("/") + ".gen.hpp",
    segs.join("/") + "/" + last + ".gen.hpp",
    last + ".gen.hpp",
    last + "/" + last + ".gen.hpp",
    segs.join("/") + ".hpp",
    segs.join("/") + "/" + last + ".hpp",
    last + ".hpp",
    last + "/" + last + ".hpp",
  ];
  for (const root of roots) {
    for (const r of rel) {
      const abs = path.join(root, r);
      if (fs.existsSync(abs)) {
        _headerCache.set(modPath, abs);
        trace(`resolve ${modPath} -> ${abs}`);
        return abs;
      }
    }
  }
  // Recursive fallback: a file named <last>.hpp or <last>.gen.hpp, scored by how well it fits.
  const bridge = new RegExp("namespace\\s+cheatah\\s*\\{[\\s\\S]*?\\bnamespace\\s+" + last + "\\s*=");
  let best = null, bestScore = 0;
  for (const root of roots) {
    for (const abs of indexHeaders(root)) {
      const bn = path.basename(abs);
      if (bn !== last + ".hpp" && bn !== last + ".gen.hpp") continue;
      const dirBase = path.basename(path.dirname(abs));
      let score = bn.endsWith(".gen.hpp") ? 2 : 1; // a .gen module is the merged, importable header
      if (parent && dirBase === parent) score = 3;       // .../parent/last.hpp (a submodule)
      else if (!parent && dirBase === last) score = 3;   // .../last/last.hpp (an umbrella header)
      else {
        try { if (bridge.test(fs.readFileSync(abs, "utf8"))) score = 2; } catch (_e) { /* ignore */ }
      }
      if (score > bestScore) { bestScore = score; best = abs; }
    }
  }
  if (best) _headerCache.set(modPath, best);
  trace(`resolve ${modPath} -> ${best || "MISS"} (roots: ${roots.join(" | ")})`);
  return best;
}

// Resolve a dotted module to its `.purr` SOURCE — for modules that are NOT compiled to a header but
// imported straight from source, Python-style: `import check` where `check.purr` sits next to the
// importing file (a test helper, a sibling utility). Searches the importing file's own directory
// FIRST (where purrc inserts the source dir as the first --import-root), then the configured roots.
// HITS cached per (modPath, docDir) and re-validated; misses retried every time.
const _purrModCache = new Map();
function resolvePurrModule(modPath, docDir) {
  const key = docDir + "\0" + modPath;
  const cached = _purrModCache.get(key);
  if (cached && fs.existsSync(cached)) return cached;
  _purrModCache.delete(key);
  const segs = modPath.split(".");
  const last = segs[segs.length - 1];
  const rels = [
    segs.join("/") + ".purr",
    segs.join("/") + "/" + last + ".purr",
    last + ".purr",
    last + "/" + last + ".purr",
  ];
  let found = null;
  for (const root of [docDir, ...moduleRoots(docDir)]) {
    if (!root) continue;
    for (const r of rels) {
      const abs = path.join(root, r);
      if (fs.existsSync(abs)) { found = abs; break; }
    }
    if (found) break;
  }
  if (found) _purrModCache.set(key, found);
  trace(`resolve(.purr) ${modPath} -> ${found || "MISS"}`);
  return found;
}

function isDir(p) {
  try { return fs.statSync(p).isDirectory(); } catch (_e) { return false; }
}

// The folded base header of a .purr module: a hand-written C++ file in the SAME directory with the
// SAME stem, whose declarations purrc weaves into the module (`textlex.purr` → `textlex.gen.hpp`, the
// merged header, else `textlex.hpp`, the raw base). Lets a bare symbol used in the .purr body but
// DEFINED in the base — a getter, an `enum class`, a `struct`, a character-class helper like
// `lower_char` — resolve to that header. This is the SECOND hop: from a from-import you land in the
// .purr; from the .purr implementation you land in its header.
function foldedBaseHeader(docPath) {
  if (!docPath || !docPath.endsWith(".purr")) return null;
  const dir = path.dirname(docPath);
  const stem = path.basename(docPath, ".purr");
  for (const cand of [path.join(dir, stem + ".gen.hpp"), path.join(dir, stem + ".hpp")]) {
    if (fs.existsSync(cand)) return cand;
  }
  return null;
}

// Recursively list *.purr files under `dir` (bounded, skipping build/vendor dirs), briefly cached like
// the header index — a source file created after activation must appear on the very next lookup.
const _purrIndex = new Map(); // dir -> { at, out: [absolute .purr paths] }
function indexPurrFiles(dir) {
  const hit = _purrIndex.get(dir);
  if (hit && Date.now() - hit.at < HPP_INDEX_TTL_MS) return hit.out;
  const out = [];
  const SKIP = new Set([
    "node_modules", ".git", "build", "build-release", "build-headless",
    "dist", "out", ".cache", "cmake-build-debug", "cmake-build-release",
  ]);
  const walk = (d, depth) => {
    if (depth > 9 || out.length > 40000) return;
    let ents;
    try { ents = fs.readdirSync(d, { withFileTypes: true }); } catch (_e) { return; }
    for (const e of ents) {
      if (e.name.startsWith(".")) continue;
      const full = path.join(d, e.name);
      if (e.isDirectory()) { if (!SKIP.has(e.name)) walk(full, depth + 1); }
      else if (e.isFile() && e.name.endsWith(".purr")) out.push(full);
    }
  };
  try { walk(dir, 0); } catch (_e) { /* ignore */ }
  _purrIndex.set(dir, { at: Date.now(), out });
  return out;
}

// The on-disk directory(ies) backing a package named `head`: a `head/` subdir of any import root
// (the usual package layout — the workspace folder is always a root). Mirrors how purrc resolves a
// dotted import by its FIRST segment.
function packageDirs(head, docDir) {
  const out = [];
  for (const root of moduleRoots(docDir)) {
    const sub = path.join(root, head);
    if (isDir(sub)) out.push(sub);
  }
  return out;
}

// Resolve a from-imported, re-exported symbol (`import StrText, scan, kind_name from pkg.textlex`)
// to its DEFINITION — source-first. purrc resolves a dotted import by its FIRST segment (`pkg` →
// pkg/pkg.hpp) and re-exports the tail's symbols into that package's namespace; the real file can
// be nested anywhere under the package (here pkg/text/lexer.purr), so naive dotted→path
// resolution misses it. So: (1) scan the package's .purr sources for the symbol's definition, then
// (2) fall back to the package header — following #includes into the folded base / generated submodule
// headers — for symbols that live only in C++ (e.g. `kind_name`, `LexKind`). Returns { file, line }.
function resolveExportedSymbol(modPath, symbol, docDir) {
  const head = modPath.split(".")[0];
  // 1) Source-first: the .purr file under the package that DEFINES `symbol` (a fn, struct, interface,
  //    or enum). Covers StrText / scan / the `interface TextSource`.
  for (const pkgDir of packageDirs(head, docDir)) {
    for (const abs of indexPurrFiles(pkgDir)) {
      const defs = parsePurrFile(abs);
      const e = defs.functions.get(symbol) || defs.types.get(symbol);
      if (e) { trace(`export ${modPath}.${symbol} -> ${abs}:${e.line}`); return { file: abs, line: e.line }; }
    }
  }
  // 2) Header fallback: the package header (by first segment), following its #includes to the header
  //    that actually declares the symbol — the hand-written folded base or the generated .gen.hpp.
  const hdr = resolveModuleHeader(head, docDir) || resolveModuleHeader(modPath, docDir);
  const found = hdr && findHeaderEntityDeep(hdr, symbol, {});
  if (found) { trace(`export ${modPath}.${symbol} -> ${found.hdr}:${found.ent.line} (header)`); return { file: found.hdr, line: found.ent.line }; }
  trace(`export ${modPath}.${symbol} -> MISS`);
  return null;
}

// The file's mtime (ms), or -1 when unreadable — the freshness key for the text/defs caches.
function mtimeOf(abs) {
  try { return fs.statSync(abs).mtimeMs; } catch (_e) { return -1; }
}

// Parse an imported `.purr` source's declarations (types / methods / top-level fns), reusing the same
// parseDefs scanner the open-document path uses, so a sibling-source module hovers identically to a
// header-backed one. Cached per file mtime, so an edited module re-parses.
const _purrDefsCache = new Map(); // abs -> { m: mtimeMs, defs }
function parsePurrFile(abs) {
  const m = mtimeOf(abs);
  const hit = _purrDefsCache.get(abs);
  if (hit && hit.m === m) return hit.defs;
  let defs = { types: new Map(), methods: new Map(), functions: new Map() };
  try { defs = parseDefs(fs.readFileSync(abs, "utf8")); } catch (_e) { /* ignore */ }
  _purrDefsCache.set(abs, { m, defs });
  return defs;
}

const _headerTextCache = new Map(); // abs path -> { m: mtimeMs, txt }
function readHeader(abs) {
  const m = mtimeOf(abs);
  const hit = _headerTextCache.get(abs);
  if (hit && hit.m === m) return hit.txt;
  let txt = "";
  try { txt = fs.readFileSync(abs, "utf8"); } catch (_e) { /* ignore */ }
  _headerTextCache.set(abs, { m, txt });
  return txt;
}

// Extract the Doxygen-style doc block (`/** … */` or `///` lines) immediately above a header
// declaration line, returned as plain prose+tags text (parsed later by parsePurrDoc, which the
// stdlib and .purr paths already share — the `@param/@complexity/@alloc/@test` convention is
// identical in the C++ headers).
function docAbove(lines, declIdx) {
  let k = declIdx - 1;
  while (k >= 0) {
    const t = lines[k].trim();
    if (t === "" || /^(\[\[|template\b|requires\b|inline\b|static\b|constexpr\b|friend\b|explicit\b|virtual\b|\[\[nodiscard\]\])/.test(t)) { k--; continue; }
    break;
  }
  if (k < 0) return "";
  if (/^\s*\/\/\//.test(lines[k])) {
    const docs = [];
    while (k >= 0 && /^\s*\/\/\//.test(lines[k])) { docs.unshift(lines[k].replace(/^\s*\/\/\/<?\s?/, "")); k--; }
    return docs.join("\n").trim();
  }
  if (!/\*\//.test(lines[k])) return "";
  const block = [];
  while (k >= 0) {
    block.unshift(lines[k]);
    if (/\/\*\*?/.test(lines[k])) break;
    k--;
  }
  return block.join("\n")
    .replace(/^\s*\/\*\*?/, "")
    .replace(/\*\/\s*$/, "")
    .split("\n")
    .map((l) => l.replace(/^\s*\*\s?/, ""))
    .join("\n")
    .trim();
}

// Find the declaration of `name` in a header. A name is often BOTH a TYPE and a CALLABLE of the same
// spelling — a `class State` and its constructor `State(...)`, or a struct plus a same-named factory —
// so collect the first of each and choose by USAGE: `opts.call` (the name is written `name(...)`)
// prefers the constructor/function; otherwise the type wins. Returns { name, signature, line, doc,
// kind: "type"|"constructor"|"function" } or null. Signature is gathered across continuation lines.
function parseHeaderEntity(headerText, name, opts = {}) {
  const lines = headerText.split(/\r?\n/);
  const esc = name.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const classRe = new RegExp("\\b(class|struct)\\s+" + esc + "\\b");
  // A cheatah `interface` compiles to a C++20 `concept` — treat it as a type so a from-imported
  // interface resolves through the generated header (`concept TextSource = …`).
  const conceptRe = new RegExp("\\bconcept\\s+" + esc + "\\b");
  // A cheatah `enum` compiles to a C++ `enum class` — treat it as a type so an enum from the module's
  // folded base header (`enum class SymbolKind { … }`) resolves.
  const enumRe = new RegExp("\\benum\\s+(?:class\\s+|struct\\s+)?" + esc + "\\b");
  const fnRe = new RegExp("\\b" + esc + "\\s*\\(");
  const gather = (i, kind) => {
    let sig = lines[i].trim();
    for (let j = i; j < lines.length && j < i + 6 && !/[;{]/.test(lines[j]); ) {
      j++;
      if (j < lines.length) sig += " " + lines[j].trim();
    }
    sig = sig.replace(/\s*[{;].*$/, "").replace(/\s+/g, " ").trim();
    return { name, signature: sig, line: i, doc: docAbove(lines, i), kind };
  };
  let typeMatch = null, fnMatch = null;
  for (let i = 0; i < lines.length && !(typeMatch && fnMatch); i++) {
    const t = lines[i];
    if (/^\s*(\/\/|\*|#)/.test(t)) continue; // skip comment lines
    if (!typeMatch && (classRe.test(t) || conceptRe.test(t) || enumRe.test(t))) typeMatch = gather(i, "type");
    if (!fnMatch && fnRe.test(t)) {
      const before = t.slice(0, t.search(fnRe)).replace(/\s+$/, "");
      // A CONSTRUCTOR is the class's name with NO return type: `name(...)`, optionally preceded by a
      // declaration specifier (explicit/constexpr/inline/...). A free function/factory is preceded by
      // a return-type token. Everything else with `name(` is a call/use, not a declaration — reject a
      // qualified/member use (`mod::name(` / `obj.name(`), an assignment, or a keyword-prefixed call.
      const ctorLike = before === "" || /\b(explicit|constexpr|inline|virtual|static|friend)$/.test(before);
      const fnLike = !/[.:]$/.test(before) && !before.includes("=") &&
        !/\b(return|case|new|delete|sizeof|and|or|not|in)$/.test(before) && /[\w>*&\]]$/.test(before);
      if (ctorLike || fnLike) fnMatch = gather(i, ctorLike ? "constructor" : "function");
    }
  }
  // A constructor only makes sense alongside its type; if there's no type, a no-return-type match was
  // a stray call, so fall back to the type (none) → null rather than mislabel it.
  if (fnMatch && fnMatch.kind === "constructor" && !typeMatch) fnMatch.kind = "function";
  return opts.call ? (fnMatch || typeMatch) : (typeMatch || fnMatch);
}

// Resolve a `#include "rel"` the way the compiler does: relative to the including header first, then
// against the configured module roots (-I dirs), then — since headers include by `-I` path, e.g.
// `learning/rl/rl.hpp` does `#include "value.hpp"` resolved via `-I learning` to `learning/value.hpp`
// — the nearest indexed header of that basename (the one sharing the longest path with the includer).
function resolveInclude(rel, fromDir) {
  const here = path.resolve(fromDir, rel);
  if (fs.existsSync(here)) return here;
  for (const root of moduleRoots(fromDir)) {
    const direct = path.join(root, rel);
    if (fs.existsSync(direct)) return direct;
  }
  const base = path.basename(rel);
  let best = null, bestShared = -1;
  for (const root of moduleRoots(fromDir)) {
    for (const h of indexHeaders(root)) {
      if (path.basename(h) !== base) continue;
      let shared = 0;
      const a = h.split(path.sep), b = fromDir.split(path.sep);
      while (shared < a.length && shared < b.length && a[shared] === b[shared]) shared++;
      if (shared > bestShared) { bestShared = shared; best = h; }
    }
  }
  return best;
}

// Find `name` in `hdrAbs`, FOLLOWING the header's `#include "..."` directives when it isn't declared
// there directly. A module umbrella often re-exports from a sibling header — e.g. `learning/rl/rl.hpp`
// does `#include "value.hpp"` + `using value::value_at;`, so the real declaration (and its docs) live
// in value.hpp. Returns { ent, hdr } from the header that actually declares it, so the hover shows the
// right signature and "defined in" target. Depth- and cycle-bounded.
function findHeaderEntityDeep(hdrAbs, name, opts = {}, depth = 4, seen = new Set()) {
  if (!hdrAbs || depth < 0 || seen.has(hdrAbs)) return null;
  seen.add(hdrAbs);
  const txt = readHeader(hdrAbs);
  if (!txt) return null;
  const ent = parseHeaderEntity(txt, name, opts);
  if (ent) return { ent, hdr: hdrAbs };
  const dir = path.dirname(hdrAbs);
  const incRe = /^[ \t]*#[ \t]*include[ \t]*"([^"]+)"/gm;
  let m;
  while ((m = incRe.exec(txt))) {
    const inc = resolveInclude(m[1], dir);
    if (inc) {
      const r = findHeaderEntityDeep(inc, name, opts, depth - 1, seen);
      if (r) return r;
    }
  }
  return null;
}

// Is the hovered/clicked `range` immediately followed by `(` — i.e. a call/constructor usage rather
// than a bare type reference? (Lets the resolver pick the constructor over the class, and vice versa.)
function isCallUsage(document, range) {
  const rest = document.lineAt(range.end.line).text.slice(range.end.character);
  return /^\s*\(/.test(rest);
}

function fmtNs(ns) {
  return ns < 100 ? `${ns.toFixed(2)} ns/call` : `${ns.toFixed(0)} ns/call`;
}

// One-line "Performance" summary from the merged @perf data + provenance versions.
function perfLine(p, meta) {
  if (!p) return null;
  if (p.kind === "numpy") return "numeric — see the NumPy comparison in the docs";
  if (p.kind === "note") return p.note;
  // Numeric-core entries (ndarray/linalg) carry a hand-maintained NumPy comparison in
  // MICROSECONDS (cheatah_us/numpy_us) rather than the ns/speedup shape below. Render it
  // directly — and, crucially, never throw: a malformed/foreign perf shape must not take
  // down hover or autocomplete for the whole module (that hid every linalg/ndarray symbol).
  if (p.kind === "numpy_cmp" || p.cheatah_us != null) {
    const fmtUs = (us) => `${us.toFixed(2)} µs/call`;
    if (p.cheatah_us == null) return null;
    let s = `**${fmtUs(p.cheatah_us)}** in cheatah`;
    if (p.numpy_us != null) {
      const faster = p.cheatah_us <= p.numpy_us;
      const factor = faster ? p.numpy_us / p.cheatah_us : p.cheatah_us / p.numpy_us;
      const tgt = `NumPy ${meta.numpy || ""}`.trim();
      s += ` · ${fmtUs(p.numpy_us)} in ${tgt} · **≈${factor.toFixed(1)}× ${faster ? "faster" : "slower"}**`;
    }
    if (p.dims) s += ` · ${p.dims}`;
    return s;
  }
  if (p.cheatah_ns == null) return null;  // unknown perf shape — don't crash the provider
  let s = `**${fmtNs(p.cheatah_ns)}** in cheatah`;
  const cmp = p.compare_ns != null ? p.compare_ns : p.python_ns;
  if (cmp != null && p.speedup != null) {
    const tgt = p.vs === "numpy" ? `NumPy ${meta.numpy || ""}`.trim() : `CPython ${meta.cpython || "3.x"}`;
    const faster = p.speedup >= 1;
    const factor = faster ? p.speedup : Math.round((10 / p.speedup)) / 10;
    s += ` · ${fmtNs(cmp)} in ${tgt} · **≈${factor}× ${faster ? "faster" : "slower"}**`;
  } else {
    s += " · *(no direct equivalent)*";
  }
  return s;
}

// Parse a .purr doc comment (the `#` block above a declaration) into the same shape a
// stdlib functions.json entry carries: { brief, detail, params, returns, tags }. The
// convention matches the stdlib headers — prose first, then @param/@return/@complexity/
// @alloc/@test/@crtest/@systest tags (a wrapped tag continues on the next line; a tag
// repeated, like several @systest entries, joins with ", "). With this, a function
// documented in an open .purr file hovers IDENTICALLY to one harvested from a generated
// or hand-written header — no header needs to exist for the local path.
function parsePurrDoc(doc) {
  const out = { brief: "", detail: "", params: [], returns: "", tags: {} };
  if (!doc) return out;
  const tagRe = /^@(param|returns?|complexity|alloc|test|crtest|systest)\b\s*(.*)$/;
  const prose = [];
  let cur = null; // the tag being collected: { kind, text: [..] }
  const flush = () => {
    if (!cur) return;
    const text = cur.text.join(" ").trim();
    if (cur.kind === "param") {
      const sp = text.indexOf(" ");
      if (sp === -1) out.params.push({ name: text, desc: "" });
      else out.params.push({ name: text.slice(0, sp), desc: text.slice(sp + 1).trim() });
    } else if (cur.kind === "return" || cur.kind === "returns") {
      out.returns = text;
    } else {
      out.tags[cur.kind] = out.tags[cur.kind] ? out.tags[cur.kind] + ", " + text : text;
    }
    cur = null;
  };
  for (const raw of doc.split("\n")) {
    const line = raw.trim();
    const m = line.match(tagRe);
    if (m) { flush(); cur = { kind: m[1], text: [m[2]] }; }
    else if (cur && line) cur.text.push(line); // a wrapped tag continuation
    else { flush(); prose.push(raw); }
  }
  flush();
  const blank = prose.findIndex((l) => l.trim() === "");
  if (blank === -1) out.brief = prose.join(" ").trim();
  else {
    out.brief = prose.slice(0, blank).join(" ").trim();
    out.detail = prose.slice(blank + 1).join("\n").trim();
  }
  return out;
}

// The shared hover body for a documented function — brief, detail, params, returns,
// plus the at-a-glance facts a purr dev wants without leaving the editor: @perf,
// @complexity, @alloc, @test/@crtest/@systest. Used by BOTH the stdlib-DB path and
// the local .purr scanner path so the popup is the same either way; the facts are
// joined with markdown hard breaks ("  \n") so EACH TAG RENDERS ON ITS OWN LINE.
function appendFnDoc(md, fn) {
  if (fn.brief) md.appendMarkdown("\n" + fn.brief + "\n");
  if (fn.detail) md.appendMarkdown("\n" + fn.detail + "\n");
  if (fn.params && fn.params.length) {
    md.appendMarkdown("\n**Parameters**\n");
    for (const p of fn.params) {
      md.appendMarkdown(`- \`${p.name}\`${p.desc ? " — " + p.desc : ""}\n`);
    }
  }
  if (fn.returns) md.appendMarkdown(`\n**Returns** — ${fn.returns}\n`);
  const t = fn.tags || {};
  const facts = [];
  const pl = perfLine(fn.perf, db.perfMeta);
  if (pl) facts.push(`$(zap) **Performance** — ${pl}`);
  if (t.complexity) facts.push(`$(watch) **Complexity** — ${t.complexity}`);
  if (t.alloc) facts.push(`$(database) **Allocation** — ${t.alloc}`);
  // A tag may hold several test names: comma-joined by the local .purr parser,
  // space-joined by Doxygen's text flattening of repeated tags. Split on either.
  const tested = [t.test, t.crtest, t.systest]
    .filter(Boolean)
    .flatMap((x) => x.split(/[,\s]+/).filter(Boolean))
    .map((s) => `\`${s}\``)
    .join(", ");
  if (tested) facts.push(`$(beaker) **Tested by** — ${tested}`);
  if (facts.length) md.appendMarkdown("\n\n---\n\n" + facts.join("  \n") + "\n");
}

// Render a stdlib function entry (functions.json, harvested from the Doxygen XML).
function renderDoc(fn) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(fn.signature, "cpp");
  appendFnDoc(md, fn);
  if (fn.srcfile) md.appendMarkdown(`\n\n*Ctrl-click to open*\n`);
  return md;
}

// Capture a dotted module prefix sitting immediately before `range` (e.g. the
// `os.path` in `os.path.join`). Returns "" when the word stands alone.
function prefixBefore(document, range) {
  const line = document.lineAt(range.start.line).text;
  let i = range.start.character;
  if (i === 0 || line[i - 1] !== ".") return "";
  i -= 1; // skip the dot
  let end = i;
  while (i > 0 && /[A-Za-z0-9_.]/.test(line[i - 1])) i -= 1;
  return line.slice(i, end).replace(/\.+$/, "");
}

// --- User-defined struct/interface/enum + function parsing (from the open .purr file)
// A lightweight, brace-depth line scanner — enough to power hover docs for the
// types, enums, fields, methods, and top-level functions a user declares in their own
// program. Returns:
//   { types: Map<name, def>, methods: Map<methodName, def[]>, functions: Map<name, fn> }
// where def = { name, kind, fulfills[], fields:[{name,type}], methods:[{name,sig,doc}],
//               members:[{name,value,doc}] (enums only), doc, text }, method entries
//   carry their owning type name, and fn = { name, sig, doc, line }.
function parseDefs(text) {
  const lines = text.split(/\r?\n/);
  const types = new Map();
  const methods = new Map();
  const functions = new Map(); // top-level `fn` definitions, with their leading comment
  let pendingDoc = []; // contiguous leading `#` comment lines

  const docOf = () => pendingDoc.join("\n").trim();
  const countBraces = (s) => (s.match(/{/g) || []).length - (s.match(/}/g) || []).length;

  for (let i = 0; i < lines.length; i++) {
    const raw = lines[i];
    const line = raw.trim();
    const cm = line.match(/^#\s?(.*)$/);
    if (cm) { pendingDoc.push(cm[1]); continue; }

    // A top-level function: capture its signature and the contiguous `#` comment block
    // right above it (the "docstring" the equivalent Python would carry), so a hover
    // over a call to a function defined in THIS file shows that comment instead of
    // falling through to a same-named stdlib header.
    const fnHead = line.match(/^fn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)/);
    if (fnHead) {
      functions.set(fnHead[1], { name: fnHead[1], sig: `fn ${fnHead[1]}(${fnHead[2]})`, doc: docOf(), line: i });
      pendingDoc = [];
      continue;
    }

    // An enum: `enum Name { A [= v], … }` — members may share the head line
    // (comma/semicolon-separated) or sit on their own lines, each with an optional
    // leading `#` comment. Stored in `types` with kind "enum".
    const enumHead = line.match(/^enum\s+([A-Za-z_][A-Za-z0-9_]*)\s*{(.*)$/);
    if (enumHead) {
      const ename = enumHead[1];
      const edef = { name: ename, kind: "enum", fulfills: [], fields: [], methods: [], members: [], doc: docOf(), text: raw, line: i };
      pendingDoc = [];
      let memberDoc = [];
      const addMembers = (chunk) => {
        // Peel off a trailing inline `# comment` (its own doc for the members here),
        // then anything from a closing brace onward, before splitting into members.
        let inlineDoc = "";
        const hash = chunk.indexOf("#");
        if (hash !== -1) { inlineDoc = chunk.slice(hash + 1).trim(); chunk = chunk.slice(0, hash); }
        chunk = chunk.replace(/}.*$/, "");
        for (const tok of chunk.split(/[,;]/)) {
          const m = tok.trim().match(/^([A-Za-z_][A-Za-z0-9_]*)\s*(?:=\s*(.+))?$/);
          if (m) edef.members.push({ name: m[1], value: m[2] ? m[2].trim() : null, doc: memberDoc.join("\n").trim() || inlineDoc });
        }
        memberDoc = [];
      };
      addMembers(enumHead[2]); // members sharing the head line after `{`
      let depth = countBraces(raw);
      const bodyLines = [raw];
      for (i = i + 1; i < lines.length && depth > 0; i++) {
        const ln = lines[i];
        bodyLines.push(ln);
        const t = ln.trim();
        const mc = t.match(/^#\s?(.*)$/);
        if (mc) { memberDoc.push(mc[1]); depth += countBraces(ln); continue; }
        addMembers(t);
        depth += countBraces(ln);
      }
      i -= 1; // the for-loop will ++; we consumed up to the closing brace
      edef.text = bodyLines.join("\n");
      types.set(ename, edef);
      continue;
    }

    const head = line.match(/^(struct|interface)\s+([A-Za-z_][A-Za-z0-9_]*)\s*(:\s*([A-Za-z0-9_,\s]+))?\s*{/);
    if (!head) { if (line) pendingDoc = []; continue; }

    const kind = head[1];
    const name = head[2];
    const fulfills = head[4] ? head[4].split(",").map((s) => s.trim()).filter(Boolean) : [];
    const def = { name, kind, fulfills, fields: [], methods: [], doc: docOf(), text: "", line: i };
    pendingDoc = [];

    // Walk the body by brace depth (depth 1 = struct body; methods open/close deeper).
    let depth = countBraces(raw);
    const bodyLines = [raw];
    let memberDoc = [];
    for (i = i + 1; i < lines.length && depth > 0; i++) {
      const ln = lines[i];
      bodyLines.push(ln);
      const t = ln.trim();
      const mc = t.match(/^#\s?(.*)$/);
      if (mc) { memberDoc.push(mc[1]); depth += countBraces(ln); continue; }
      if (depth === 1) {
        const fn = t.match(/^fn\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)/);
        const fld = t.match(/^([A-Za-z_][A-Za-z0-9_]*)\s*:\s*([A-Za-z0-9_\[\], ]+)/);
        if (fn) {
          const m = { name: fn[1], sig: `fn ${fn[1]}(${fn[2]})`, doc: memberDoc.join("\n").trim(), type: name, kind, line: i };
          def.methods.push(m);
          const arr = methods.get(fn[1]) || [];
          arr.push(m);
          methods.set(fn[1], arr);
        } else if (fld) {
          def.fields.push({ name: fld[1], type: fld[2].trim() });
        }
      }
      memberDoc = t === "" ? memberDoc : [];
      depth += countBraces(ln);
    }
    i -= 1; // the for-loop will ++; we consumed up to the closing brace
    def.text = bodyLines.join("\n");
    types.set(name, def);
  }
  return { types, methods, functions };
}

function renderType(def) {
  const md = new vscode.MarkdownString(undefined, true);
  const head = def.kind + " " + def.name + (def.fulfills.length ? " : " + def.fulfills.join(", ") : "");
  md.appendCodeblock(head + " { … }", "cheatah");
  const d = parsePurrDoc(def.doc); // struct/enum docs share the @tag convention
  appendFnDoc(md, d);
  if (def.kind === "enum") {
    if (def.members && def.members.length) {
      md.appendMarkdown("\n**Members**\n");
      for (const m of def.members) {
        const val = m.value != null ? " = " + m.value : "";
        const note = m.doc ? " — " + parsePurrDoc(m.doc).brief : "";
        md.appendMarkdown(`- \`${def.name}.${m.name}\`${val}${note}\n`);
      }
    }
    md.appendMarkdown("\n*A scoped enum (a C++ `enum class`).*\n");
    return md;
  }
  if (def.fields.length) {
    md.appendMarkdown("\n**Fields**\n");
    for (const f of def.fields) md.appendMarkdown(`- \`${f.name}: ${f.type}\`\n`);
  }
  if (def.methods.length) {
    md.appendMarkdown("\n**Methods**\n");
    for (const m of def.methods) {
      const brief = m.doc ? parsePurrDoc(m.doc).brief : "";
      md.appendMarkdown(`- \`${m.sig}\`${brief ? " — " + brief : ""}\n`);
    }
  }
  if (def.fulfills.length) md.appendMarkdown(`\n*Implements* ${def.fulfills.join(", ")}\n`);
  return md;
}

function renderMember(m) {
  const md = new vscode.MarkdownString(undefined, true);
  if (m.field) {
    md.appendCodeblock(`${m.field.name}: ${m.field.type}`, "cheatah");
    md.appendMarkdown(`\nField of \`${m.owner}\`.\n`);
    return md;
  }
  md.appendCodeblock(m.sig, "cheatah");
  appendFnDoc(md, parsePurrDoc(m.doc));
  md.appendMarkdown(`\nMethod of \`${m.type}\`.\n`);
  return md;
}

// A top-level user function: its signature plus the comment block above its `fn`
// definition (the local "docstring"), rendered through the same structured layout as a
// stdlib entry — so a local function hovers the same as an imported one.
function renderFunction(f, where) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(f.sig, "cheatah");
  appendFnDoc(md, parsePurrDoc(f.doc));
  md.appendMarkdown("\n*" + (where || "Defined in this file.") + "*\n");
  return md;
}

// A scoped-enum member: `Color.RED [= value]`, plus any comment above it.
function renderEnumMember(edef, mem) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(`${edef.name}.${mem.name}${mem.value != null ? " = " + mem.value : ""}`, "cheatah");
  if (mem.doc) md.appendMarkdown("\n" + mem.doc + "\n");
  md.appendMarkdown(`\nMember of enum \`${edef.name}\`.\n`);
  return md;
}

function renderModule(modKey) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock("import " + modKey, "cheatah");
  const fns = db.byModule.get(modKey) || [];
  md.appendMarkdown(`\nThe \`${modKey}\` standard-library module${fns.length ? ` — ${fns.length} functions` : ""}.\n`);
  const hdr = db.moduleHeader.get(modKey);
  if (hdr) md.appendMarkdown(`\n*Ctrl-click to open*\n`);
  return md;
}

// A function/class harvested live from a USER module's header — same structured layout as a
// stdlib entry, so an imported user function hovers identically to a stdlib one.
function renderHeaderEntity(ent, hdrAbs) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(ent.signature, "cpp");
  appendFnDoc(md, parsePurrDoc(ent.doc));
  md.appendMarkdown(`\n\n*Ctrl-click to open*\n`);
  return md;
}

// A FIELD harvested from a module header's struct — `desc.streaming`, `d.handle`, a designated
// initializer — with the doc comment above its declaration.
function renderHeaderField(f) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(f.decl, "cpp");
  appendFnDoc(md, parsePurrDoc(f.doc));
  md.appendMarkdown(`\nField of \`${f.owner}\`.\n`);
  md.appendMarkdown(`\n*Ctrl-click to open*\n`);
  return md;
}

// The optional-pattern accessors on a fallible module call's result: `v.has_value()` /
// `v.value()` where `let v = mod.open_thing(…)` returned `std::optional<T>`. Documented in terms
// of the ORIGIN call and the INNER type, which is what the reader actually wants to know.
function renderOptionalMethod(varName, word, inner, v) {
  const md = new vscode.MarkdownString(undefined, true);
  if (word === "has_value") {
    md.appendCodeblock(`${varName}.has_value() -> bool`, "cheatah");
    md.appendMarkdown(
      `\nWhether \`${v.fn}\` produced a \`${inner}\` — \`${v.fn}\` returns ` +
      `\`std::optional<${inner}>\` (the optional pattern: failure is an empty optional, ` +
      `never a sentinel or an exception).\n`);
  } else {
    md.appendCodeblock(`${varName}.value() -> ${inner}`, "cheatah");
    md.appendMarkdown(
      `\nThe \`${inner}\` inside the optional that \`${v.fn}\` returned. Only call after ` +
      `\`${varName}.has_value()\` — an empty optional throws.\n`);
  }
  md.appendMarkdown(`\n*Ctrl-click to open \`${inner}\`*\n`);
  return md;
}

// A user module name / import alias → a short "import" card linking to its header.
function renderUserModule(modPath, hdrAbs) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock("import " + modPath, "cheatah");
  md.appendMarkdown(`\nThe \`${modPath}\` module.\n`);
  if (hdrAbs) md.appendMarkdown(`\n*Ctrl-click to open*\n`);
  return md;
}

// ---- PACKAGE SYMBOL DBs: hover + semantic coloring for a module's exported API -------
// A cheatah package may ship a `symbols.json` next to a module path (e.g. cheatah-gpu's
// gpu/vulkan/symbols.json for `import gpu.vulkan`): { module, symbols: { Name: { kind,
// vk, doc } } }. Generic — any package can provide one — so the editor can color a
// member by its real kind (function vs type vs constant; a `vk.Instance()` call still
// reads as a type) and pop up its documentation link. Resolved from the same roots as
// module headers; cached per module path.
const _symbolsCache = new Map(); // dotted module path -> { file, m: mtimeMs, syms } (HITS only)
function loadModuleSymbols(modPath, docDir) {
  if (!modPath) return null;
  const hit = _symbolsCache.get(modPath);
  if (hit && mtimeOf(hit.file) === hit.m) return hit.syms;
  _symbolsCache.delete(modPath);
  const rel = modPath.split(".").join(path.sep);
  for (const root of moduleRoots(docDir)) {
    const cand = path.join(root, rel, "symbols.json");
    if (fs.existsSync(cand)) {
      let syms = null;
      try { syms = JSON.parse(fs.readFileSync(cand, "utf8")).symbols || null; } catch (_e) { syms = null; }
      if (syms) {
        _symbolsCache.set(modPath, { file: cand, m: mtimeOf(cand), syms });
        return syms;
      }
    }
  }
  return null;
}

// The semantic token index for a package symbol's kind (see semanticLegend): functions
// color as calls, every Vulkan type (struct/handle/enum/union/flags) as a type, and enum
// values / constants as enum members.
function symbolTokenType(kind) {
  if (kind === "function") return 3;            // function
  if (kind === "constant") return 2;            // enumMember
  return 1;                                     // type (struct, handle, enum, union, bitmask)
}

// The framework a package module belongs to, for hover labels (gpu.vulkan -> Vulkan, gpu.metal ->
// Metal, gpu.metal4 -> Metal 4). Generic: any package can ship a symbol DB; the module path names it.
function frameworkLabel(modPath) {
  const p = modPath || "";
  if (/metal4/.test(p)) return "Metal 4";
  if (/metal/.test(p)) return "Metal";
  if (/vulkan/.test(p)) return "Vulkan";
  const last = p.split(".").pop() || "module";
  return last.charAt(0).toUpperCase() + last.slice(1);
}

// Hover card for a package symbol: its qualified name, kind, the underlying native name, and a link to
// that object's documentation page. Module-aware so a Metal symbol reads "Metal class", not "Vulkan".
function renderModuleSymbol(localName, name, info, modPath) {
  const md = new vscode.MarkdownString(undefined, true);
  md.appendCodeblock(`${localName}.${name}`, "cheatah");
  const fw = frameworkLabel(modPath);
  const kinds = {
    function: "function", struct: "struct", handle: "handle", enum: "enum",
    union: "union", bitmask: "flags", constant: "constant", class: "class",
  };
  const kind = kinds[info.kind] || info.kind || "symbol";
  const native = info.vk || info.native;   // Vulkan DB uses `vk`, Metal DB uses `native`
  md.appendMarkdown(`\n${fw} ${kind}${native ? ` — \`${native}\`` : ""}\n`);
  if (info.doc) md.appendMarkdown(`\n[📖 ${fw} documentation ↗](${info.doc})\n`);
  return md;
}

const hoverProvider = {
  provideHover(document, position) {
    const range = document.getWordRangeAtPosition(position, /[A-Za-z_][A-Za-z0-9_]*/);
    if (!range) return undefined;
    const word = document.getText(range);
    const prefix = prefixBefore(document, range);
    const docDir = path.dirname(document.uri.fsPath);
    const defs = parseDefs(document.getText());
    // When the prefix names an imported MODULE (a stdlib module or a user import/alias), `prefix.word`
    // is a MODULE member — never a local method/field that merely shares the name. Resolve it through
    // the module path below; the local-member lookups are skipped so e.g. `dq.learn` (module) doesn't
    // get confused with a local `learn` function, and vice versa.
    const imp = parseImports(document.getText());
    const prefixIsModule =
      !!prefix && (imp.pathOf.has(prefix) || imp.locals.has(prefix) || db.moduleHeader.has(prefix));

    // 1. Hovering a user struct/interface type name → show its definition.
    if (defs.types.has(word)) return new vscode.Hover(renderType(defs.types.get(word)), range);

    // 1b. Hovering a module name (e.g. `math` in `import math` / `math.sqrt`) → the module.
    const modKey = moduleKeyAt(word, prefix);
    if (modKey) return new vscode.Hover(renderModule(modKey), range);

    // 1c. A member of a package that ships a symbol DB (e.g. `vk.CreateInstance`,
    // `vk.ApplicationInfo`, `vk.STRUCTURE_TYPE_*` for `import gpu.vulkan as vk`) → its kind
    // and a link to the official documentation.
    if (prefix && imp.pathOf.has(prefix)) {
      const mp = imp.pathOf.get(prefix);
      const syms = loadModuleSymbols(mp, docDir);
      if (syms && syms[word]) return new vscode.Hover(renderModuleSymbol(prefix, word, syms[word], mp), range);
    }

    // 2. Hovering a member after a LOCAL `obj.` (not a module) → an enum member, user method, or field.
    if (prefix && !prefixIsModule) {
      const et = defs.types.get(prefix);
      if (et && et.kind === "enum") {
        const mem = et.members.find((x) => x.name === word);
        if (mem) return new vscode.Hover(renderEnumMember(et, mem), range);
      }
      const ms = defs.methods.get(word);
      if (ms && ms.length) return new vscode.Hover(renderMember(ms[0]), range);
      for (const def of defs.types.values()) {
        const f = def.fields.find((x) => x.name === word);
        if (f) return new vscode.Hover(renderMember({ field: f, owner: def.name }), range);
      }
      // A member of a LOCAL var built from an imported module (`let m = geometry.Mesh(…)`;
      // hover `m.area`) → that method/field declaration in the module's header. A var whose
      // origin returned `std::optional<T>` also documents the optional accessors themselves
      // (`v.value()` / `v.has_value()`), and an UNWRAPPED var (`let d = v.value()`) resolves
      // its members as fields/methods of the inner T.
      const mv = parseModuleVars(document.getText(), imp);
      if (mv.has(prefix)) {
        const v = mv.get(prefix);
        const vt = moduleVarType(v, docDir);
        if (vt && vt.optional && !v.unwrapped && (word === "value" || word === "has_value")) {
          return new vscode.Hover(renderOptionalMethod(prefix, word, vt.typeName, v), range);
        }
        const hdr = resolveModuleHeader(v.modPath, docDir);
        const found = hdr && findHeaderEntityDeep(hdr, word, { call: isCallUsage(document, range) });
        if (found) return new vscode.Hover(renderHeaderEntity(found.ent, found.hdr), range);
        if (vt) {
          const f = parseStructField(readHeader(vt.hdr), vt.typeName, word);
          if (f) return new vscode.Hover(renderHeaderField(f), range);
        }
      }
    }

    // 2b. A designated-init field (`.streaming = true` inside `mod.ThingDesc({ … })`) — no
    // prefix hangs on the word, so recover the constructor head upward and resolve the field
    // in that struct's declaring header.
    if (!prefix && isDesignatedInit(document, range)) {
      const di = designatedInitType(document, position, imp);
      if (di) {
        const hdr = resolveModuleHeader(di.modPath, docDir);
        const owner = hdr && findHeaderEntityDeep(hdr, di.type, {});
        const f = owner && parseStructField(readHeader(owner.hdr), di.type, word);
        if (f) return new vscode.Hover(renderHeaderField(f), range);
      }
    }

    // 2c. A variable → the C++ type the backend deduced for it (see `purrc --types` below).
    // Before the function and stdlib fallbacks, so a variable named `sum` or `len` shows its
    // own type rather than the builtin's documentation.
    if (!prefix) {
      const typed = variableHover(document, position, range, word);
      if (typed) return typed;
    }

    // 3. A top-level function defined in THIS file → its nearby comment. Checked before
    // the stdlib database so a local function never shows an unrelated same-named header.
    if (!prefix && defs.functions.has(word)) {
      return new vscode.Hover(renderFunction(defs.functions.get(word)), range);
    }

    // 3b. A bare from-imported symbol (`import scan, StrText from pkg.textlex`) → its doc,
    // source-first: the declaring .purr's type/function, else the folded/generated header entity.
    if (!prefix && imp.fromSym.has(word)) {
      const modPath = imp.fromSym.get(word);
      const head = modPath.split(".")[0];
      for (const pkgDir of packageDirs(head, docDir)) {
        for (const abs of indexPurrFiles(pkgDir)) {
          const d = parsePurrFile(abs);
          if (d.types.has(word)) return new vscode.Hover(renderType(d.types.get(word)), range);
          if (d.functions.has(word)) return new vscode.Hover(renderFunction(d.functions.get(word)), range);
        }
      }
      const hdr = resolveModuleHeader(head, docDir) || resolveModuleHeader(modPath, docDir);
      const found = hdr && findHeaderEntityDeep(hdr, word, { call: isCallUsage(document, range) });
      if (found) return new vscode.Hover(renderHeaderEntity(found.ent, found.hdr), range);
    }

    // 3c. A bare symbol defined in THIS file's folded base header (`lower_char`, `Symbol`, the
    // module's own `slice`) → the header entity's doc. Before the stdlib DB so the module's own
    // symbol wins over a same-named builtin.
    if (!prefix) {
      const base = foldedBaseHeader(document.uri.fsPath);
      const found = base && findHeaderEntityDeep(base, word, { call: isCallUsage(document, range) });
      if (found) return new vscode.Hover(renderHeaderEntity(found.ent, found.hdr), range);
    }

    // 4. Fall back to the stdlib/builtins database (modules + UFCS builtins).
    const fn =
      (prefix && db.byQualified.get(prefix + "." + word)) || db.byQualified.get(word);
    if (fn) return new vscode.Hover(renderDoc(fn), range);

    // 5. USER MODULES: a function/class from an imported header (resolved from the workspace),
    // or the module name / alias itself. Generic — no project paths baked in.
    if (prefix && imp.pathOf.has(prefix)) {
      const modPath = imp.pathOf.get(prefix);
      const hdr = resolveModuleHeader(modPath, docDir);
      if (hdr) {
        const found = findHeaderEntityDeep(hdr, word, { call: isCallUsage(document, range) });
        if (found) return new vscode.Hover(renderHeaderEntity(found.ent, found.hdr), range);
      }
      // Fallback: a module imported straight from a sibling .purr SOURCE (no compiled header) —
      // e.g. `import check` where check.purr sits next to this file. Parse it and hover the fn/type.
      const purr = resolvePurrModule(modPath, docDir);
      if (purr) {
        const p = parsePurrFile(purr);
        const where = "Defined in `" + path.basename(purr) + "`.";
        if (p.functions.has(word)) return new vscode.Hover(renderFunction(p.functions.get(word), where), range);
        if (p.types.has(word)) return new vscode.Hover(renderType(p.types.get(word)), range);
      }
    }
    if (!prefix && imp.locals.has(word)) {
      const mp = imp.pathOf.get(word) || word;
      return new vscode.Hover(renderUserModule(mp, resolveModuleHeader(mp, docDir) || resolvePurrModule(mp, docDir)), range);
    }
    return undefined;
  },
};

// Resolve a stdlib header path (e.g. "stdlib/math/math.hpp") to an absolute file that
// exists, so control-click can open it. Tries, in order: the `cheatah.root` setting
// (a purrc/runtime install), each open workspace folder (a dev in the cheatah repo),
// then the headers bundled inside the extension itself (so it works anywhere). The
// QA gate refreshes both the bundled headers and the installed extension.
function resolveHeader(srcfile) {
  const roots = [];
  const cfg = vscode.workspace.getConfiguration("cheatah").get("root");
  if (cfg) roots.push(cfg);
  for (const wf of vscode.workspace.workspaceFolders || []) roots.push(wf.uri.fsPath);
  if (EXT_ROOT) roots.push(path.join(EXT_ROOT, "headers"));
  for (const r of roots) {
    const abs = path.join(r, srcfile);
    if (fs.existsSync(abs)) return abs;
  }
  return null;
}

const definitionProvider = {
  provideDefinition(document, position) {
    const range = document.getWordRangeAtPosition(position, /[A-Za-z_][A-Za-z0-9_]*/);
    if (!range) return undefined;
    const word = document.getText(range);
    const prefix = prefixBefore(document, range);
    const docDir = path.dirname(document.uri.fsPath);
    const defs = parseDefs(document.getText());
    // A module prefix (`dq.learn`) resolves through the MODULE, never a local method/field of the
    // same name — so `dq.learn` lands on the module's `learn` while a bare `learn(…)` stays local.
    const imp = parseImports(document.getText());
    const prefixIsModule =
      !!prefix && (imp.pathOf.has(prefix) || imp.locals.has(prefix) || db.moduleHeader.has(prefix));

    // A user struct/interface type → its declaration in this file.
    if (defs.types.has(word)) {
      return new vscode.Location(document.uri, new vscode.Position(defs.types.get(word).line, 0));
    }
    // A user method after a LOCAL `obj.`, or an enum member after `Enum.` → its line in this file.
    if (prefix && !prefixIsModule) {
      const ms = defs.methods.get(word);
      if (ms && ms.length) return new vscode.Location(document.uri, new vscode.Position(ms[0].line, 0));
      const et = defs.types.get(prefix);
      if (et && et.kind === "enum" && et.members.some((x) => x.name === word)) {
        return new vscode.Location(document.uri, new vscode.Position(et.line, 0));
      }
      // A member of a LOCAL var built from an imported module (`let m = geometry.Mesh(…)`):
      // `m.method` → that method's declaration line in the module's header. The optional
      // accessors (`v.value()` / `v.has_value()`) jump to the INNER type's declaration — the
      // thing the reader is unwrapping — and an unwrapped var's members jump to the field line.
      const mv = parseModuleVars(document.getText(), imp);
      if (mv.has(prefix)) {
        const v = mv.get(prefix);
        const vt = moduleVarType(v, docDir);
        if (vt && vt.optional && !v.unwrapped && (word === "value" || word === "has_value")) {
          const t = findHeaderEntityDeep(vt.hdr, vt.typeName, {});
          if (t) return new vscode.Location(vscode.Uri.file(t.hdr), new vscode.Position(t.ent.line, 0));
        }
        const hdr = resolveModuleHeader(v.modPath, docDir);
        const found = hdr && findHeaderEntityDeep(hdr, word, { call: isCallUsage(document, range) });
        if (found) return new vscode.Location(vscode.Uri.file(found.hdr), new vscode.Position(found.ent.line, 0));
        if (vt) {
          const f = parseStructField(readHeader(vt.hdr), vt.typeName, word);
          if (f) return new vscode.Location(vscode.Uri.file(vt.hdr), new vscode.Position(f.line, 0));
        }
      }
    }
    // A designated-init field (`.streaming = …` inside `mod.ThingDesc({ … })`) → its declaration
    // line in the struct's header.
    if (!prefix && isDesignatedInit(document, range)) {
      const di = designatedInitType(document, position, imp);
      if (di) {
        const hdr = resolveModuleHeader(di.modPath, docDir);
        const owner = hdr && findHeaderEntityDeep(hdr, di.type, {});
        const f = owner && parseStructField(readHeader(owner.hdr), di.type, word);
        if (f) return new vscode.Location(vscode.Uri.file(owner.hdr), new vscode.Position(f.line, 0));
      }
    }
    // A top-level function defined in this file → its `fn` line (before any stdlib header).
    if (!prefix && defs.functions.has(word)) {
      return new vscode.Location(document.uri, new vscode.Position(defs.functions.get(word).line, 0));
    }
    // A bare from-imported symbol (`import scan, StrText from pkg.textlex`) → its definition,
    // source-first: the declaring .purr, else the folded/generated header.
    if (!prefix && imp.fromSym.has(word)) {
      const hit = resolveExportedSymbol(imp.fromSym.get(word), word, docDir);
      if (hit) return new vscode.Location(vscode.Uri.file(hit.file), new vscode.Position(hit.line, 0));
    }
    // A bare symbol defined in THIS file's folded base header (same-stem .hpp/.gen.hpp) — the second
    // hop: from the .purr implementation, a base-header getter/struct/enum/helper (`lower_char`,
    // `Symbol`, `SymbolKind`, the module's own `slice`) resolves to the header. Checked before the
    // stdlib DB so the module's own symbol wins over a same-named builtin.
    if (!prefix) {
      const base = foldedBaseHeader(document.uri.fsPath);
      const found = base && findHeaderEntityDeep(base, word, { call: isCallUsage(document, range) });
      if (found) return new vscode.Location(vscode.Uri.file(found.hdr), new vscode.Position(found.ent.line, 0));
    }
    // A module name (`import math`, or the `math` of `math.sqrt`) → its C++ header.
    const modKey = moduleKeyAt(word, prefix);
    if (modKey) {
      const abs = resolveHeader(db.moduleHeader.get(modKey));
      if (abs) return new vscode.Location(vscode.Uri.file(abs), new vscode.Position(0, 0));
    }
    // A stdlib function → its C++ header declaration (resolved against the setting /
    // workspace / bundled headers).
    const fn = (prefix && db.byQualified.get(prefix + "." + word)) || db.byQualified.get(word);
    if (fn && fn.srcfile && fn.srcline) {
      const abs = resolveHeader(fn.srcfile);
      if (abs) return new vscode.Location(vscode.Uri.file(abs), new vscode.Position(fn.srcline - 1, 0));
    }
    // A USER module (imported header): the module name/alias → its header; `mod.fn` → the
    // declaration line in that header. Resolved generically from the workspace/import roots.
    if (!prefix && imp.locals.has(word)) {
      const hdr = resolveModuleHeader(imp.pathOf.get(word) || word, docDir);
      if (hdr) return new vscode.Location(vscode.Uri.file(hdr), new vscode.Position(0, 0));
      const purr = resolvePurrModule(imp.pathOf.get(word) || word, docDir);  // a sibling .purr module
      if (purr) return new vscode.Location(vscode.Uri.file(purr), new vscode.Position(0, 0));
    }
    if (prefix && imp.pathOf.has(prefix)) {
      const modPath = imp.pathOf.get(prefix);
      const hdr = resolveModuleHeader(modPath, docDir);
      if (hdr) {
        // follow re-exports to the declaring header; pick constructor vs type by usage
        const found = findHeaderEntityDeep(hdr, word, { call: isCallUsage(document, range) });
        if (found) return new vscode.Location(vscode.Uri.file(found.hdr), new vscode.Position(found.ent.line, 0));
        return new vscode.Location(vscode.Uri.file(hdr), new vscode.Position(0, 0));
      }
      // Sibling .purr source module (`import check` next to this file): jump to the fn/type line.
      const purr = resolvePurrModule(modPath, docDir);
      if (purr) {
        const p = parsePurrFile(purr);
        const e = p.functions.get(word) || p.types.get(word);
        return new vscode.Location(vscode.Uri.file(purr), new vscode.Position(e ? e.line : 0, 0));
      }
    }
    return undefined;
  },
};

function functionItem(fn) {
  const item = new vscode.CompletionItem(fn.name, vscode.CompletionItemKind.Function);
  item.detail = fn.signature;
  item.documentation = renderDoc(fn);
  return item;
}

const completionProvider = {
  provideCompletionItems(document, position) {
    const linePrefix = document.lineAt(position.line).text.slice(0, position.character);

    // After `Name.` — offer a local enum's members before falling back to modules.
    const dotted = linePrefix.match(/([A-Za-z_][A-Za-z0-9_.]*)\.$/);
    if (dotted) {
      const head = dotted[1];
      const defs = parseDefs(document.getText());
      const et = defs.types.get(head);
      if (et && et.kind === "enum") {
        return et.members.map((m) => {
          const it = new vscode.CompletionItem(m.name, vscode.CompletionItemKind.EnumMember);
          it.detail = `${et.name}.${m.name}${m.value != null ? " = " + m.value : ""}`;
          it.documentation = renderEnumMember(et, m);
          return it;
        });
      }
      // After `module.` (incl. dotted like `os.path.`) → that module's functions.
      const items = (db.byModule.get(head) || []).map(functionItem);
      // Surface sub-modules (e.g. `os.` should also offer `path`).
      for (const m of db.modules) {
        if (m.startsWith(head + ".") && m.slice(head.length + 1).indexOf(".") === -1) {
          items.push(
            new vscode.CompletionItem(
              m.slice(head.length + 1),
              vscode.CompletionItemKind.Module
            )
          );
        }
      }
      return items.length ? items : undefined;
    }

    // Bare context → top-level module names + builtins + this file's enums & functions.
    const items = [];
    for (const m of db.modules) {
      if (m.indexOf(".") === -1) {
        items.push(new vscode.CompletionItem(m, vscode.CompletionItemKind.Module));
      }
    }
    for (const fn of db.byModule.get("") || []) items.push(functionItem(fn));
    const defs = parseDefs(document.getText());
    for (const [name, def] of defs.types) {
      const kind = def.kind === "enum" ? vscode.CompletionItemKind.Enum : vscode.CompletionItemKind.Struct;
      items.push(new vscode.CompletionItem(name, kind));
    }
    for (const [name, f] of defs.functions) {
      const it = new vscode.CompletionItem(name, vscode.CompletionItemKind.Function);
      it.detail = f.sig;
      it.documentation = renderFunction(f);
      items.push(it);
    }
    return items;
  },
};

// ---- Semantic tokens: color module names & import ALIASES green like the stdlib modules ----
// The TextMate grammar can only color a fixed list of stdlib module names; it can't know the
// aliases a file introduces (`import geometry.mesh as mesh`). This provider marks every
// import local / alias used as a `name.` prefix — and the alias at its `as` site — as a
// `namespace` token, which themes color exactly like the grammar's module names.
const semanticLegend = new vscode.SemanticTokensLegend(["namespace", "type", "enumMember", "function"], []);
const semanticProvider = {
  provideDocumentSemanticTokens(document) {
    const imp = parseImports(document.getText());
    const locals = new Set(imp.locals);
    for (const m of db.moduleHeader.keys()) locals.add(m.split(".")[0]); // stdlib heads too
    const toks = []; // collected, then sorted before emit (the builder needs tokens in order)
    const lines = document.getText().split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const text = lines[i];
      if (/^\s*#/.test(text)) continue; // skip comment lines
      // a module local used as a `name.` prefix
      const re = /([A-Za-z_][A-Za-z0-9_]*)\s*\./g;
      let m;
      while ((m = re.exec(text)) !== null) {
        if (locals.has(m[1])) toks.push({ line: i, char: m.index, len: m[1].length, type: 0 });
      }
      // the alias name in `import … as NAME`
      const am = text.match(/\bimport\b.*\bas\s+([A-Za-z_][A-Za-z0-9_]*)/);
      if (am) {
        const idx = text.lastIndexOf(am[1]);
        if (idx >= 0) toks.push({ line: i, char: idx, len: am[1].length, type: 0 });
      }
      // within a chain rooted at a module local, color PascalCase segments as a type and a non-call
      // member right after a type as an enumMember (the Color/RED of palette.Color.RED).
      const chainRe = /([A-Za-z_]\w*)((?:\.[A-Za-z_]\w*)+)/g;
      let cm;
      while ((cm = chainRe.exec(text)) !== null) {
        if (!locals.has(cm[1])) continue;
        const segBase = cm.index + cm[1].length; // index of the chain's first '.'
        // A package symbol DB (e.g. gpu.vulkan) gives each member's exact kind, so functions,
        // types and enum values color distinctly — `vk.CreateInstance` as a call, `vk.Instance`
        // as a type even though `vk.Instance()` looks like a call. Without one, fall back to the
        // PascalCase-is-a-type heuristic.
        const syms = loadModuleSymbols(imp.pathOf.get(cm[1]) || cm[1], path.dirname(document.uri.fsPath));
        const segRe = /\.([A-Za-z_]\w*)/g;
        let sm, prevType = false;
        while ((sm = segRe.exec(cm[2])) !== null) {
          const name = sm[1];
          const at = segBase + sm.index + 1; // +1 skips the '.'
          if (syms && syms[name]) {
            const t = symbolTokenType(syms[name].kind);
            toks.push({ line: i, char: at, len: name.length, type: t });
            prevType = t === 1;
          } else if (/^[A-Z]/.test(name)) {
            toks.push({ line: i, char: at, len: name.length, type: 1 }); // type
            prevType = true;
          } else if (prevType && !/^\s*\(/.test(text.slice(at + name.length))) {
            toks.push({ line: i, char: at, len: name.length, type: 2 }); // enumMember (not a call)
            prevType = false;
          } else {
            prevType = false;
          }
        }
      }
    }
    toks.sort((a, b) => a.line - b.line || a.char - b.char);
    const b = new vscode.SemanticTokensBuilder(semanticLegend);
    for (const t of toks) b.push(t.line, t.char, t.len, t.type, 0);
    return b.build();
  },
};

// ---- Process supervision -------------------------------------------------------------
// The extension gets everything it knows about a program's C++ from `purrc`, which in turn
// starts the C++ compiler. Those are background processes, started every time the user
// pauses typing, so they are never left to chance — EVERY process this extension starts goes
// through the one runner below, which guarantees:
//
//   - a run is its own PROCESS GROUP, and is stopped by signalling the group. Signalling
//     only purrc would leave the compiler it started running (it is not purrc's job to die
//     politely when the editor kills it);
//   - a run is over only when its group is EMPTY. When the process exits — on its own or
//     because it was stopped — anything it started that is still there is killed, and the
//     run does not finish (nor does the next one start) until it is gone;
//   - one run at a time per KIND (`check`, `types`) for the whole window, so a workspace of
//     open files never means a pile of compilers;
//   - a newer request for the same document stops the older run and waits for it to exit
//     before starting; a request still waiting is simply replaced;
//   - a run that outlives its time limit or floods its output is stopped and reported as
//     such — never mistaken for an empty (clean) answer;
//   - cancel(document) and dispose() stop what is running and drop what is waiting.
//
// A stopped run resolves to `null`: there is no result, and the caller changes nothing.
const RUN_TIMEOUT_MS = 10000;               // a run is stopped after this long
const KILL_GRACE_MS = 500;                  // SIGTERM first; SIGKILL if it is still there
const MAX_OUTPUT_BYTES = 8 * 1024 * 1024;   // stdout + stderr of one run
const STOP_WAIT_MS = 2000;                  // how long dispose() waits for stopped runs to exit
const CLOSE_GRACE_MS = 250;                 // after exit, how long to wait for the pipes to close

class ProcessRunner {
  constructor(options = {}) {
    this.timeoutMs = options.timeoutMs || RUN_TIMEOUT_MS;
    this.killGraceMs = options.killGraceMs || KILL_GRACE_MS;
    this.maxBytes = options.maxBytes || MAX_OUTPUT_BYTES;
    this.stopWaitMs = options.stopWaitMs || STOP_WAIT_MS;
    this.lanes = new Map();   // kind -> { current: run | null, waiting: Map<key, request> }
    this.disposed = false;
  }

  // Ask for `spec.command spec.args` to run for document `key`, with `spec.input` on its
  // stdin. Resolves when the process has ended, with
  //   { code, signal, stdout, stderr, failed, timedOut, overflow }
  // (`failed`: it could not be started), or with null if the run was superseded, cancelled,
  // or never started.
  submit(kind, key, spec) {
    if (this.disposed) return Promise.resolve(null);
    let lane = this.lanes.get(kind);
    if (!lane) this.lanes.set(kind, (lane = { current: null, waiting: new Map() }));
    return new Promise((resolve) => {
      const replaced = lane.waiting.get(key);
      if (replaced) replaced.resolve(null);
      lane.waiting.delete(key);                 // re-inserted below: last asked, last in line
      lane.waiting.set(key, { key, spec, resolve });
      if (lane.current && lane.current.key === key) this._stop(lane.current, "superseded");
      this._pump(lane);
    });
  }

  // Stop whatever is running or waiting for document `key`, in every lane.
  cancel(key) {
    for (const lane of this.lanes.values()) {
      const waiting = lane.waiting.get(key);
      if (waiting) {
        lane.waiting.delete(key);
        waiting.resolve(null);
      }
      if (lane.current && lane.current.key === key) this._stop(lane.current, "cancelled");
    }
  }

  // Stop everything. Resolves once every stopped process has exited — or after stopWaitMs,
  // so a process that will not die cannot hold up the editor's shutdown.
  dispose() {
    this.disposed = true;
    const stopping = [];
    for (const lane of this.lanes.values()) {
      for (const waiting of lane.waiting.values()) waiting.resolve(null);
      lane.waiting.clear();
      if (lane.current) {
        stopping.push(lane.current.exited);
        this._stop(lane.current, "cancelled");
      }
    }
    return new Promise((resolve) => {
      const giveUp = setTimeout(resolve, this.stopWaitMs);
      Promise.all(stopping).then(() => {
        clearTimeout(giveUp);
        resolve();
      });
    });
  }

  _pump(lane) {
    if (this.disposed || lane.current || lane.waiting.size === 0) return;
    const [key, request] = lane.waiting.entries().next().value;
    lane.waiting.delete(key);
    this._start(lane, request);
  }

  _start(lane, request) {
    const run = { key: request.key, resolve: request.resolve, child: null, chunks: { stdout: [], stderr: [] },
                  bytes: 0, reason: null, done: false, timers: [] };
    run.exited = new Promise((resolve) => { run.markExited = resolve; });
    lane.current = run;
    try {
      run.child = cp.spawn(request.spec.command, request.spec.args, {
        stdio: ["pipe", "pipe", "pipe"],
        detached: process.platform !== "win32",   // its own process group (see _signal)
      });
    } catch (_e) {
      this._finish(lane, run, { failed: true });
      return;
    }
    const child = run.child;
    child.on("error", () => this._finish(lane, run, { failed: true }));   // e.g. the executable is missing
    for (const stream of ["stdout", "stderr"]) {
      child[stream].on("data", (data) => {
        run.bytes += data.length;
        if (run.bytes > this.maxBytes) this._stop(run, "overflow");
        else run.chunks[stream].push(data);
      });
    }
    child.stdin.on("error", () => { /* it may exit without reading its input */ });
    child.stdin.end(request.spec.input || "");
    run.timers.push(setTimeout(() => this._stop(run, "timeout"), this.timeoutMs));
    // `close` means the process is gone AND its pipes are drained. If something it started
    // still holds a pipe open, do not wait for that forever.
    child.on("exit", (code, signal) => {
      if (run.reason) this._finish(lane, run, { code, signal });   // stopped: its output is not wanted
      else run.timers.push(setTimeout(() => this._finish(lane, run, { code, signal }), CLOSE_GRACE_MS));
    });
    child.on("close", (code, signal) => this._finish(lane, run, { code, signal }));
  }

  _signal(child, signal) {
    try {
      if (process.platform === "win32") child.kill(signal);   // no process groups to signal
      else process.kill(-child.pid, signal);                  // the whole group
    } catch (_e) { /* already gone */ }
  }

  _stop(run, reason) {
    if (run.done || run.reason) return;   // finished, or already being stopped
    run.reason = reason;
    if (!run.child || run.child.pid === undefined) return;
    this._signal(run.child, "SIGTERM");
    run.timers.push(setTimeout(() => this._signal(run.child, "SIGKILL"), this.killGraceMs));
  }

  // The process has exited. Its GROUP may not be empty — the compiler purrc started is in it,
  // and a signal is only a request until the process is actually gone. Kill what is left and
  // call `done` when no member remains (signalling an empty group fails, which is the test),
  // or after killGraceMs so that one unkillable process cannot wedge the lane.
  _emptyGroup(run, done) {
    const pid = run.child ? run.child.pid : undefined;
    if (process.platform === "win32" || pid === undefined) {
      done();
      return;
    }
    const giveUp = Date.now() + this.killGraceMs;
    const sweep = () => {
      try {
        process.kill(-pid, "SIGKILL");
      } catch (_e) {
        done();   // no such group: everything the run started is gone
        return;
      }
      if (Date.now() >= giveUp) done();
      else setTimeout(sweep, 5);
    };
    sweep();
  }

  _finish(lane, run, end) {
    if (run.done) return;
    run.done = true;
    for (const timer of run.timers) clearTimeout(timer);
    this._emptyGroup(run, () => {
      if (lane.current === run) lane.current = null;
      const stopped = run.reason === "superseded" || run.reason === "cancelled";
      run.resolve(stopped ? null : {
        code: end.code === undefined ? null : end.code,
        signal: end.signal || null,
        failed: !!end.failed,
        timedOut: run.reason === "timeout",
        overflow: run.reason === "overflow",
        stdout: Buffer.concat(run.chunks.stdout).toString("utf8"),
        stderr: Buffer.concat(run.chunks.stderr).toString("utf8"),
      });
      run.markExited();
      this._pump(lane);
    });
  }
}

let runner = null;                       // the window's one ProcessRunner (created at activation)
const debounceTimers = new Map();        // document key -> timer for the next run
const lastAsked = new Map();             // document key -> the version last sent to purrc
const DEBOUNCE_MS = 400;                 // re-run this long after the last keystroke

const docKey = (document) => document.uri.toString();

// Only a document the user can actually see is worth a compiler run.
function isVisible(document) {
  return vscode.window.visibleTextEditors.some((editor) => editor.document === document);
}

// Locate the purrc executable: the `cheatah.purrc` setting, else `<cheatah.root>/bin/purrc`,
// else `purrc` on PATH. Returns null only if a configured path doesn't exist.
function purrcPath() {
  const cfg = vscode.workspace.getConfiguration("cheatah");
  const explicit = cfg.get("purrc");
  if (explicit) return fs.existsSync(explicit) ? explicit : null;
  const root = cfg.get("root");
  if (root) {
    const p = path.join(root, "bin", "purrc");
    if (fs.existsSync(p)) return p;
  }
  return "purrc"; // resolved on PATH by the spawn
}

// ---- The session directory -----------------------------------------------------------
// `purrc --check` reads a file and writes its translation unit beside it, so the live buffer
// needs a copy on disk. The copies live in ONE private directory per editor session (created
// 0700 under a random name), each run in a sub-directory of its own that is removed the
// moment the run ends — whatever purrc left there, and however the run ended. The session
// directory goes at deactivation; one left by an editor that died is swept at the next start.
const SESSION_PREFIX = "cheatah-vscode-";
let sessionDir = null;

function removeDir(dir) {
  if (!dir) return;
  try { fs.rmSync(dir, { recursive: true, force: true }); } catch (_e) { /* nothing left to do about it */ }
}

function processAlive(pid) {
  try {
    process.kill(pid, 0);
    return true;
  } catch (e) {
    return e.code === "EPERM";   // it exists, it just is not ours to signal
  }
}

// Remove the session directories of editors that are no longer running. Returns how many.
function sweepStaleSessions(tmp = os.tmpdir()) {
  let names;
  try { names = fs.readdirSync(tmp); } catch (_e) { return 0; }
  let removed = 0;
  for (const name of names) {
    const m = /^cheatah-vscode-(\d+)-/.exec(name);
    if (!m || processAlive(parseInt(m[1], 10))) continue;
    const dir = path.join(tmp, name);
    try {
      const st = fs.lstatSync(dir);
      if (!st.isDirectory() || (process.getuid && st.uid !== process.getuid())) continue;
    } catch (_e) { continue; }
    removeDir(dir);
    removed += 1;
  }
  return removed;
}

// ---- Diagnostics: surface compiler errors in the editor -----------------------------
// cheatah is templated C++ with concepts + a transpiler, so the C++ backend is the source
// of truth for "is this valid?". `purrc --check` type-checks via the backend and, thanks
// to #line directives, reports every error against the .purr — a forgotten `let`, an
// unresolved symbol, a wrong argument count or type. We run it on the live buffer and
// publish the results as VS Code diagnostics.
let diagnostics; // DiagnosticCollection

// Parse purrc/clang stderr (`<file>:line:col: error|warning: message`) into diagnostics.
// Note/caret lines are ignored. A raw C++ "undeclared identifier" becomes a friendly
// cheatah hint to use `let`.
function parseDiagnostics(stderr, document) {
  const out = [];
  const re = /^(?:.*?):(\d+):(\d+):\s+(error|warning|fatal error):\s+(.*)$/;
  for (const raw of stderr.split("\n")) {
    const m = raw.match(re);
    if (!m) continue;
    const line = Math.max(0, parseInt(m[1], 10) - 1);
    const col = Math.max(0, parseInt(m[2], 10) - 1);
    const severity = m[3] === "warning"
      ? vscode.DiagnosticSeverity.Warning
      : vscode.DiagnosticSeverity.Error;
    let message = m[4];
    const undecl = message.match(/use of undeclared identifier '([A-Za-z_]\w*)'/);
    if (undecl) {
      message = `'${undecl[1]}' is not declared — introduce it with \`let ${undecl[1]} = …\` ` +
                `(cheatah needs \`let\` to declare a new variable).`;
    }
    const lineText = line < document.lineCount ? document.lineAt(line).text : "";
    const end = Math.max(col + 1, lineText.length);
    const range = new vscode.Range(line, col, line, end);
    const d = new vscode.Diagnostic(range, message, severity);
    d.source = "purrc";
    out.push(d);
  }
  return out;
}

function runDiagnostics(document) {
  if (!vscode.workspace.getConfiguration("cheatah").get("diagnostics.enable", true)) {
    diagnostics.delete(document.uri);
    return;
  }
  const purrc = purrcPath();
  if (!purrc) return; // configured path missing — stay quiet (best-effort)
  // Check the LIVE buffer (possibly unsaved) through a private copy. Diagnostics carry
  // line:col, which map back onto this document regardless of the copy's path.
  const version = document.version;
  let runDir = null;
  try {
    if (!sessionDir) sessionDir = fs.mkdtempSync(path.join(os.tmpdir(), `${SESSION_PREFIX}${process.pid}-`));
    runDir = fs.mkdtempSync(path.join(sessionDir, "check-"));
    fs.writeFileSync(path.join(runDir, "buffer.purr"), document.getText());
  } catch (_e) {
    removeDir(runDir);
    return;
  }
  runner.submit("check", docKey(document), { command: purrc, args: ["--check", path.join(runDir, "buffer.purr")] })
    .then((result) => {
      removeDir(runDir);   // the copy, and anything purrc wrote beside it
      // No result, or a result for text the user has since changed or closed: change nothing.
      if (!result || document.isClosed || document.version !== version) return;
      // A run that was stopped did not find the file clean — it found nothing. Keep what is shown.
      if (result.timedOut || result.overflow) return;
      // purrc not found lands here as `failed`, with nothing to parse — just clear, no nagging.
      diagnostics.set(document.uri, parseDiagnostics(result.failed ? "" : result.stderr, document));
    });
}

// ---- C++ types: what the backend deduced for each variable ---------------------------
// A `let` is C++ `auto` and a parameter is a constrained `auto&&`, so a variable's type exists
// only inside the C++ compiler. `purrc --types` asks it — one compile-only probe per variable
// — and answers in JSON: every variable, where it is declared, where it stops being visible,
// and the type(s) the backend named. Nothing here infers or guesses a type.
const typeInfo = new Map();             // document key -> { version, functions, variables }
// Where purrc keeps a program's headers precompiled between runs (its --prelude-cache): a
// directory in the extension's own storage, which VS Code removes when the extension is
// uninstalled. Most of a types run is re-reading those headers; with the cache a run takes a
// fraction of the time. Null if the editor gave us no storage — purrc then runs without one.
let preludeCacheDir = null;
const hintsChanged = new vscode.EventEmitter();
const HINT_KINDS = new Set(["let", "for", "with"]);   // declarations that get an inline hint
const MAX_HOVER_TYPES = 6;

const typesEnabled = () => vscode.workspace.getConfiguration("cheatah").get("types.enable", true);

// purrc's --types document, or null if `stdout` is not one this extension understands.
function parseTypes(stdout) {
  try {
    const doc = JSON.parse(stdout);
    if (!doc || doc.version !== 1 || !Array.isArray(doc.functions) || !Array.isArray(doc.variables)) return null;
    return { functions: doc.functions, variables: doc.variables };
  } catch (_e) {
    return null;
  }
}

// Where purrc should resolve the document's imports from, beyond the document's own folder
// (which the path already gives it): the same roots hover and Go-to-Definition search, minus
// the headers bundled with the extension — those are for reading, purrc has the stdlib itself.
function importRootsFor(document) {
  const bundled = EXT_ROOT ? path.join(EXT_ROOT, "headers") : null;
  const seen = new Set();
  const roots = [];
  for (const root of moduleRoots(path.dirname(document.uri.fsPath))) {
    if (!root || root === bundled || seen.has(root)) continue;
    seen.add(root);
    try { if (fs.statSync(root).isDirectory()) roots.push(root); } catch (_e) { /* not there: skip */ }
  }
  return roots;
}

function runTypes(document) {
  const key = docKey(document);
  if (!typesEnabled() || document.uri.scheme !== "file") {
    if (typeInfo.delete(key)) hintsChanged.fire();
    return;
  }
  const purrc = purrcPath();
  if (!purrc) return;
  // The buffer goes to purrc on stdin and the answer comes back on stdout: no file is written.
  // The path only names the document, so its imports resolve beside it.
  const version = document.version;
  const args = ["--types", document.uri.fsPath, "--stdin"];
  for (const root of importRootsFor(document)) args.push("--import-root", root);
  if (preludeCacheDir) args.push("--prelude-cache", preludeCacheDir);
  runner.submit("types", key, { command: purrc, args, input: document.getText() }).then((result) => {
    if (!result || document.isClosed || document.version !== version) return;
    // No answer (stopped, purrc missing, the .purr does not parse yet): keep the last one.
    if (result.failed || result.timedOut || result.overflow || result.code !== 0) return;
    const info = parseTypes(result.stdout);
    if (!info) return;
    info.version = version;
    typeInfo.set(key, info);
    hintsChanged.fire();
  });
}

// A 1-based BYTE column (how purrc counts) as a 0-based index into the line's text.
function columnOf(lineText, byteColumn) {
  return Buffer.from(lineText, "utf8").subarray(0, byteColumn - 1).toString("utf8").length;
}

// Where variable `v`'s name stands in `document`, or null if the text there is no longer that
// name — the answer was computed for an earlier version of the buffer and that line has moved.
function declarationColumn(document, v) {
  const line = v.line - 1;
  if (line < 0 || line >= document.lineCount) return null;
  const text = document.lineAt(line).text;
  const at = columnOf(text, v.col);
  const isWord = (c) => c !== undefined && /[A-Za-z0-9_]/.test(c);
  if (text.substr(at, v.name.length) !== v.name || isWord(text[at - 1]) || isWord(text[at + v.name.length])) return null;
  return at;
}

// The declaration that `word`, used on `line` (1-based), refers to — by C++ block scoping, which
// is what the generated code has: the name must be declared at or above the line, in a block
// still open there, in the same function (top-level code is one function of its own, so a
// function body does not see a top-level `let`); the nearest declaration wins.
function resolveVariable(info, word, line) {
  let fn = -1;
  info.functions.forEach((f, index) => { if (f.line <= line && line <= f.end) fn = index; });
  let best = null;
  for (const v of info.variables) {
    if (v.name !== word || v.fn !== fn || v.line > line || line > v.end) continue;
    if (!best || v.line > best.line || (v.line === best.line && v.col > best.col)) best = v;
  }
  return best;
}

// The types to show for `v`: what the file's own calls produce if there are any, otherwise
// what the function's annotations say (`assumed`), which is all there is when nothing calls it.
const shownTypes = (v) => (v.types.length ? v.types : v.assumed);

function renderVariable(info, v) {
  const md = new vscode.MarkdownString();
  const types = shownTypes(v);
  const fn = v.fn >= 0 ? info.functions[v.fn] : null;
  if (types.length) {
    md.appendCodeblock(types.slice(0, MAX_HOVER_TYPES).map((t) => `${t} ${v.name}`).join("\n"), "cpp");
    if (types.length > MAX_HOVER_TYPES) md.appendMarkdown(`\n…and ${types.length - MAX_HOVER_TYPES} more.\n`);
    if (!v.types.length) {
      md.appendMarkdown(`\nFrom the annotations on \`${fn.name}\`: nothing in this file calls it.\n`);
    } else if (types.length > 1) {
      md.appendMarkdown(`\n\`${fn.name}\` is generic: one C++ type per distinct call.\n`);
    }
    return md;
  }
  // No type. Either nothing instantiates the enclosing function (it has parameters, and not one
  // of them was given a type), or this declaration itself does not compile.
  const params = info.variables.filter((p) => p.kind === "param" && p.fn === v.fn);
  const uncalled = fn && params.length > 0 && params.every((p) => shownTypes(p).length === 0);
  md.appendMarkdown(uncalled
    ? `\`${v.name}\` has no C++ type yet: \`${fn.name}\` is generic and nothing in this file calls it.\n`
    : `\`${v.name}\` has no C++ type yet: its declaration does not compile.\n`);
  return md;
}

// `name = …` inside a call's parentheses names a PARAMETER of the callee (a keyword argument),
// not the variable of that name.
function isKeywordArgName(document, range) {
  const line = document.lineAt(range.start.line).text;
  if (!/^\s*=(?!=)/.test(line.slice(range.end.character))) return false;
  let depth = 0;
  for (const c of line.slice(0, range.start.character)) {
    if (c === "(") depth += 1;
    else if (c === ")") depth -= 1;
  }
  return depth > 0;
}

// The hover for `word` if it is a variable whose type purrc reported, else undefined.
function variableHover(document, position, range, word) {
  const info = typeInfo.get(docKey(document));
  if (!info || isDesignatedInit(document, range) || isKeywordArgName(document, range)) return undefined;
  const v = resolveVariable(info, word, position.line + 1);
  if (!v || declarationColumn(document, v) === null) return undefined;
  return new vscode.Hover(renderVariable(info, v), range);
}

// `let xs: std::vector<long long> = …` — the deduced type, drawn after the name of every
// declaration that does not spell one. Parameters are left to the hover: a generic function's
// parameter has one type per call, which is a list, not a label.
const inlayHintsProvider = {
  onDidChangeInlayHints: hintsChanged.event,
  provideInlayHints(document, range) {
    const info = typeInfo.get(docKey(document));
    if (!info) return [];
    const hints = [];
    for (const v of info.variables) {
      const line = v.line - 1;
      if (v.annotated || !HINT_KINDS.has(v.kind) || line < range.start.line || line > range.end.line) continue;
      const types = shownTypes(v);
      const at = types.length ? declarationColumn(document, v) : null;
      if (at === null) continue;
      hints.push(new vscode.InlayHint(new vscode.Position(line, at + v.name.length), ": " + types.join(" | "),
                                      vscode.InlayHintKind.Type));
    }
    return hints;
  },
};

// ---- When to run ---------------------------------------------------------------------
// Ask purrc about `document` — its errors and its types — unless it is not ours, not on
// screen, or (without `force`) already asked about at this version.
function refresh(document, force) {
  if (!document || document.languageId !== LANG || !isVisible(document)) return;
  const key = docKey(document);
  if (!force && lastAsked.get(key) === document.version) return;
  lastAsked.set(key, document.version);
  runDiagnostics(document);
  runTypes(document);
}

// Re-run ~400ms after the last keystroke, so we don't fork purrc on every character.
function scheduleRefresh(document) {
  if (!document || document.languageId !== LANG) return;
  const key = docKey(document);
  clearTimeout(debounceTimers.get(key));
  debounceTimers.set(key, setTimeout(() => {
    debounceTimers.delete(key);
    refresh(document, false);
  }, DEBOUNCE_MS));
}

// A closed document: nothing may still run for it, and nothing it produced may remain.
function forget(document) {
  const key = docKey(document);
  clearTimeout(debounceTimers.get(key));
  debounceTimers.delete(key);
  lastAsked.delete(key);
  if (runner) runner.cancel(key);
  if (diagnostics) diagnostics.delete(document.uri);
  if (typeInfo.delete(key)) hintsChanged.fire();
}

function activate(context) {
  loadDb(context);
  sweepStaleSessions();
  runner = new ProcessRunner();
  preludeCacheDir = null;
  if (context.globalStorageUri) {
    const dir = path.join(context.globalStorageUri.fsPath, "prelude");
    try {
      fs.mkdirSync(dir, { recursive: true });
      preludeCacheDir = dir;
    } catch (_e) { /* no cache: every run reads the headers itself */ }
  }
  diagnostics = vscode.languages.createDiagnosticCollection("cheatah");
  context.subscriptions.push(
    diagnostics,
    vscode.languages.registerHoverProvider(LANG, hoverProvider),
    vscode.languages.registerDefinitionProvider(LANG, definitionProvider),
    vscode.languages.registerCompletionItemProvider(LANG, completionProvider, "."),
    vscode.languages.registerDocumentSemanticTokensProvider(LANG, semanticProvider, semanticLegend),
    vscode.languages.registerInlayHintsProvider(LANG, inlayHintsProvider),
    vscode.window.onDidChangeVisibleTextEditors((editors) => { for (const e of editors) refresh(e.document, false); }),
    vscode.workspace.onDidSaveTextDocument((document) => refresh(document, true)),
    vscode.workspace.onDidChangeTextDocument((e) => scheduleRefresh(e.document)),
    vscode.workspace.onDidCloseTextDocument(forget)
  );
  // Ask about every .purr already on screen at activation.
  for (const editor of vscode.window.visibleTextEditors) refresh(editor.document, false);
}

// Stop every process this extension started, and wait for them to be gone (the runner caps the
// wait). VS Code awaits the returned promise before the extension host exits.
function deactivate() {
  for (const timer of debounceTimers.values()) clearTimeout(timer);
  debounceTimers.clear();
  lastAsked.clear();
  typeInfo.clear();
  const stopped = runner ? runner.dispose() : Promise.resolve();
  runner = null;
  return stopped.then(() => {
    removeDir(sessionDir);
    sessionDir = null;
  });
}

// Drop every resolver cache — a test hook (the live extension relies on the validation/TTL
// policies above instead).
function _resetResolverCaches() {
  _headerCache.clear(); _hppIndex.clear(); _purrModCache.clear(); _purrIndex.clear();
  _purrDefsCache.clear(); _headerTextCache.clear(); _symbolsCache.clear();
}

// Give `document` a types answer without running purrc — a test hook.
function _setTypeInfo(document, info) {
  typeInfo.set(docKey(document), { version: document.version, functions: info.functions, variables: info.variables });
}

module.exports = {
  activate, deactivate, parseDefs, loadDb, renderDoc, perfLine,
  parseImports, parseModuleVars, resolveModuleHeader, resolveExportedSymbol, parseHeaderEntity, readHeader,
  definitionProvider, hoverProvider, _resetResolverCaches,
  ProcessRunner, sweepStaleSessions, resolveVariable, parseTypes, inlayHintsProvider,
  _setTypeInfo, _hintsChanged: hintsChanged, _runner: () => runner,
};
