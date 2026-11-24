# Changelog — cheatah VS Code extension

## Unreleased

- **C++ types.** An inline hint after each unannotated `let`, `for` and `with … as`
  declaration shows the type the C++ compiler deduced, and hovering any variable (parameters
  and `except` names included) shows it too. Types come from `purrc --types`; nothing is
  inferred in the extension. A variable in a generic function lists one type per distinct
  call, and a function nothing calls is typed from its annotations. New setting
  `cheatah.types.enable` (default on).
- **Types arrive faster.** The extension gives `purrc` a directory in its own storage to keep
  the program's headers precompiled (`--prelude-cache`), so a types run no longer re-reads
  them: about 0.1–0.2 s instead of 0.4–0.7 s once the first run has built the entry. VS Code
  removes the directory when the extension is uninstalled.
- **Every process the extension starts is supervised.** A run is its own process group and is
  stopped as a group, so the compiler under `purrc` goes with it; there is at most one check
  and one types run at a time; a newer edit, a 10 s limit, closing the file or quitting stops
  a run; results for text that has since changed are dropped.
- **Live errors, hardened.** A timed-out check no longer reads as "no errors", a closed file no
  longer gets errors re-added, and an older check can no longer overwrite a newer one. The
  buffer copy lives in a private per-session directory that is removed when the run ends.
- Only files in a visible editor are checked, so opening a workspace no longer starts one
  compiler per open file.

## 1.3.0

- Grammar: recognize the full importable stdlib module list — added `p256` and `x25519` (joining
  `memory`, `thread`, `regex`, and the rest) so `module.member` highlights everywhere.
- Highlight `constexpr` and `auto` as storage modifiers.
- Version aligned with the cheatah toolchain (1.3.0).
- Added a `LICENSE` file (MIT) and this changelog; refreshed the README; removed the committed
  `.vsix` build artifact from version control.

## 1.2.x

- Syntax highlighting, language configuration, IntelliSense (hover from the generated `functions.json`),
  and the file icon theme for `.purr`.
