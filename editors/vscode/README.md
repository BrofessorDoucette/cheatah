# cheatah for VS Code

Syntax highlighting and editor configuration for the [cheatah](../../README.md)
language (`.purr`).

- Highlights cheatah's keywords (`let`, `fn`, `struct`, `enum`, `if`/`else`, `while`,
  `for`/`in`, `try`/`except`/`raise`, `import`/`as`, `and`/`or`/`not`), strings,
  numbers, both comment styles (`#` and `//`), operators, types, and built-ins.
- **The `cpp { … }` escape hatch is highlighted as real C++** — the block body uses
  VS Code's built-in C/C++ grammar (`source.cpp`), with balanced-brace tracking.
- **IntelliSense** — hover any stdlib or built-in function (`math.sqrt`,
  `string.split`, `io.print`, `len`, `range`, …) for its signature, parameters,
  and return value; type `<module>.` for autocomplete. The docs are generated
  from the stdlib's Doxygen comments into [`data/functions.json`](data/functions.json).
- **Your own code, too** — hovering a `fn`, `struct`, `interface`, or `enum` defined
  in the same `.purr` file shows the comment written above it (its "docstring"),
  with go-to-definition and completion. Enum members (`Color.RED`) hover and
  autocomplete as well.
- **The C++ type of every variable** — an inline hint after each unannotated `let`, `for`
  and `with … as` declaration (`let xs`*`: std::vector<long long>`*` = [1, 2, 3]`), and on
  hover over any variable, parameters included. The types are not guessed: `purrc --types`
  asks the C++ compiler what it deduced. A variable in a generic function lists one type per
  distinct call; a function nothing calls is typed from its annotations, and says so.
  Turn it off with `cheatah.types.enable`. The program's headers are kept precompiled in the
  extension's own storage, so after the first run an update takes a fraction of a second.
- **Live errors** — the open buffer is type-checked with `purrc --check` as you type.
- Both of those need the compiler: set `cheatah.purrc` to your `purrc` if it is not on
  `PATH`. Each is one short supervised run — at most one of each at a time, stopped (compiler
  included) when you type again, close the file, or quit — and only for files you can see.
- Bracket matching, auto-closing pairs, and comment toggling for `.purr`.
- **A cheetah 🐆 file icon for `.purr`** via the bundled **"cheatah (Seti + cheetah)"**
  file icon theme. VS Code's default *Seti* theme overrides per-language icons, so to
  see the cheetah pick it explicitly: **`Preferences: File Icon Theme` → "cheatah
  (Seti + cheetah)"**. It's the full Seti icon set (vendored from microsoft/vscode,
  MIT) with `.purr` mapped to the cheetah — every other file keeps its Seti icon.

## Install

**Quick (symlink into your extensions folder):**

```bash
ln -s "$(pwd)/editors/vscode" ~/.vscode/extensions/cheatah-1.3.0
# then reload VS Code (Developer: Reload Window)
```

**Or package a `.vsix`** (needs [`vsce`](https://github.com/microsoft/vscode-vsce)):

```bash
cd editors/vscode
npx @vscode/vsce package          # produces cheatah-1.3.0.vsix
code --install-extension cheatah-1.3.0.vsix
```

Open any `.purr` file (e.g. [`stdlib/scripts/tour.purr`](../../stdlib/scripts/tour.purr))
to see it in action.

## Files

| File | Purpose |
|------|---------|
| `package.json` | extension manifest — registers the `cheatah` language, grammar, walkthrough |
| `language-configuration.json` | comments, brackets, auto-closing, indentation |
| `syntaxes/cheatah.tmLanguage.json` | the TextMate grammar (the highlighter) |
| `extension.js` | runtime — hover, autocomplete, live errors, C++ types; supervises every process it starts |
| `data/functions.json` | generated doc database (stdlib + builtins) the providers read |
| `scripts/gen-hover-docs.py` | regenerates `data/functions.json` from `docs/xml` (Doxygen) |
| `test/` | headless tests (`node test/run.js`): the providers against a stub `vscode`, process supervision against a stand-in `purrc` |
| `walkthroughs/` | the "Get Started with cheatah" walkthrough shown on install |

## Highlighting on GitHub

GitHub colorizes code via [github-linguist](https://github.com/github-linguist/linguist),
which recognizes a language only after it's merged there — and that has an
**adoption bar** (a grammar plus the extension being used across many public
repos). Until then:

- **`.purr` files on github.com** are mapped to Python highlighting by the repo's
  root [`.gitattributes`](../../.gitattributes) (`*.purr linguist-language=Python`).
- **README fenced code blocks** use ```` ```python ```` — the closest built-in
  highlighter GitHub offers.

`syntaxes/cheatah.tmLanguage.json` is the artifact a future Linguist submission
needs (Linguist consumes TextMate grammars), so the work here is reusable when
cheatah is ready to apply for native GitHub support.
