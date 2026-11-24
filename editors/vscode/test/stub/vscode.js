// A minimal stub of the `vscode` module API, just enough to unit-test extension.js's
// providers headlessly (node test/run.js). Only what the extension touches is modeled.
"use strict";

class Position {
  constructor(line, character) { this.line = line; this.character = character; }
}
class Range {
  constructor(a, b, c, d) {
    if (a instanceof Position) { this.start = a; this.end = b; }
    else { this.start = new Position(a, b); this.end = new Position(c, d); }
  }
}
class Location {
  constructor(uri, pos) { this.uri = uri; this.range = pos instanceof Range ? pos : new Range(pos, pos); this.pos = pos; }
}
class Hover {
  constructor(contents, range) { this.contents = contents; this.range = range; }
}
class MarkdownString {
  constructor() { this.value = ""; this.isTrusted = false; }
  appendMarkdown(s) { this.value += s; return this; }
  appendCodeblock(code, lang) { this.value += "\n```" + (lang || "") + "\n" + code + "\n```\n"; return this; }
}
class CompletionItem {
  constructor(label, kind) { this.label = label; this.kind = kind; }
}
class Diagnostic {
  constructor(range, message, severity) { this.range = range; this.message = message; this.severity = severity; }
}
class SemanticTokensLegend {
  constructor(types, mods) { this.tokenTypes = types; this.tokenModifiers = mods; }
}
class SemanticTokensBuilder {
  constructor() { this.toks = []; }
  push(line, char, len, type, mods) { this.toks.push({ line, char, len, type, mods }); }
  build() { return { data: this.toks }; }
}
class InlayHint {
  constructor(position, label, kind) { this.position = position; this.label = label; this.kind = kind; }
}
// `fired` counts fire() calls, so a test can tell that the extension announced a change.
class EventEmitter {
  constructor() {
    this._listeners = [];
    this.fired = 0;
    this.event = (listener) => { this._listeners.push(listener); return { dispose() {} }; };
  }
  fire(e) { this.fired += 1; for (const l of this._listeners) l(e); }
  dispose() { this._listeners = []; }
}
const Uri = { file: (p) => ({ fsPath: p, scheme: "file", toString: () => "file://" + p }) };

// Every `onDid…` registration is remembered in `_on`, so a test can deliver the event itself
// (`workspace._on.close(doc)`) exactly as the editor would.
const workspace = {
  _folders: [],
  _config: new Map(),
  _on: {},
  get workspaceFolders() { return this._folders; },
  getConfiguration(_section) {
    const cfg = this._config;
    return { get: (key, dflt) => (cfg.has(key) ? cfg.get(key) : dflt) };
  },
  onDidOpenTextDocument: (h) => { workspace._on.open = h; return { dispose() {} }; },
  onDidSaveTextDocument: (h) => { workspace._on.save = h; return { dispose() {} }; },
  onDidChangeTextDocument: (h) => { workspace._on.change = h; return { dispose() {} }; },
  onDidCloseTextDocument: (h) => { workspace._on.close = h; return { dispose() {} }; },
  textDocuments: [],
};

const window = {
  visibleTextEditors: [],   // a test lists `{ document }` entries here
  _on: {},
  onDidChangeVisibleTextEditors: (h) => { window._on.visible = h; return { dispose() {} }; },
  createOutputChannel: () => ({ appendLine() {}, dispose() {} }),
};

// The collection keeps what was last set per document (`_sets`), which is what a test asserts on.
const languages = {
  _diagnostics: null,
  _inlay: null,
  createDiagnosticCollection: () => {
    const c = {
      _sets: new Map(),
      set(uri, diags) { c._sets.set(String(uri), diags); },
      delete(uri) { c._sets.delete(String(uri)); },
      dispose() {},
    };
    languages._diagnostics = c;
    return c;
  },
  registerHoverProvider: () => ({ dispose() {} }),
  registerDefinitionProvider: () => ({ dispose() {} }),
  registerCompletionItemProvider: () => ({ dispose() {} }),
  registerDocumentSemanticTokensProvider: () => ({ dispose() {} }),
  registerInlayHintsProvider: (_selector, provider) => { languages._inlay = provider; return { dispose() {} }; },
};

module.exports = {
  Position, Range, Location, Hover, MarkdownString, CompletionItem, Diagnostic,
  SemanticTokensLegend, SemanticTokensBuilder, InlayHint, EventEmitter, Uri, workspace, window, languages,
  CompletionItemKind: { Function: 2, Module: 8, Struct: 21, Enum: 12, EnumMember: 19 },
  DiagnosticSeverity: { Error: 0, Warning: 1 },
  InlayHintKind: { Type: 1, Parameter: 2 },
};
