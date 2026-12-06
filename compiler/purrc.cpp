// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
// purrc — the cheatah compiler.
//
// Compiles a .purr program into a loadable module that the cheatah runtime runs:
//   purrc <input.purr> [-o <output>]
//
// Pipeline: read -> lex -> parse -> codegen C++ -> invoke the C++ backend to build
// a shared module (exporting purr_main()). The module statically links the stdlib
// libraries the program imported, so it is self-contained when the runtime loads it.

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>  // _spawnvp / _P_WAIT
#else
#include <chrono>      // the --types backend deadline
#include <csignal>     // --types ends its backend when purrc itself is told to stop
#include <filesystem>  // the --types prelude cache
#include <fcntl.h>     // open with 0600 (restrict the secret key file)
#include <poll.h>      // feed the --types backend and read it back without blocking on either
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>  // PR_SET_PDEATHSIG: the --types backend dies with purrc
#endif
#endif

#include "build_fingerprint.hpp"
#include "codegen.hpp"
#include "ed25519.hpp"
#include "hashlib.hpp"
#include "parser.hpp"
#include "variables.hpp"
#include "version.hpp"

#ifndef CHEATAH_ROOT
#define CHEATAH_ROOT ""
#endif
#ifndef CHEATAH_LIB_DIR
#define CHEATAH_LIB_DIR ""
#endif
#ifndef CHEATAH_CXX
#define CHEATAH_CXX "c++"
#endif
// The archiver used to bundle an opaque library module's compiled object into
// libcheatah_<m>.a (baked by CMake as CMAKE_AR; the default is the Linux fallback).
#ifndef CHEATAH_AR
#define CHEATAH_AR "ar"
#endif
// Platform-computed by cmake/Portability.cmake; '|'-joined flag lists + the loadable
// module extension. The defaults below are the fallback for a non-CMake build; they are
// keyed off the host platform macros so a hand-built purrc still emits a working module
// (Apple Silicon wants -mcpu=native, not -march=native; macOS modules are .dylib).
#ifndef CHEATAH_CXXFLAGS
#  if defined(__APPLE__)
#    define CHEATAH_CXXFLAGS "-std=c++20|-O3|-DNDEBUG|-fno-math-errno|-mcpu=native|-fPIC|-shared|-pthread|-w"
#  else
#    define CHEATAH_CXXFLAGS "-std=c++20|-O3|-DNDEBUG|-fno-math-errno|-march=native|-fPIC|-shared|-pthread|-w"
#  endif
#endif
#ifndef CHEATAH_MATHLINK
#  if defined(__APPLE__)
#    define CHEATAH_MATHLINK ""
#  else
#    define CHEATAH_MATHLINK "-lm"
#  endif
#endif
// Archive-group flags for THIS linker. GNU ld gets the backstop; ld64 REJECTS the option
// ("ld: unknown options: --start-group --end-group") and link.exe has no equivalent -- both
// re-scan archives instead of making one ordered pass, so they need no grouping. The
// dependency-last ORDERING purrc already emits is the mechanism and is portable; this is only
// the belt on top of it. Empty strings emit nothing.
#ifndef CHEATAH_GROUP_BEGIN
#  if defined(_WIN32) || defined(__APPLE__)
#    define CHEATAH_GROUP_BEGIN ""
#  else
#    define CHEATAH_GROUP_BEGIN "-Wl,--start-group"
#  endif
#endif
#ifndef CHEATAH_GROUP_END
#  if defined(_WIN32) || defined(__APPLE__)
#    define CHEATAH_GROUP_END ""
#  else
#    define CHEATAH_GROUP_END "-Wl,--end-group"
#  endif
#endif
#ifndef CHEATAH_MODULE_EXT
#  if defined(_WIN32)
#    define CHEATAH_MODULE_EXT ".dll"
#  elif defined(__APPLE__)
#    define CHEATAH_MODULE_EXT ".dylib"
#  else
#    define CHEATAH_MODULE_EXT ".so"
#  endif
#endif

using namespace cheatah;

namespace cheatah::purrc {

// Thrown by validate_cpp() when the generated C++ fails validation (see --validate-cpp).
// A distinct type so callers can catch exactly this failure mode (vs. a backend compile or
// I/O error) and report it as "the transpiler produced C++ that did not pass validation".
class CppValidationException : public std::runtime_error {
public:
    explicit CppValidationException(const std::string& message) : std::runtime_error(message) {}
};

// Validate the GENERATED C++ translation unit AFTER codegen but BEFORE the backend compiles
// it (opt-in via --validate-cpp). This is the hook for a future static check of the emitted
// .gen.cpp — e.g. asserting invariants about the code purrc produced. NOT IMPLEMENTED yet:
// it is intentionally a no-op so the flag + call site + exception type exist as wiring. When
// implemented, throw CppValidationException(reason) on failure.
inline void validate_cpp(const std::string& generated_source, const std::string& gen_path) {
    (void)generated_source;
    (void)gen_path;
    // TODO: validate the emitted C++; on failure `throw CppValidationException("<reason>");`.
}

}  // namespace cheatah::purrc

namespace {

// Run a program directly (NO shell) so arguments are passed verbatim — file paths can't
// be interpreted as shell syntax. POSIX uses fork + execvp; Windows has no fork, so it
// uses _spawnvp (also PATH-searching, also waits). Returns the exit code, or -1.
int run_process(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));  // NOLINT(cppcoreguidelines-pro-type-const-cast): execvp/_spawnvp take char* const[] and never write through it
    argv.push_back(nullptr);
#if defined(_WIN32)
    const intptr_t rc = _spawnvp(_P_WAIT, argv[0], argv.data());
    return rc < 0 ? -1 : static_cast<int>(rc);
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(argv[0], argv.data());
        std::perror("purrc: exec C++ compiler");
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// Split a '|'-joined flag string (baked in by CMake) into args, dropping empties.
// '|' never appears in a compiler flag, so this is unambiguous.
std::vector<std::string> split_flags(const std::string& joined) {
    std::vector<std::string> out;
    std::string cur;
    std::istringstream ss(joined);
    while (std::getline(ss, cur, '|'))
        if (!cur.empty()) out.push_back(cur);
    return out;
}

// Default output: drop a trailing ".purr", append the platform module extension
// (.so / .dylib / .dll).
std::string default_output(const std::string& input) {
    std::string base = input;
    const std::string ext = ".purr";
    if (base.size() >= ext.size() && base.compare(base.size() - ext.size(), ext.size(), ext) == 0) {
        base.erase(base.size() - ext.size());
    }
    return base + CHEATAH_MODULE_EXT;
}

// ---- integrity sidecars: checksum + Ed25519 signing -----------------------------------
std::string read_binary(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_file(const std::string& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << data;
    return static_cast<bool>(f);
}

// Write a SECRET file, owner-read/write only from the moment it is created (no window in
// which the seed exists at default permissions). POSIX: open with mode 0600.
bool write_secret_file(const std::string& path, const std::string& data) {
#if !defined(_WIN32)
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        const ssize_t w = ::write(fd, p, left);
        if (w <= 0) { ::close(fd); return false; }
        p += w;
        left -= static_cast<std::size_t>(w);
    }
    return ::close(fd) == 0;
#else
    return write_file(path, data);  // Windows ACLs are out of scope here
#endif
}

std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string base_name(const std::string& p) {
    const std::size_t slash = p.find_last_of("/\\");
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

// Directory portion of @p p ("." when it has none) — where a library's sidecars/archive
// are written next to its header.
std::string dir_name(const std::string& p) {
    const std::size_t slash = p.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : p.substr(0, slash);
}

// True when a file's first line is the purrc-generated marker. The sibling-fold auto-detect uses
// this to never fold a PREVIOUS generated output into itself.
bool is_generated_file(const std::string& path) {
    std::ifstream f(path);
    std::string first;
    if (!std::getline(f, first)) return false;
    while (!first.empty() && (first.back() == '\r' || first.back() == '\n')) first.pop_back();
    return first == ::cheatah::kGeneratedMarker;
}

// A hand-written C++ base file, split for folding into a module.
struct BaseFold {
    std::string hoist;               // #include/#pragma/#define + comment lines -> file scope
    std::string body;                // the rest -> inside `namespace cheatah::<m>`, before types
    std::vector<std::string> deps;   // tokens from the base's own `// cheatah-deps:` line
    std::vector<std::string> links;  // tokens from the base's own `// cheatah-link:` line
};

// Split a hand-written base C++ file into the file-scope HOIST region (leading #include/#pragma/
// #define and comment/blank lines) and the BODY (everything from the first real declaration on).
// An #include cannot live inside a namespace, so its directives must precede the namespace; the body
// is what gets wrapped. The base's own `#pragma once` is dropped (the generated header emits one),
// and its `// cheatah-deps:`/`// cheatah-link:` markers are lifted out to be merged into the output.
BaseFold fold_base(const std::string& text) {
    BaseFold out;
    std::istringstream in(text);
    std::string line;
    bool in_body = false;
    bool in_block_comment = false;
    while (std::getline(in, line)) {
        if (in_body) {
            out.body += line;
            out.body += "\n";
            continue;
        }
        const std::string t = trim(line);
        // A marker line is lifted, never emitted verbatim.
        auto marker_tokens = [&](const char* tag, std::vector<std::string>& into) -> bool {
            const std::string s(tag);
            if (t.compare(0, s.size(), s) != 0) return false;
            std::istringstream toks(t.substr(s.size()));
            std::string tok;
            while (toks >> tok) into.push_back(tok);
            return true;
        };
        if (!in_block_comment && marker_tokens("// cheatah-deps:", out.deps)) continue;
        if (!in_block_comment && marker_tokens("// cheatah-link:", out.links)) continue;

        const bool blank = t.empty();
        const bool comment = in_block_comment || t.compare(0, 2, "//") == 0 || t.compare(0, 2, "/*") == 0;
        const bool directive = !t.empty() && t[0] == '#';
        if (blank || comment || directive) {
            if (t.compare(0, 2, "/*") == 0 && t.find("*/") == std::string::npos) in_block_comment = true;
            else if (in_block_comment && t.find("*/") != std::string::npos) in_block_comment = false;
            // Drop the base's own `#pragma once`; keep every other hoistable line.
            if (!directive || t.find("pragma") == std::string::npos || t.find("once") == std::string::npos) {
                out.hoist += line;
                out.hoist += "\n";
            }
            continue;
        }
        // First real declaration: the body starts here.
        in_body = true;
        out.body += line;
        out.body += "\n";
    }
    return out;
}

// Write <output>.sha512 in sha512sum format (so `sha512sum -c` also validates it).
// Module integrity uses SHA-512 — a 512-bit digest — throughout; SHA-256 remains in the
// `hashlib` stdlib module for applications that want it, but is not used for signing.
bool write_checksum(const std::string& output) {
    const std::string hex = cheatah::hashlib::sha512(read_binary(output));
    return write_file(output + ".sha512", hex + "  " + base_name(output) + "\n");
}

// Sign @p data with the Ed25519 secret seed in @p keyfile, writing @p sigpath in the
// cheatah-sig format. @p label names the artifact in messages. Returns 0 on success.
int sign_blob(const std::string& keyfile, const std::string& data, const std::string& sigpath,
              const std::string& label) {
    const std::string secret = trim(read_binary(keyfile));
    if (secret.size() != 64) {
        std::cerr << "purrc: '" << keyfile << "' is not a 64-hex Ed25519 secret key\n";
        return 1;
    }
    std::string pub, sig;
    try {
        pub = cheatah::ed25519::public_key(secret);
        sig = cheatah::ed25519::sign(secret, data);
    } catch (const std::exception& e) {
        std::cerr << "purrc: " << label << " signing failed: " << e.what() << "\n";
        return 1;
    }
    if (!write_file(sigpath, "cheatah-sig v1\npubkey " + pub + "\nsig " + sig + "\n")) {
        std::cerr << "purrc: cannot write '" << sigpath << "'\n";
        return 1;
    }
    std::cerr << "purrc: " << label << " -> " << sigpath << " (public key " << pub << ")\n";
    return 0;
}

// Sign <output> with the CODE-signing key in @p keyfile (writes <output>.sig + a SHA-512
// checksum sidecar).
int sign_output(const std::string& output, const std::string& keyfile) {
    write_checksum(output);
    return sign_blob(keyfile, read_binary(output), output + ".sig", "signed " + output);
}

// Write the build C-runtime manifest <output>.rt (arch / glibc / libstdc++ the module was
// compiled against — see compiler/build_fingerprint.hpp).
bool write_runtime_manifest(const std::string& output) {
    return write_file(output + ".rt", cheatah::build_runtime_manifest());
}

// Write <output>.rt and sign it with the RUNTIME key in @p rtkey (a SEPARATE key from the
// code-signing key) -> <output>.rt.sig. Returns 0 on success.
int sign_runtime(const std::string& output, const std::string& rtkey) {
    if (!write_runtime_manifest(output)) {
        std::cerr << "purrc: cannot write '" << output << ".rt'\n";
        return 1;
    }
    return sign_blob(rtkey, cheatah::build_runtime_manifest(), output + ".rt.sig",
                     "runtime-signed " + output);
}

// Generate an Ed25519 keypair into <prefix>.key (secret, mode 0600) + <prefix>.pub.
int keygen(const std::string& prefix) {
    std::string secret, pub;
    try {
        secret = cheatah::ed25519::generate();
        pub = cheatah::ed25519::public_key(secret);
    } catch (const std::exception& e) {
        std::cerr << "purrc: key generation failed: " << e.what() << "\n";
        return 1;
    }
    const std::string keyfile = prefix + ".key";
    if (!write_secret_file(keyfile, secret + "\n") || !write_file(prefix + ".pub", pub + "\n")) {
        std::cerr << "purrc: cannot write keypair files for '" << prefix << "'\n";
        return 1;
    }
    std::cout << "purrc: wrote " << keyfile << " (SECRET — keep private) and " << prefix
              << ".pub\npublic key: " << pub << "\n";
    return 0;
}

// ---- cheatah library modules (purrc --emit-library) -------------------------------------
// A cheatah library module is a `.purr` compiled to an IMPORTABLE header (+, for opaque
// builds, a static archive) living in `namespace cheatah::<m>`. Unlike a hand-written C++
// stdlib module, purrc SIGNS its header: a `<m>.hpp.sha512` sidecar sits next to it. purrc
// uses that sidecar both to recognise a cheatah module at import time and to verify the
// header (and archive) have not changed before compiling a consumer against them.

bool file_exists(const std::string& p) { return std::ifstream(p, std::ios::binary).good(); }

// Extra ':'-separated roots to search for cheatah library modules (each holds <m>/<m>.hpp),
// so external/opaque modules — and tests — resolve without rebuilding purrc. The baked
// stdlib root is always searched last (first-party modules live there too).
// Roots supplied for THIS invocation: `--import-root <dir>` (repeatable, e.g. populated by a
// package manager from a project's dependencies) plus the directory of the file being
// compiled (so a module sitting next to the source resolves with no configuration — like
// Python importing a sibling). Searched BEFORE the env path and the baked stdlib root.
// (Held in BuildInputs::import_roots.)

// Extra inputs for the FINAL link, supplied by `--link <arg>` (repeatable): a compiled
// archive (or a `-l` flag) for a dependency whose definitions the build provides rather than
// the compiler — e.g. an external project's own static library for a module it `import`s by
// relative path / --import-root. Appended after the program object so its references resolve.
// (Held in BuildInputs::link_inputs.)

// Extra C++ compile flags passed straight through to the backend compile (`--cxxflag <flag>`,
// repeatable; also the env var CHEATAH_CXXFLAGS_EXTRA, whitespace-separated). This is how a build /
// the biome package manager forwards an extension's REQUIRED compile options — e.g. a GPU extension
// that needs `-fblocks`, `-DCHEATAH_GPU_BACKEND_METAL`, or an `-I<sdk>/include`. Injected ahead of the
// generated source so `-include` / `-I` / `-D` take effect, and applied to the program build, the
// `--emit-library` object build, and `--check`.
// (Held in BuildInputs::cxx_flags.)
struct BuildInputs {
    std::vector<std::string> import_roots;
    std::vector<std::string> link_inputs;
    std::vector<std::string> cxx_flags;
};
// The process-wide build inputs: filled from argv (and the env) in main, read by the resolver
// and the backend invocations.
BuildInputs& build_inputs() {
    static BuildInputs inputs;
    return inputs;
}

// Append the whitespace-separated flags in CHEATAH_CXXFLAGS_EXTRA to the cxx flags (biome / a CMake
// build sets this in the environment for a whole build tree).
void load_env_cxx_flags() {
    const char* e = std::getenv("CHEATAH_CXXFLAGS_EXTRA");  // NOLINT(concurrency-mt-unsafe): purrc is single-threaded; read once at startup
    if (!e) return;
    std::istringstream toks{std::string(e)};
    std::string t;
    while (toks >> t) build_inputs().cxx_flags.push_back(t);
}

std::vector<std::string> module_search_paths() {
    std::vector<std::string> roots;
    if (const char* mp = std::getenv("CHEATAH_MODULE_PATH")) {  // NOLINT(concurrency-mt-unsafe): purrc is single-threaded; read once at startup
        std::string cur;
        std::istringstream ss(mp);
        while (std::getline(ss, cur, ':')) if (!cur.empty()) roots.push_back(cur);
    }
    roots.emplace_back(CHEATAH_ROOT);
    return roots;
}

// Parse a `<hex>  <name>` sha512sum sidecar -> the lowercased hex digest ("" on failure).
std::string read_checksum_hex(const std::string& path) {
    std::ifstream f(path);
    std::string hex;
    if (!(f >> hex)) return "";
    for (char& c : hex) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return hex;
}

// Parse a `cheatah-sig v1` sidecar -> (pubkey, sig) hex; false on malformed input.
bool read_sig(const std::string& path, std::string& pub, std::string& sig) {
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line) || !line.starts_with("cheatah-sig")) return false;
    pub.clear();
    sig.clear();
    while (std::getline(f, line)) {
        std::istringstream ls(line);
        std::string tag, val;
        ls >> tag >> val;
        if (tag == "pubkey") pub = val;
        else if (tag == "sig") sig = val;
    }
    return !pub.empty() && !sig.empty();
}

// Trust list (authorized signing public keys) for STRICT verification. Reuses the runtime
// convention: a file named by $CHEATAH_TRUST, one 64-hex key per non-comment line. Empty
// (the default) => checksum-only: a change/corruption is STILL always caught.
std::vector<std::string> load_trust() {
    std::vector<std::string> keys;
    const char* tp = std::getenv("CHEATAH_TRUST");  // NOLINT(concurrency-mt-unsafe): purrc is single-threaded; read once at startup
    if (!tp) return keys;
    std::ifstream f(tp);
    std::string line;
    while (std::getline(f, line)) {
        const std::string k = trim(line);
        if (!k.empty() && k[0] != '#') keys.push_back(k);
    }
    return keys;
}

// Verify one artifact (a module header or its archive) against its sidecars. The checksum
// is ALWAYS enforced (detects any change). When @p trusted is non-empty a valid `.sig` from
// a trusted key is additionally REQUIRED (fail-closed). "" on success, else the reason.
std::string verify_artifact(const std::string& path, const std::vector<std::string>& trusted) {
    const std::string want = read_checksum_hex(path + ".sha512");
    if (want.empty()) return "missing/unreadable checksum '" + path + ".sha512'";
    if (cheatah::hashlib::sha512(read_binary(path)) != want)
        return "checksum mismatch for '" + path + "' (it changed since signing)";
    if (trusted.empty()) return "";  // checksum-only ("Off")
    std::string pub, sig;
    if (!read_sig(path + ".sig", pub, sig))
        return "missing/invalid signature for '" + path + "'";
    bool trust_ok = false;
    for (const std::string& k : trusted) if (k == pub) { trust_ok = true; break; }
    if (!trust_ok) return "'" + path + "' is signed by an untrusted key (" + pub + ")";
    if (!cheatah::ed25519::verify(pub, read_binary(path), sig))
        return "bad signature for '" + path + "'";
    return "";
}

// A resolved import: where its header is included from, and the archive to link (empty for
// a header-only transparent cheatah module or — historically — none).
struct ResolvedModule {
    std::string include_dir;  // -I<this> so `#include "<m>.hpp"` resolves
    std::string archive;      // libcheatah_<m>.a to link, or "" if header-only / built elsewhere
    bool cheatah_lib = false; // true: a purrc-emitted, signed cheatah module
    std::string header;       // the resolved header path
    bool resolved = false;    // false: no header found in any root (caller reports a clear error)
};

// Classify + locate an imported module `m`, searching, in order: the relative/declared roots
// (the source's own dir + `--import-root`), the env path, then the baked stdlib root. A module
// is whatever exposes a `<m>.hpp` — either as `<root>/<m>/<m>.hpp` (a package dir) or
// `<root>/<m>.hpp` (a header sitting right next to the source, Python-sibling style). A signed
// sidecar (`.hpp.sha512`) marks a verified cheatah library; an unsigned header is a plain
// local/external module (its compiled definitions, if any, are linked by the build, not here).
// A co-located `libcheatah_<m>.a` is linked if present, but is NOT required.
ResolvedModule resolve_module(const std::string& m) {
    // 1) Caller-declared / relative roots (`--import-root` + the source's own dir). A module
    //    here may be a signed cheatah library OR a plain header — as a package dir
    //    (<root>/<m>/<m>.hpp) or a sibling file (<root>/<m>.hpp), Python-style. Its compiled
    //    definitions, if any, are the build's job; a co-located archive is linked if present
    //    but not required. This is the path an external project / package manager uses.
    // Prefer <m>.gen.hpp (a module with folded hand-written C++) over a plain <m>.hpp.
    std::string gen_name = m;
    gen_name += ".gen.hpp";
    std::string plain_name = m;
    plain_name += ".hpp";
    std::string archive_name = "libcheatah_";
    archive_name += m;
    archive_name += ".a";
    for (const std::string& root : build_inputs().import_roots) {
        std::string package_dir = root;
        package_dir += "/";
        package_dir += m;
        for (const std::string& inc : {package_dir, root}) {
            for (const std::string& fname : {gen_name, plain_name}) {
                std::string hdr = inc;
                hdr += "/";
                hdr += fname;
                if (!file_exists(hdr)) continue;
                ResolvedModule r;
                r.include_dir = inc;
                r.resolved = true;
                std::string sidecar = hdr;
                sidecar += ".sha512";
                r.cheatah_lib = file_exists(sidecar);
                r.header = std::move(hdr);
                std::string ar = inc;
                ar += "/";
                ar += archive_name;
                if (file_exists(ar)) r.archive = std::move(ar);
                return r;
            }
        }
    }
    // 2) Signed cheatah library modules on the env path / baked root (unchanged behavior).
    for (const std::string& root : module_search_paths()) {
        std::string dir = root;
        dir += "/";
        dir += m;
        std::string hdr = dir;
        hdr += "/";
        hdr += plain_name;
        std::string sidecar = hdr;
        sidecar += ".sha512";
        if (file_exists(sidecar)) {
            ResolvedModule r;
            r.cheatah_lib = true;
            r.resolved = true;
            std::string ar = dir;
            ar += "/";
            ar += archive_name;
            if (file_exists(ar)) r.archive = std::move(ar);  // opaque module: link its hidden defs
            r.include_dir = std::move(dir);
            r.header = std::move(hdr);
            return r;
        }
    }
    // 3) Baked toolchain fallback (first-party stdlib modules under the toolchain root; their
    //    archives live in the lib dir). A HEADER-ONLY stdlib module (e.g. `memory`) has no archive,
    //    so link it only if the .a actually exists — matching the guards at (1)/(2). Setting a
    //    nonexistent archive here would fail the link of every header-only import.
    ResolvedModule r;
    r.include_dir = std::string(CHEATAH_ROOT) + "/" + m;
    const std::string ar = std::string(CHEATAH_LIB_DIR) + "/libcheatah_" + m + ".a";
    if (file_exists(ar)) r.archive = ar;
    r.header = r.include_dir + "/" + m + ".hpp";
    r.resolved = file_exists(r.header);
    return r;
}

// codegen emits `#include "<m>.hpp"` for every import, but a module with folded C++ resolves to
// `<m>.gen.hpp`. Rewrite those includes so the consumer picks up the merged header (which carries the
// namespace) rather than the naked hand-written fragment. Only modules that actually resolve to a
// `.gen.hpp` are touched; stdlib includes (`ndarray.hpp`, …) are left alone.
void rewrite_gen_includes(std::string& text, const std::vector<std::string>& modules) {
    for (const std::string& m : modules) {
        const ResolvedModule r = resolve_module(m);
        const std::string gen = m + ".gen.hpp";
        if (!r.resolved || r.header.size() < gen.size() ||
            r.header.compare(r.header.size() - gen.size(), gen.size(), gen) != 0)
            continue;
        const std::string from = "#include \"" + m + ".hpp\"";
        const std::string to = "#include \"" + gen + "\"";
        for (std::size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size())
            text.replace(pos, from.size(), to);
    }
}

// Report any imported module that resolves to no header. A clear compiler error (telling the
// user exactly how to point the compiler at the module) beats the confusing downstream C++
// "<m>.hpp: No such file or directory". Returns true iff every module resolved.
bool all_modules_resolved(const std::vector<std::string>& modules, const std::string& src) {
    bool ok = true;
    for (const std::string& m : modules) {
        if (resolve_module(m).resolved) continue;
        ok = false;
        std::cerr << "purrc: " << src << ": cannot resolve `import " << m << "`: no '" << m
                  << "/" << m << ".hpp' or '" << m << ".hpp' relative to the source, and no "
                     "module '" << m << "' on the import path. Place it next to the source, "
                     "pass --import-root <dir>, or declare it as a dependency (cheatah.toml).\n";
    }
    return ok;
}

// A `// cheatah-link:` token is spliced into the consumer's C++ compile+link command (see the
// callers), which the driver runs — so it must be a genuine LINKER INPUT, never a general compiler
// flag. Allowing anything through would be arbitrary code execution on the consumer's BUILD HOST:
// `-fplugin=/tmp/evil.so`, `-specs=/tmp/evil`, `@/tmp/response`, `-B/attacker/dir`, or `-Wl,…` each
// run or load attacker code at build time. Harmless under today's single-trust import path, but a
// supply-chain hole the moment biome feeds purrc third-party module headers — and signing
// authenticates the author, it does not constrain the flags a compromised-but-trusted dep injects.
// So allow ONLY: `-l<lib>` (link a library), `-L<dir>` (library search path), and the well-known
// `-pthread` driver flag (used by the memory/thread modules). Everything else is dropped.
bool is_safe_link_flag(const std::string& t) {
    if (t == "-pthread") return true;
    if (t.starts_with("-l") && t.size() > 2) return true;  // -lcurl, -lvulkan, -lpthread
    if (t.starts_with("-L") && t.size() > 2) return true;  // -L<dir>
    return false;
}

// External link flags a module's header declares via a `// cheatah-link:` marker (scanned
// from the first few lines, like `// cheatah-deps:`). A module whose hidden definitions
// call into a native library it STATICALLY BUNDLES into its own archive still needs the
// final link to pull in that library's own system dependencies (e.g. a module bundling an
// HTTP client adds `-lcurl`; one spawning threads adds `-lpthread`). Each whitespace-separated
// token is validated against is_safe_link_flag and appended in header order; an unsafe token is
// DROPPED with a warning (so it can never reach the backend). Empty for the vast majority of modules.
std::vector<std::string> module_link_flags(const std::string& header_path) {
    std::vector<std::string> flags;
    std::ifstream hdr(header_path);
    std::string line;
    const std::string tag = "// cheatah-link:";
    for (int scanned = 0; scanned < 8 && std::getline(hdr, line); ++scanned) {
        if (line.compare(0, tag.size(), tag) != 0) continue;
        std::istringstream toks(line.substr(tag.size()));
        std::string t;
        while (toks >> t) {
            if (is_safe_link_flag(t)) {
                flags.push_back(t);
            } else {
                std::cerr << "purrc: ignoring unsafe cheatah-link flag '" << t << "' in " << header_path
                          << " (only -l/-L/-pthread are honored)\n";
            }
        }
        break;
    }
    return flags;
}

// Emit @p input as a cheatah library module: write the importable header, and (opaque
// builds) compile the hidden definitions into libcheatah_<m>.a. Both artifacts get a
// SHA-512 checksum sidecar (so a consumer can confirm they have not changed) and, with
// --sign, an Ed25519 signature. Returns a process exit code.
int emit_library(const std::string& input, const std::string& source, std::string output,
                 bool transparent, const std::string& sign_key, bool remove_unused, bool split,
                 const std::string& reexport_ns, const std::string& base_header,
                 const std::string& base_source) {
    const bool has_base = !base_header.empty() || !base_source.empty();
    // A folded C++ base makes the output a `.gen.hpp`, so it never overwrites the hand-written base.
    const std::string out_ext = has_base ? ".gen.hpp" : ".hpp";
    if (output.empty()) {
        std::string base = input;
        const std::string ext = ".purr";
        if (base.size() >= ext.size() && base.compare(base.size() - ext.size(), ext.size(), ext) == 0)
            base.erase(base.size() - ext.size());
        output = base + out_ext;
    }
    // Refuse to write over a hand-written base — even if -o points at it.
    if ((!base_header.empty() && output == base_header) ||
        (!base_source.empty() && output == base_source)) {
        std::cerr << "purrc: refusing to overwrite the hand-written base '"
                  << (output == base_header ? base_header : base_source)
                  << "' — the folded output is a .gen.hpp\n";
        return 1;
    }
    std::string name = base_name(output);
    // Strip `.gen.hpp` or `.hpp` so the module name stays `foo` either way.
    if (name.size() > 8 && name.compare(name.size() - 8, 8, ".gen.hpp") == 0)
        name.erase(name.size() - 8);
    else if (name.size() > 4 && name.compare(name.size() - 4, 4, ".hpp") == 0)
        name.erase(name.size() - 4);

    const ParseResult pr = parse_source(source);
    if (!pr.ok()) {
        for (const Diagnostic& d : pr.diagnostics)
            std::cerr << input << ":" << d.pos.line << ":" << d.pos.column << ": error: "
                      << d.message << "\n";
        return 1;
    }
    LibOptions opts;
    opts.module_name = name;
    // --split needs the header/impl SPLIT codegen (out-of-line defs in impl_source), the same split
    // opaque mode uses — but we emit it as a sibling .cpp instead of compiling + hiding it. So a split
    // build is never "transparent" (which would inline everything into the header).
    opts.transparent = transparent && !split;
    opts.remove_unused = remove_unused;

    // Fold the hand-written base C++ into the module: its includes hoisted to file scope, its body
    // wrapped in `namespace cheatah::<m>` before the transpiled types. A base .cpp is folded the same
    // way (its definitions must be `inline`, since a transparent header is included in many TUs). The
    // base's own cheatah-deps / cheatah-link markers are merged into the output below.
    BaseFold base;
    for (const std::string& bf : {base_header, base_source}) {
        if (bf.empty()) continue;
        const BaseFold f = fold_base(read_binary(bf));
        base.hoist += f.hoist;
        base.body += f.body;
        base.deps.insert(base.deps.end(), f.deps.begin(), f.deps.end());
        base.links.insert(base.links.end(), f.links.begin(), f.links.end());
    }
    opts.base_hoist = base.hoist;
    opts.base_body = base.body;
    const CodegenResult cg = codegen_library(pr.program, opts);
    if (!cg.ok()) {
        for (const std::string& d : cg.diagnostics) std::cerr << "purrc: " << d << "\n";
        return 1;
    }

    // Record the module's own imports in the header (`// cheatah-deps: ...`), so a program
    // importing THIS module transitively resolves and links them (see all_modules below). A folded
    // base's own cheatah-deps are merged in, so a consumer of foo.gen.hpp gets the base's include
    // dirs too.
    std::string header_text = cg.header_source;
    rewrite_gen_includes(header_text, cg.modules);  // an imported .gen module: #include its .gen.hpp
    std::vector<std::string> deps = cg.modules;
    for (const std::string& d : base.deps)
        if (std::find(deps.begin(), deps.end(), d) == deps.end()) deps.push_back(d);
    std::string prepend;
    if (!deps.empty()) {
        prepend += "// cheatah-deps:";
        for (const std::string& dep : deps) prepend += " " + dep;
        prepend += "\n";
    }
    // A folded base's cheatah-link flags ride along too, so foo.gen.hpp's consumer links them.
    if (!base.links.empty()) {
        prepend += "// cheatah-link:";
        for (const std::string& l : base.links) prepend += " " + l;
        prepend += "\n";
    }
    if (!prepend.empty()) {
        const std::size_t first_nl = header_text.find('\n');
        header_text.insert(first_nl == std::string::npos ? header_text.size() : first_nl + 1,
                           prepend);
    }
    // --reexport: append a host-namespace alias so a consumer can reference <ns>::<m> directly — the
    // job a hand-written re-export shim used to do. The module itself stays ::cheatah::<m>.
    if (!reexport_ns.empty()) {
        header_text += "\n// Re-exported under the host namespace (--reexport " + reexport_ns + "):\n";
        header_text += "namespace " + reexport_ns + " { namespace " + name + " = ::cheatah::" + name
                     + "; }\n";
    }
    if (!write_file(output, header_text)) {
        std::cerr << "purrc: cannot write '" << output << "'\n";
        return 1;
    }

    // --split: pure transpilation. Emit the out-of-line definitions as a sibling <m>.cpp (portable
    // C++ that #includes <m>.hpp) and STOP — no C++ compile, no archive, no signing. The host build
    // compiles the .cpp with any C++ compiler and its own flags (release, -march=native, ...), so a
    // .purr module drops into a normal C++ build as a plain <m>.hpp + <m>.cpp pair (no gen/ folder,
    // no purrc-managed archive). Templates/inline stay in the header; long defs live in the source.
    if (split) {
        std::string cpp_path = output;
        if (cpp_path.size() > 4 && cpp_path.compare(cpp_path.size() - 4, 4, ".hpp") == 0)
            cpp_path.replace(cpp_path.size() - 4, 4, ".cpp");
        else
            cpp_path += ".cpp";
        if (!write_file(cpp_path, cg.impl_source)) {
            std::cerr << "purrc: cannot write '" << cpp_path << "'\n";
            return 1;
        }
        std::cerr << "purrc: " << input << " -> " << output << " + " << cpp_path << " (split)\n";
        return 0;
    }

    // Opaque: compile the hidden definitions to an object and archive them. The object
    // compile reuses the program flags but targets a relocatable object (-c, no -shared).
    if (!transparent) {
        const std::string impl_path = output + ".impl.gen.cpp";
        const std::string obj_path = output + ".impl.o";
        const std::string archive = dir_name(output) + "/libcheatah_" + name + ".a";
        if (!write_file(impl_path, cg.impl_source)) {
            std::cerr << "purrc: cannot write '" << impl_path << "'\n";
            return 1;
        }
        std::vector<std::string> cc = {CHEATAH_CXX};
        for (const std::string& f : split_flags(CHEATAH_CXXFLAGS))
            if (f != "-shared") cc.push_back(f);
        cc.emplace_back("-c");
        for (const std::string& f : build_inputs().cxx_flags) cc.push_back(f);      // build/biome passthrough
        cc.push_back(std::string("-I") + CHEATAH_ROOT + "/builtins");  // the cheatah prelude
        cc.push_back(std::string("-I") + dir_name(output));            // <m>.hpp
        for (const std::string& dep : cg.modules)
            cc.push_back(std::string("-I") + CHEATAH_ROOT + "/" + dep);
        cc.push_back(impl_path);
        cc.emplace_back("-o");
        cc.push_back(obj_path);
        if (run_process(cc) != 0) {
            std::cerr << "purrc: C++ backend failed building '" << name << "' implementation\n";
            return 1;
        }
        std::vector<std::string> ar = {CHEATAH_AR, "rcs", archive, obj_path};
        if (run_process(ar) != 0) {
            std::cerr << "purrc: archiver failed for '" << archive << "'\n";
            return 1;
        }
        // Delete the intermediate impl TU + object: keeping the generated `.cpp` would
        // LEAK the very source an opaque build exists to hide. The signed archive is the
        // only shipped artifact carrying the definitions.
        static_cast<void>(std::remove(impl_path.c_str()));  // best-effort cleanup; the leak
        static_cast<void>(std::remove(obj_path.c_str()));   // check below is the real gate
        if (!sign_key.empty()) {
            if (const int rc = sign_output(archive, sign_key); rc != 0) return rc;
        } else if (!write_checksum(archive)) {
            std::cerr << "purrc: cannot write '" << archive << ".sha512'\n";
            return 1;
        }
        std::cerr << "purrc: " << input << " -> " << output << " + " << archive
                  << " (opaque)\n";
    } else {
        std::cerr << "purrc: " << input << " -> " << output << " (transparent)\n";
    }

    // The header always carries a checksum so a consumer can verify it is unchanged; with
    // --sign it is additionally Ed25519-signed.
    if (!sign_key.empty()) {
        if (const int rc = sign_output(output, sign_key); rc != 0) return rc;
    } else if (!write_checksum(output)) {
        std::cerr << "purrc: cannot write '" << output << ".sha512'\n";
        return 1;
    }
    return 0;
}

// The immediate dependencies of one module: the hardcoded table for the C++-authored stdlib,
// plus the `// cheatah-deps:` marker a purrc-emitted library records for itself (written by
// emit_library), so .purr-authored modules pull their imports in without a hardcoded entry.
std::vector<std::string> module_deps(const std::string& m) {
    static const std::map<std::string, std::vector<std::string>> kDeps = {
        {"linalg", {"ndarray"}},
        {"ed25519", {"hashlib"}},
        {"tls", {"x25519", "aead", "hashlib", "ed25519", "socket", "p256", "p384"}},
        {"websocket", {"tls", "socket", "os"}},
        {"p256", {"hashlib"}},
        {"p384", {"hashlib"}},
    };
    std::vector<std::string> out;
    const auto it = kDeps.find(m);
    if (it != kDeps.end()) out = it->second;

    const ResolvedModule r = resolve_module(m);
    if (r.resolved && !r.header.empty()) {
        std::ifstream hdr(r.header);
        std::string line;
        // 32, not 8: the marker sits under whatever banner comment the module carries, and a
        // deploy header was already sitting on line 8 exactly — one added comment line from
        // silently dropping every dependency it declares, with no diagnostic anywhere.
        for (int scanned = 0; scanned < 32 && std::getline(hdr, line); ++scanned) {
            const std::string tag = "// cheatah-deps:";
            if (line.compare(0, tag.size(), tag) != 0) continue;
            std::istringstream deps(line.substr(tag.size()));
            std::string dep;
            while (deps >> dep) out.push_back(dep);
            break;
        }
    }
    return out;
}

// builtins (always available) + the imported modules + their transitive deps, in LINK order:
// a dependent is emitted before its dependency (tls before hashlib, linalg before ndarray).
//
// THIS ORDER IS LOAD-BEARING, and getting it wrong fails in the worst possible way. These are
// static archives, and a .a only contributes the members that resolve a symbol left undefined
// by something EARLIER on the command line. Emit hashlib before tls and the linker walks past
// hashlib's member while nothing needs it yet; tls.cpp then references
// hashlib::hkdf_expand_sha384, and because a shared object is permitted to carry undefined
// symbols the link SUCCEEDS — the failure is deferred all the way to dlopen, as
// `undefined symbol` at runtime, a long way from the cause.
//
// That is not hypothetical: this function used to append `imported` verbatim, and `imported`
// arrives alphabetically sorted (codegen keeps its roots in a std::set). So any program that
// imported both hashlib and tls got them in exactly the broken order, while `import tls` alone
// worked — because hashlib was then discovered as tls's DEPENDENCY and appended after it. See
// PreviouslyBroken.TlsLinksWhenHashlibIsAlsoImported.
//
// Post-order DFS gives the invariant directly: a module is appended only once every module it
// depends on has been visited, so it always lands ahead of them. Cycles are cut by the
// in-progress mark rather than looping.
std::vector<std::string> all_modules(const std::vector<std::string>& imported) {
    std::vector<std::string> ordered;          // dependencies-last, built by the DFS
    std::set<std::string> done;                // fully emitted
    std::set<std::string> active;              // on the current DFS path (cycle guard)

    // Emits m's dependencies first, then m — so `ordered` ends up dependency-first. The caller
    // reverses it once, which puts every dependent ahead of what it needs.
    const std::function<void(const std::string&)> visit = [&](const std::string& m) {
        if (done.contains(m) || !active.insert(m).second) return;
        for (const std::string& dep : module_deps(m)) visit(dep);
        active.erase(m);
        if (done.insert(m).second) ordered.push_back(m);
    };

    for (const std::string& m : imported) visit(m);
    visit("builtins");

    std::reverse(ordered.begin(), ordered.end());
    return ordered;
}

// Semantic validation of the `constexpr` surface (`constexpr let` / `constexpr fn` /
// `constexpr match`). It surfaces FRIENDLY, .purr-located messages in `--check` BEFORE the
// (often cryptic) C++ backend errors a misuse would otherwise produce. It is scope-aware so
// the editor never gets a false positive: a `constexpr let` may be shadowed by a later plain
// `let` of the same name in an inner scope, and only the nearest binding decides.
class ConstexprChecker {
public:
    ConstexprChecker(std::string file, std::vector<std::string>& errors)
        : file_(std::move(file)), errors_(&errors) {}

    // Returns true iff no constexpr misuse was found.
    bool check(const Program& prog) {
        scopes_.emplace_back();  // global scope
        for (const StmtPtr& s : prog.body)
            if (s) check_stmt(*s);
        scopes_.pop_back();
        return errors_->empty();
    }

private:
    std::string file_;
    std::vector<std::string>* errors_;  // the caller's error sink (outlives the checker)
    std::vector<std::map<std::string, bool>> scopes_;  // name -> bound by `constexpr let`?

    void bind(const std::string& n, bool is_constexpr) { scopes_.back()[n] = is_constexpr; }
    // 1 = nearest binding is constexpr, 0 = runtime, -1 = unbound (param/global/unknown).
    int nearest(const std::string& n) const {
        for (const auto & scope : std::ranges::reverse_view(scopes_)) {
            const auto f = scope.find(n);
            if (f != scope.end()) return f->second ? 1 : 0;
        }
        return -1;
    }
    void err(unsigned line, const std::string& msg) {
        errors_->push_back(file_ + ":" + std::to_string(line) + ": error: " + msg);
    }
    void check_scope(const Block& body) {
        scopes_.emplace_back();
        for (const StmtPtr& s : body)
            if (s) check_stmt(*s);
        scopes_.pop_back();
    }

    void check_stmt(const Stmt& s) {
        switch (s.kind) {
            case StmtKind::Let: {
                const auto& l = static_cast<const Let&>(s);
                if (l.is_constexpr && !l.value)
                    err(s.line, "`constexpr let " + l.name + "` needs an initializer known at "
                                "compile time — a `constexpr` with no value is meaningless");
                bind(l.name, l.is_constexpr && l.value != nullptr);
                break;
            }
            case StmtKind::Assign: {
                const auto& a = static_cast<const Assign&>(s);
                if (a.target->kind == ExprKind::Ident &&
                    nearest(static_cast<const Ident&>(*a.target).name) == 1) {
                    const std::string& n = static_cast<const Ident&>(*a.target).name;
                    err(s.line, "cannot reassign `" + n + "`: it is `constexpr` (a compile-time "
                                "constant). Use a plain `let " + n + "` if it must change.");
                }
                break;
            }
            case StmtKind::If: {
                const auto& n = static_cast<const If&>(s);
                check_scope(n.then_body);
                check_scope(n.else_body);
                break;
            }
            case StmtKind::While: check_scope(static_cast<const While&>(s).body); break;
            case StmtKind::For:   check_scope(static_cast<const For&>(s).body); break;
            case StmtKind::With:  check_scope(static_cast<const With&>(s).body); break;
            case StmtKind::Try: {
                const auto& t = static_cast<const Try&>(s);
                check_scope(t.body);
                for (const Handler& h : t.handlers) check_scope(h.body);
                if (t.has_finally) check_scope(t.finally_body);
                break;
            }
            case StmtKind::Match: {
                const auto& m = static_cast<const Match&>(s);
                for (const MatchCase& c : m.cases) check_scope(c.body);
                break;
            }
            case StmtKind::FnDef: {
                const auto& f = static_cast<const FnDef&>(s);
                scopes_.emplace_back();
                for (const std::string& p : f.params) bind(p, false);  // params are runtime values
                for (const StmtPtr& st : f.body)
                    if (st) check_stmt(*st);
                scopes_.pop_back();
                break;
            }
            default:
                break;  // other statements carry no constexpr bindings of interest
        }
    }
};

// `--check`: lex/parse/codegen and run the C++ backend in SYNTAX-ONLY mode, with `#line`
// directives so every diagnostic points at the original .purr (the VS Code extension runs
// this to surface errors — a forgotten `let`, an unresolved symbol, a wrong argument count
// or type — exactly where the C++ type system rejects them). No module/output is produced.
// Diagnostics go to stderr; returns 0 iff the program is well-formed.
int run_check(const std::string& input, const std::string& source, bool remove_unused) {
    const ParseResult pr = parse_source(source);
    if (!pr.ok()) {
        for (const Diagnostic& d : pr.diagnostics)
            std::cerr << input << ":" << d.pos.line << ":" << d.pos.column << ": error: "
                      << d.message << "\n";
        return 1;
    }
    // Friendly, .purr-located checks of the `constexpr` surface BEFORE the C++ backend — a
    // misuse (e.g. reassigning a `constexpr let`) gets a clear message here instead of a
    // cryptic "assignment of read-only variable" from the backend.
    {
        std::vector<std::string> cx_errors;
        if (!ConstexprChecker(input, cx_errors).check(pr.program)) {
            for (const std::string& e : cx_errors) std::cerr << e << "\n";
            return 1;
        }
    }
    const CodegenResult cg = codegen(pr.program, input, remove_unused);  // source_file -> #line
    if (!cg.ok()) {
        for (const std::string& d : cg.diagnostics) std::cerr << "purrc: " << d << "\n";
        return 1;
    }
    const std::string gen_path = input + ".check.gen.cpp";
    if (!write_file(gen_path, cg.source)) {
        std::cerr << "purrc: cannot write '" << gen_path << "'\n";
        return 1;
    }
    const std::vector<std::string> mods = all_modules(cg.modules);
    if (!all_modules_resolved(mods, input)) {
        static_cast<void>(std::remove(gen_path.c_str()));  // best-effort transient cleanup
        return 1;
    }
    std::vector<std::string> args = {CHEATAH_CXX};
    for (const std::string& f : split_flags(CHEATAH_CXXFLAGS))
        if (f != "-shared") args.push_back(f);  // type-check only — don't try to link a module
    args.emplace_back("-fsyntax-only");
    for (const std::string& m : mods)
        args.push_back(std::string("-I") + resolve_module(m).include_dir);
    for (const std::string& f : build_inputs().cxx_flags) args.push_back(f);  // same flags as the real build
    args.push_back(gen_path);
    const int rc = run_process(args);
    static_cast<void>(std::remove(gen_path.c_str()));  // a transient TU; the .purr is the source of truth
    return rc == 0 ? 0 : 1;
}

// ---- `--types`: ask the C++ backend what type every variable has ---------------------------
//
// purrc infers no types (a `let` is C++ `auto`), so it asks the one program that knows: the
// backend runs over a translation unit carrying one probe per variable (codegen_types), names
// each probe's type in a diagnostic, and absorb_reports reads those back. Nothing is compiled
// to code, nothing runs, and nothing touches the disk — the unit goes to the backend through a
// pipe. Because an editor runs this on every pause in typing, the backend is SUPERVISED: it can
// never outlive the request that started it (see run_supervised).

#if !defined(_WIN32)

// The process group of the backend purrc is waiting on, for the handler below (0 = none).
volatile std::sig_atomic_t g_backend_group = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): a signal handler can only reach a global

// SIGTERM / SIGINT / SIGHUP while a backend runs: end the backend's whole group, then end
// purrc the way the signal meant to. Only async-signal-safe calls (kill, _exit).
extern "C" void end_backend_and_exit(int sig) {
    const pid_t group = g_backend_group;
    if (group > 0) static_cast<void>(::kill(-group, SIGKILL));
    ::_exit(128 + sig);
}

enum class BackendEnd : std::uint8_t { Exited, TimedOut, NotRun };

struct BackendRun {
    BackendEnd end = BackendEnd::NotRun;
    int exit_code = -1;       // meaningful when end == Exited
    std::string diagnostics;  // everything the backend wrote to stderr
};

// Mark @p fd close-on-exec and non-blocking: the backend must not inherit purrc's end of a
// pipe (it would never see end-of-input on its own stdin), and purrc must never block on one.
void keep_private(int fd) {
    static_cast<void>(::fcntl(fd, F_SETFD, FD_CLOEXEC));
    static_cast<void>(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK));
}

// Run @p args with @p input on its stdin, capture its stderr, and give it @p timeout_ms.
//
// The backend can never be left behind:
//   - it leads its own process group, and every way of stopping it signals that GROUP — a
//     compiler driver forks the real compiler, and killing only the driver would orphan it;
//   - if the deadline passes, purrc kills the group;
//   - if purrc is told to stop (SIGTERM/SIGINT/SIGHUP), its handler kills the group first;
//   - if purrc is killed outright, Linux ends the backend for it (PR_SET_PDEATHSIG).
BackendRun run_supervised(const std::vector<std::string>& args, const std::string& input, int timeout_ms) {
    BackendRun result;
    std::array<int, 2> to_backend{};    // purrc writes the translation unit
    std::array<int, 2> from_backend{};  // purrc reads the diagnostics
    if (::pipe(to_backend.data()) != 0) return result;
    if (::pipe(from_backend.data()) != 0) {
        static_cast<void>(::close(to_backend[0]));
        static_cast<void>(::close(to_backend[1]));
        return result;
    }

    struct sigaction stop{};
    stop.sa_handler = end_backend_and_exit;
    // sigemptyset is written without `::` on purpose, here and below: Apple's libc defines it as a
    // macro, and `::` in front of a macro's expansion does not compile there.
    static_cast<void>(sigemptyset(&stop.sa_mask));
    for (const int sig : {SIGTERM, SIGINT, SIGHUP}) static_cast<void>(::sigaction(sig, &stop, nullptr));
    // A backend that exits early closes its stdin; writing the rest must fail, not kill purrc.
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast): SIG_IGN is the platform's macro
    static_cast<void>(sigemptyset(&ignore.sa_mask));
    static_cast<void>(::sigaction(SIGPIPE, &ignore, nullptr));

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));  // NOLINT(cppcoreguidelines-pro-type-const-cast): execvp takes char* const[] and never writes through it
    argv.push_back(nullptr);

    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        for (const int fd : {to_backend[0], to_backend[1], from_backend[0], from_backend[1]}) static_cast<void>(::close(fd));
        return result;
    }
    if (pid == 0) {
        static_cast<void>(::setpgid(0, 0));  // its own group: one signal reaches it and its children
#if defined(__linux__)
        static_cast<void>(::prctl(PR_SET_PDEATHSIG, SIGKILL));
        if (::getppid() != parent) ::_exit(127);  // purrc died before the request took effect
#else
        static_cast<void>(parent);
#endif
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;  // NOLINT(cppcoreguidelines-pro-type-cstyle-cast): SIG_DFL is the platform's macro
        static_cast<void>(sigemptyset(&dfl.sa_mask));
        static_cast<void>(::sigaction(SIGPIPE, &dfl, nullptr));  // an ignored signal stays ignored across exec
        const int null = ::open("/dev/null", O_WRONLY);  // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX open
        if (::dup2(to_backend[0], STDIN_FILENO) < 0 || ::dup2(null, STDOUT_FILENO) < 0 ||
            ::dup2(from_backend[1], STDERR_FILENO) < 0) {
            ::_exit(127);
        }
        for (const int fd : {to_backend[0], to_backend[1], from_backend[0], from_backend[1], null}) static_cast<void>(::close(fd));
        // The reports are matched as text: pin the messages to English with ASCII quotes.
        static_cast<void>(::setenv("LC_ALL", "C", 1));  // NOLINT(concurrency-mt-unsafe): the forked child is single-threaded
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }

    static_cast<void>(::setpgid(pid, pid));  // also from this side, so the group exists before any signal
    g_backend_group = pid;
    static_cast<void>(::close(to_backend[0]));
    static_cast<void>(::close(from_backend[1]));
    keep_private(to_backend[1]);
    keep_private(from_backend[0]);

    constexpr std::size_t kMaxDiagnostics = 64U << 20U;  // a runaway backend cannot exhaust memory
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::size_t written = 0;
    int in_fd = to_backend[1];  // -1 once the whole unit is written and the pipe closed
    bool reading = true;
    bool timed_out = false;
    std::array<char, 65536> chunk{};
    while (reading) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            timed_out = true;
            break;
        }
        std::array<pollfd, 2> fds{{{from_backend[0], POLLIN, 0}, {in_fd, POLLOUT, 0}}};
        if (::poll(fds.data(), in_fd >= 0 ? 2 : 1, static_cast<int>(left)) < 0 && errno != EINTR) break;
        if (in_fd >= 0 && (fds[1].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            const ssize_t n = ::write(in_fd, input.data() + written, input.size() - written);
            if (n > 0) written += static_cast<std::size_t>(n);
            // Done, or the backend stopped reading: either way it now sees end-of-input.
            if (written == input.size() || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                static_cast<void>(::close(in_fd));
                in_fd = -1;
            }
        }
        if ((fds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
            const ssize_t n = ::read(from_backend[0], chunk.data(), chunk.size());
            if (n > 0 && result.diagnostics.size() < kMaxDiagnostics) {
                result.diagnostics.append(chunk.data(), static_cast<std::size_t>(n));
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                reading = false;  // the backend closed stderr: it is finishing
            }
        }
    }
    if (in_fd >= 0) static_cast<void>(::close(in_fd));
    static_cast<void>(::close(from_backend[0]));

    // Reap it — within the same deadline, in case it closed stderr yet lingers.
    int status = 0;
    pid_t reaped = 0;
    while (!timed_out && (reaped = ::waitpid(pid, &status, WNOHANG)) == 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
        } else {
            static_cast<void>(::poll(nullptr, 0, 5));
        }
    }
    if (timed_out) {
        static_cast<void>(::kill(-pid, SIGKILL));
        static_cast<void>(::waitpid(pid, &status, 0));
        result.end = BackendEnd::TimedOut;
    } else if (reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) != 127) {
        result.end = BackendEnd::Exited;  // 127 is "could not exec" (above, and the shell's convention)
        result.exit_code = WEXITSTATUS(status);
    }
    g_backend_group = 0;
    return result;
}

// ---- the precompiled prelude (`--types --prelude-cache <dir>`) -----------------------------
//
// Most of a types run is the backend re-reading the same headers — the stdlib prelude and the
// modules the program imports (84–97% of the run, measured). With a cache directory, that
// `#include` block is precompiled once and later runs start from it.
//
// An ENTRY is a directory named by a hash of everything that decides what the block means: the
// backend binary, every flag, the working directory, and the block itself. It holds the
// precompiled header and a MANIFEST of every file the backend read to build it, with its size
// and modification time. The manifest is checked before every use: GCC will use a precompiled
// header whose sources have since changed without a word, and would report the old types.
//
// An entry is built in a `tmp-<pid>-…` directory and RENAMED into place, so no run ever sees
// a half-built one. An interrupted build leaves only that temporary directory, which the next
// run removes once its process is gone. The kMaxPreludes most recently used entries are kept.
namespace fs = std::filesystem;

constexpr std::size_t kMaxPreludes = 4;
#if defined(__clang__)
constexpr const char* kPreludeFile = "prelude.pch";
#else
constexpr const char* kPreludeFile = "prelude.hpp.gch";  // GCC finds it beside prelude.hpp
#endif

// The unit's leading `#include` lines — what a precompiled prelude stands in for. It ends at
// the first line that is not an include, a comment or blank.
std::string include_block(const std::string& unit) {
    std::string block;
    const std::string_view text = unit;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view line = text.substr(at, end - at);
        if (line.starts_with("#include")) {
            block.append(line);
            block += '\n';
        } else if (!line.empty() && !line.starts_with("//")) {
            break;
        }
        at = end + 1;
    }
    return block;
}

// One manifest line: a file, and what it looked like. Empty if the file cannot be read.
std::string file_stamp(const fs::path& file) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) return {};
    const fs::file_time_type time = fs::last_write_time(file, ec);
    if (ec) return {};
    // The tick count goes through a fixed 64-bit type: libc++ counts a file's time in a 128-bit
    // integer, which std::to_string does not take. A stamp only has to change when the file does.
    const auto ticks = static_cast<std::int64_t>(time.time_since_epoch().count());
    return std::to_string(size) + " " + std::to_string(ticks) + " " + file.string();
}

// Whether every file @p manifest lists still looks as it did when the prelude was built.
bool manifest_current(const fs::path& manifest) {
    std::ifstream in(manifest);
    std::size_t files = 0;
    for (std::string line; std::getline(in, line); ++files) {
        const std::size_t size_end = line.find(' ');
        const std::size_t time_end = size_end == std::string::npos ? size_end : line.find(' ', size_end + 1);
        if (time_end == std::string::npos || file_stamp(line.substr(time_end + 1)) != line) return false;
    }
    return files != 0;  // a missing or empty manifest vouches for nothing
}

// The prerequisites in a Make dependency file (what `-MD -MF` writes): everything after the
// rule's colon, split on whitespace, honouring `\<newline>` continuations and escaped spaces.
std::vector<std::string> make_prerequisites(const std::string& text) {
    std::vector<std::string> out;
    std::string word;
    const auto flush = [&] {
        if (!word.empty()) out.push_back(word);
        word.clear();
    };
    std::size_t i = text.find(':');
    for (i = i == std::string::npos ? text.size() : i + 1; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (c == '\\' && next == '\n') {
            flush();
            ++i;
        } else if (c == '\\' && (next == ' ' || next == '#' || next == '\\')) {
            word += next;
            ++i;
        } else if (c == '$' && next == '$') {
            word += '$';
            ++i;
        } else if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            flush();
        } else {
            word += c;
        }
    }
    flush();
    return out;
}

// Build the prelude for @p block as entry @p entry of @p cache. @p common is the backend
// command a check uses, without its input. False if the backend failed or ran out of time —
// the caller then runs without a prelude, exactly as with no cache.
bool build_prelude(const fs::path& cache, const fs::path& entry, const std::vector<std::string>& common,
                   const std::string& block, int timeout_ms) {
    std::error_code ec;
    const fs::path tmp = cache / ("tmp-" + std::to_string(::getpid()) + "-" + entry.filename().string());
    fs::remove_all(tmp, ec);
    if (!fs::create_directories(tmp, ec)) return false;
    const fs::path header = tmp / "prelude.hpp";
    const fs::path deps = tmp / "deps.d";
    std::vector<std::string> args = common;
    args.emplace_back("-x");
    args.emplace_back("c++-header");
#if defined(__clang__)
    // From stdin: clang records where a precompiled header's main file was and refuses the
    // header once that file has moved — and this directory is about to be renamed.
    args.emplace_back("-");
    const std::string& input = block;
#else
    // GCC cannot precompile from stdin, and does not mind the file moving afterwards.
    args.push_back(header.string());
    const std::string input;
#endif
    args.emplace_back("-o");
    args.push_back((tmp / kPreludeFile).string());
    args.emplace_back("-MD");
    args.emplace_back("-MF");
    args.push_back(deps.string());

    bool ok = write_file(header.string(), block);  // GCC includes it by name; harmless to clang
    if (ok) {
        const BackendRun run = run_supervised(args, input, timeout_ms);
        ok = run.end == BackendEnd::Exited && run.exit_code == 0 && fs::exists(tmp / kPreludeFile, ec);
    }
    if (ok) {
        std::string manifest;
        for (const std::string& dep : make_prerequisites(read_binary(deps.string()))) {
            const fs::path file = fs::absolute(dep, ec);
            if (file == header) continue;  // the block itself is already in the entry's name
            const std::string stamp = file_stamp(file);
            ok = ok && !stamp.empty();
            manifest += stamp + "\n";
        }
        ok = ok && !manifest.empty() && write_file((tmp / "manifest").string(), manifest);
    }
    if (ok) {
        fs::remove(deps, ec);
        fs::remove_all(entry, ec);   // an out-of-date entry of the same name
        fs::rename(tmp, entry, ec);  // the entry appears whole, or not at all
        ok = !ec;
    }
    if (!ok) fs::remove_all(tmp, ec);
    return ok;
}

// Remove what dead runs left in @p cache, and all but the most recently used entries.
void tidy_prelude_cache(const fs::path& cache) {
    std::error_code ec;
    std::vector<fs::path> abandoned;
    std::vector<std::pair<fs::file_time_type, fs::path>> entries;
    for (const fs::directory_entry& e : fs::directory_iterator(cache, ec)) {
        const std::string name = e.path().filename().string();
        if (name.starts_with("tmp-")) {
            // `tmp-<pid>-<key>`: a build in progress — or the remains of one whose process died.
            const long owner = std::strtol(name.c_str() + 4, nullptr, 10);
            if (owner > 0 && ::kill(static_cast<pid_t>(owner), 0) != 0 && errno == ESRCH) abandoned.push_back(e.path());
        } else if (name.size() == 32 && name.find_first_not_of("0123456789abcdef") == std::string::npos) {
            entries.emplace_back(fs::last_write_time(e.path(), ec), e.path());
        }
    }
    for (const fs::path& dir : abandoned) fs::remove_all(dir, ec);
    if (entries.size() <= kMaxPreludes) return;
    std::ranges::sort(entries);  // least recently used first
    for (std::size_t i = 0; i + kMaxPreludes < entries.size(); ++i) fs::remove_all(entries[i].second, ec);
}

// The flags that make the backend start from a precompiled copy of @p unit's include block,
// building or refreshing its cache entry first. Empty when there is nothing to precompile or
// the prelude could not be built — the run then reads the headers itself. @p entry_out
// receives the entry's path, by which the caller recognises a backend that could not use it.
std::vector<std::string> prelude_flags(const std::string& cache_dir, const std::vector<std::string>& common,
                                       const std::string& unit, int timeout_ms, std::string& entry_out) {
    const std::string block = include_block(unit);
    std::error_code ec;
    const fs::path cache = fs::absolute(cache_dir, ec);
    fs::create_directories(cache, ec);
    if (block.empty() || !fs::is_directory(cache, ec)) return {};

    // Everything that decides what the block means. The backend binary is identified by its
    // size and time, so a compiler upgrade starts afresh; the working directory is there
    // because a relative -I names a different directory from somewhere else.
    std::string identity = file_stamp(common.front()) + "\n" + fs::current_path(ec).string();
    for (const std::string& a : common) identity += '\n' + a;
    const fs::path entry = cache / cheatah::hashlib::sha512(identity + "\n" + block).substr(0, 32);

    const bool usable = fs::exists(entry / kPreludeFile, ec) && manifest_current(entry / "manifest");
    if (!usable && !build_prelude(cache, entry, common, block, timeout_ms)) {
        tidy_prelude_cache(cache);
        return {};
    }
    fs::last_write_time(entry, fs::file_time_type::clock::now(), ec);  // it is now the most recently used
    tidy_prelude_cache(cache);
    entry_out = entry.string();
#if defined(__clang__)
    return {"-include-pch", (entry / kPreludeFile).string()};
#else
    return {"-include", (entry / "prelude.hpp").string()};
#endif
}

#endif  // !_WIN32

// `--types`: print, as JSON on stdout, the C++ type of every variable @p source declares.
// Returns 0 whenever the backend answered — even if the program has C++ errors (a variable
// whose declaration does not compile simply has no type; `--check` is what reports errors).
// 1 = no answer is possible (the .purr does not parse, an import does not resolve).
// 3 = the backend could not be run, or did not answer within @p timeout_seconds.
// @p prelude_cache, when not empty, is a directory in which the program's include block is
// kept precompiled (see above); it changes how long a run takes and nothing else.
int run_types(const std::string& input, const std::string& source, int timeout_seconds,
              const std::string& prelude_cache) {
#if defined(_WIN32)
    static_cast<void>(input);
    static_cast<void>(source);
    static_cast<void>(timeout_seconds);
    static_cast<void>(prelude_cache);
    std::cerr << "purrc: --types is not supported on this platform\n";
    return 3;
#else
    const ParseResult pr = parse_source(source);
    if (!pr.ok()) {
        for (const Diagnostic& d : pr.diagnostics)
            std::cerr << input << ":" << d.pos.line << ":" << d.pos.column << ": error: "
                      << d.message << "\n";
        return 1;
    }
    VariableTable table = collect_variables(pr.program);
    const CodegenResult cg = codegen_types(pr.program, table);
    if (!cg.ok()) {
        for (const std::string& d : cg.diagnostics) std::cerr << "purrc: " << d << "\n";
        return 1;
    }
    const std::vector<std::string> mods = all_modules(cg.modules);
    if (!all_modules_resolved(mods, input)) return 1;

    // The same backend and flags as a real build, so the types are the ones the build gets —
    // minus `-shared` (nothing is linked) and `-w` (the reports ARE warnings).
    // `common` is the command without its input; the prelude is precompiled with exactly it.
    std::vector<std::string> common = {CHEATAH_CXX};
    for (const std::string& f : split_flags(CHEATAH_CXXFLAGS))
        if (f != "-shared" && f != "-w") common.push_back(f);
    // Keep every report coming past the program's own errors, and keep the output small: one
    // line per report, no source excerpt, no instantiation trail.
#if defined(__clang__)
    common.emplace_back("-ferror-limit=0");
    common.emplace_back("-fno-caret-diagnostics");
#else
    common.emplace_back("-fmax-errors=0");
    common.emplace_back("-fno-diagnostics-show-caret");
#endif
    common.emplace_back("-ftemplate-backtrace-limit=1");
    for (const std::string& m : mods) common.push_back(std::string("-I") + resolve_module(m).include_dir);
    for (const std::string& f : build_inputs().cxx_flags)
        if (f != "-w") common.push_back(f);
    // The unit arrives on stdin, so `#include "x"` would resolve against purrc's directory;
    // point it at the source's, where `--check` puts its unit.
    common.emplace_back("-iquote");
    common.push_back(dir_name(input));

    const int timeout_ms = timeout_seconds * 1000;
    std::string prelude_entry;
    std::vector<std::string> prelude;
    if (!prelude_cache.empty()) prelude = prelude_flags(prelude_cache, common, cg.source, timeout_ms, prelude_entry);
    const auto ask = [&](bool from_prelude) {
        std::vector<std::string> args = common;
        args.emplace_back("-fsyntax-only");
        if (from_prelude) args.insert(args.end(), prelude.begin(), prelude.end());
        args.emplace_back("-x");
        args.emplace_back("c++");
        args.emplace_back("-");
        return run_supervised(args, cg.source, timeout_ms);
    };
    BackendRun run = ask(!prelude.empty());
    // A backend that cannot use the entry says so and names it: another process replaced it
    // mid-run, or this backend does not accept it. The types are what matters — ask again
    // without it. Nothing else in the diagnostics can mention the cache: the unit never does.
    if (!prelude.empty() && run.end == BackendEnd::Exited && run.diagnostics.find(prelude_entry) != std::string::npos) {
        run = ask(false);
    }
    if (run.end == BackendEnd::TimedOut) {
        std::cerr << "purrc: the C++ backend did not answer within " << timeout_seconds << " s; stopped it\n";
        return 3;
    }
    if (run.end == BackendEnd::NotRun) {
        std::cerr << "purrc: could not run the C++ backend '" << CHEATAH_CXX << "'\n";
        return 3;
    }
    absorb_reports(table, run.diagnostics);
    std::cout << to_json(table);
    return 0;
#endif
}

void print_usage(std::ostream& os) {
    os << "usage: purrc <input.purr> [-o <output>]\n"
          "         [--checksum]               write <output>.sha512 (corruption check)\n"
          "         [--sign <keyfile>]         Ed25519-sign the module (code-signing key)\n"
          "         [--runtime]                write <output>.rt (build C-runtime manifest)\n"
          "         [--sign-runtime <keyfile>] sign <output>.rt (a SEPARATE runtime key)\n"
          "         [--validate-cpp]           validate the generated C++ before compiling\n"
          "         [--import-root <dir>]      resolve `import`s from <dir> too (repeatable;\n"
          "                                    a package manager passes one per dependency)\n"
          "         [--link <archive|-lflag>]  extra input for the final link (repeatable; the\n"
          "                                    build supplies a dependency's compiled archive)\n"
          "         [--cxxflag <flag>]         extra C++ COMPILE flag, forwarded verbatim to the\n"
          "                                    backend (repeatable; e.g. -fblocks, -DFOO, -I<dir>).\n"
          "                                    Also read from CHEATAH_CXXFLAGS_EXTRA (biome sets it)\n"
          "         [--base-header <f>]        fold a hand-written C++ header into this module,\n"
          "                                    inside namespace cheatah::<m>, before the transpiled\n"
          "                                    body — so the .purr calls it by bare name. Output\n"
          "                                    becomes <m>.gen.hpp. Auto-set from a same-stem sibling\n"
          "         [--base-source <f>]        likewise fold a C++ source (program / non-transparent)\n"
          "         [--no-adjacent]            do NOT auto-detect a same-stem sibling .hpp/.cpp\n"
          "                                    (debug: compile the .purr alone; never breaks a build)\n"
          "         [--no-remove-variables]    keep unused locals (skip dead-variable removal)\n"
          "         [--no-optimize-cpp]        disable ALL generated-C++ optimizations\n"
          "         [--no-crypto-selftest]     trust SIMD crypto from CPUID, skip the runtime\n"
          "                                    hardware-crypto power-on self-test (on by default)\n"
          "       purrc --emit-library <input.purr> [-o <m>.hpp] [--transparent] [--sign <key>]\n"
          "         [--split]                  transpile to a portable <m>.hpp + <m>.cpp pair (no\n"
          "                                    C++ compile); the host build compiles the .cpp itself\n"
          "         [--reexport <ns>]          also expose the module as <ns>::<m> (namespace alias)\n"
          "                                    emit an importable cheatah library module\n"
          "                                    (signed header; opaque by default — hides the\n"
          "                                    source in libcheatah_<m>.a; --transparent\n"
          "                                    inlines the C++ source into the header)\n"
          "       purrc --check <input.purr>   syntax/type-check only; report errors against\n"
          "                                    the .purr source (used by the editor) — no output\n"
          "       purrc --types <input.purr>   print each variable's C++ type as JSON, as the C++\n"
          "                                    backend deduced it (used by the editor) — no files\n"
          "         [--stdin]                  read the source text from standard input; the path\n"
          "                                    still names it, so imports resolve beside it\n"
          "         [--timeout <seconds>]      stop the C++ backend after this long (default 30)\n"
          "         [--prelude-cache <dir>]    keep the program's #include block precompiled in\n"
          "                                    <dir>, so later runs skip re-reading the headers\n"
          "       purrc --keygen <prefix>      generate an Ed25519 keypair\n"
          "       purrc --version | --help\n"
          "\n"
          "Compiles a .purr program to a loadable module the cheatah runtime runs.\n";
}

} // namespace

int main(int argc, char** argv) {
    load_env_cxx_flags();  // CHEATAH_CXXFLAGS_EXTRA (build/biome-wide passthrough); --cxxflag adds more
    std::string input;
    std::string output;
    std::string sign_key;          // --sign <keyfile>: Ed25519-sign the built module (code key)
    std::string sign_runtime_key;  // --sign-runtime <keyfile>: sign the build-runtime manifest
    std::string keygen_prefix;     // --keygen <prefix>: just generate a keypair and exit
    bool want_checksum = false;    // --checksum: emit the <output>.sha512 sidecar
    bool want_runtime = false;     // --runtime: emit the <output>.rt build-runtime manifest
    bool emit_lib = false;         // --emit-library: emit an importable cheatah library module
    bool transparent = false;      // --transparent: inline the C++ source into the header (stdlib)
    bool split = false;            // --split: transpile to a portable <m>.hpp + <m>.cpp pair (decls
                                   // + templates in the header, out-of-line defs in the source) and
                                   // STOP — no C++ compile/archive. The host build compiles the .cpp
                                   // with ANY C++ compiler + its own flags. No purr_main/runtime.
    std::string reexport_ns;       // --reexport <ns>: also expose the module under <ns>::<m> (a
                                   // namespace alias appended to the header), so a host project writes
                                   // <ns>::<m>::… instead of ::cheatah::<m>::… — no hand-written shim.
    std::string base_header;       // --base-header <f>: fold a hand-written C++ header into the module
    std::string base_source;       // --base-source <f>: fold a hand-written C++ source into the module
    bool no_adjacent = false;      // --no-adjacent: do not auto-detect same-stem sibling .hpp/.cpp
    bool want_check = false;       // --check: syntax-only, #line-mapped diagnostics (editor)
    bool want_types = false;       // --types: each variable's C++ type, as JSON on stdout (editor)
    bool from_stdin = false;       // --stdin: (with --types) the source text is on standard input
    int types_timeout = 30;        // --timeout <seconds>: (with --types) the backend's time limit
    bool bad_timeout = false;      // --timeout was given something that is not a positive number
    std::string prelude_cache;     // --prelude-cache <dir>: (with --types) precompiled include blocks
    bool want_validate_cpp = false;// --validate-cpp: validate the generated C++ before compiling
    bool no_remove_vars = false;   // --no-remove-variables: keep unused locals (opt out of DCE)
    bool no_crypto_selftest = false;  // --no-crypto-selftest: skip the runtime hardware-crypto
                                      // power-on self-test (trust CPUID). The self-test is ON by
                                      // default so a program never runs an unverified SIMD crypto
                                      // path on the machine it was built for.
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--version" || a == "-v") {
            std::cout << "cheatah purrc " << version() << "\n";
            return 0;
        }
        if (a == "--help" || a == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (a == "-o" && i + 1 < argc) {
            output = argv[++i];
        } else if (a == "--sign" && i + 1 < argc) {
            sign_key = argv[++i];
        } else if (a == "--sign-runtime" && i + 1 < argc) {
            sign_runtime_key = argv[++i];
        } else if (a == "--keygen" && i + 1 < argc) {
            keygen_prefix = argv[++i];
        } else if (a == "--checksum") {
            want_checksum = true;
        } else if (a == "--runtime") {
            want_runtime = true;
        } else if (a == "--emit-library") {
            emit_lib = true;
        } else if (a == "--transparent") {
            transparent = true;
        } else if (a == "--split") {
            split = true;
        } else if (a == "--reexport" && i + 1 < argc) {
            reexport_ns = argv[++i];
        } else if (a == "--base-header" && i + 1 < argc) {
            // A hand-written C++ header folded into this module's generated output, inside
            // `namespace cheatah::<module>`, before the transpiled body — so the .purr and the C++
            // are one module. Implicitly set from a same-stem sibling unless --no-adjacent.
            base_header = argv[++i];
        } else if (a == "--base-source" && i + 1 < argc) {
            // Like --base-header, but folded into the generated .gen.cpp (program mode / non-transparent).
            base_source = argv[++i];
        } else if (a == "--no-adjacent") {
            // Turn OFF the implicit magic: do not auto-detect same-stem sibling .hpp/.cpp. Explicit
            // --base-header/--base-source still apply. The debug lever and the never-break-a-build pin.
            no_adjacent = true;
        } else if (a == "--check") {
            want_check = true;
        } else if (a == "--types") {
            want_types = true;
        } else if (a == "--stdin") {
            from_stdin = true;
        } else if (a == "--timeout" && i + 1 < argc) {
            // Whole seconds, 1 s to 1 h: an editor's bound on one request, not a build setting.
            const std::string value = argv[++i];
            bad_timeout = value.empty() || value.size() > 4 ||
                          value.find_first_not_of("0123456789") != std::string::npos;
            if (!bad_timeout) types_timeout = std::stoi(value);
            bad_timeout = bad_timeout || types_timeout < 1 || types_timeout > 3600;
        } else if (a == "--prelude-cache" && i + 1 < argc) {
            prelude_cache = argv[++i];
        } else if (a == "--validate-cpp") {
            want_validate_cpp = true;
        } else if (a == "--import-root" && i + 1 < argc) {
            // A directory to resolve `import`s from (repeatable) — e.g. a package manager
            // points the compiler at each declared dependency. Searched before the env path.
            build_inputs().import_roots.emplace_back(argv[++i]);
        } else if (a == "--link" && i + 1 < argc) {
            // An extra archive (or -l flag) for the final link (repeatable) — the build
            // provides a dependency's compiled definitions; the compiler just resolves headers.
            build_inputs().link_inputs.emplace_back(argv[++i]);
        } else if (a == "--cxxflag" && i + 1 < argc) {
            // An extra C++ COMPILE flag (repeatable) forwarded verbatim to the backend — e.g.
            // `-fblocks`, `-DCHEATAH_GPU_BACKEND_METAL`, `-I<sdk>/include`. The build/biome supplies
            // an extension's required compile options this way (also CHEATAH_CXXFLAGS_EXTRA).
            build_inputs().cxx_flags.emplace_back(argv[++i]);
        } else if (a == "--no-remove-variables" || a == "--no-optimize-cpp") {
            // `--no-optimize-cpp` is the umbrella that disables ALL generated-C++ optimizations.
            // Currently that is just dead-variable removal; future optimization opt-outs are
            // added here too.
            no_remove_vars = true;
        } else if (a == "--no-crypto-selftest") {
            no_crypto_selftest = true;
        } else if (input.empty()) {
            input = a;
        }
    }

    // Key generation is standalone — it builds nothing.
    if (!keygen_prefix.empty()) return keygen(keygen_prefix);

    if (input.empty()) {
        print_usage(std::cerr);
        return 2;
    }
    if (bad_timeout) {
        std::cerr << "purrc: --timeout takes whole seconds, from 1 to 3600\n";
        return 2;
    }
    if (from_stdin && !want_types) {
        std::cerr << "purrc: --stdin only applies to --types\n";
        return 2;
    }
    if (!prelude_cache.empty() && !want_types) {
        std::cerr << "purrc: --prelude-cache only applies to --types\n";
        return 2;
    }

    // `--types --stdin` is how an editor sends an unsaved buffer: the text arrives on stdin and
    // the path only names the document (so its imports resolve beside it); it need not exist.
    std::stringstream buf;
    if (from_stdin) {
        buf << std::cin.rdbuf();
    } else {
        std::ifstream in(input);
        if (!in) {
            std::cerr << "purrc: cannot open '" << input << "'\n";
            return 1;
        }
        buf << in.rdbuf();
    }
    const std::string source = buf.str();

    // Resolve `import`s relative to the file being compiled FIRST (Python-style: a module
    // next to the source, or in a subfolder, just works). Declared --import-root dirs follow.
    std::vector<std::string>& import_roots = build_inputs().import_roots;
    import_roots.insert(import_roots.begin(), dir_name(input));

    // The magic: a same-stem sibling foo.hpp/foo.cpp beside foo.purr is folded into this module,
    // AS IF it were written inside foo.purr. It is literally the explicit --base-header/--base-source
    // flags, auto-set. --no-adjacent turns it off (debugging, and the never-break-a-build pin); a
    // sibling that is itself a purrc-generated file is skipped, so a previous output is never
    // re-folded into itself.
    if (!no_adjacent) {
        std::string stem = input;
        const std::string ext = ".purr";
        if (stem.size() >= ext.size() && stem.compare(stem.size() - ext.size(), ext.size(), ext) == 0)
            stem.erase(stem.size() - ext.size());
        const std::string sib_h = stem + ".hpp", sib_c = stem + ".cpp";
        if (base_header.empty() && file_exists(sib_h) && !is_generated_file(sib_h)) base_header = sib_h;
        if (base_source.empty() && file_exists(sib_c) && !is_generated_file(sib_c)) base_source = sib_c;
    }

    // Syntax-only check (the editor's error provider): no module is produced.
    if (want_check) return run_check(input, source, /*remove_unused=*/!no_remove_vars);

    // The editor's type provider: every variable's C++ type, as JSON. Nothing is produced.
    if (want_types) return run_types(input, source, types_timeout, prelude_cache);

    // Library mode emits an importable cheatah module (signed header [+ opaque archive]),
    // not a runnable program — it computes its own default output, so dispatch before the
    // program `.so` defaulting below.
    if (emit_lib)
        return emit_library(input, source, output, transparent, sign_key, !no_remove_vars, split,
                            reexport_ns, base_header, base_source);

    if (output.empty()) {
        output = default_output(input);
    }
    // Program mode folds a base HEADER the same way (hoist + file-scope body), plus a base SOURCE.
    // A base header here is a naked fragment spliced at file scope, exactly like a top-level cpp{}.
    BaseFold prog_base;
    if (!base_header.empty()) {
        const BaseFold h = fold_base(read_binary(base_header));
        prog_base.hoist += h.hoist;
        prog_base.body += h.body;
    }
    if (!base_source.empty()) {
        const BaseFold c = fold_base(read_binary(base_source));
        prog_base.hoist += c.hoist;
        prog_base.body += c.body;
    }

    const ParseResult pr = parse_source(source);
    if (!pr.ok()) {
        for (const Diagnostic& d : pr.diagnostics) {
            std::cerr << input << ":" << d.pos.line << ":" << d.pos.column << ": error: "
                      << d.message << "\n";
        }
        return 1;
    }

    const CodegenResult cg = codegen(pr.program, /*source_file=*/"", /*remove_unused=*/!no_remove_vars,
                                     prog_base.hoist, prog_base.body);
    if (!cg.ok()) {
        for (const std::string& d : cg.diagnostics) {
            std::cerr << "purrc: " << d << "\n";
        }
        return 1;
    }

    // Emit the generated C++ next to the output (kept, so it can be inspected).
    std::string program_source = cg.source;
    rewrite_gen_includes(program_source, cg.modules);  // an imported .gen module: #include its .gen.hpp
    const std::string gen_path = output + ".gen.cpp";
    {
        std::ofstream gen(gen_path);
        if (!gen) {
            std::cerr << "purrc: cannot write '" << gen_path << "'\n";
            return 1;
        }
        gen << program_source;
    }

    // Optional validation of the GENERATED C++ — after codegen, before the backend compiles
    // it. Off unless --validate-cpp is given. The check itself is not implemented yet (the
    // hook is wired); when it is, a failure surfaces as a CppValidationException caught here.
    if (want_validate_cpp) {
        try {
            cheatah::purrc::validate_cpp(cg.source, gen_path);
        } catch (const cheatah::purrc::CppValidationException& e) {
            std::cerr << "purrc: generated C++ failed validation: " << e.what() << "\n";
            return 1;
        }
    }

    // The modules to compile/link: builtins (always available) + the imported ones + their
    // transitive deps, in link order.
    const std::vector<std::string> modules = all_modules(cg.modules);
    if (!all_modules_resolved(modules, input)) return 1;

    // Resolve every module before linking. Hand-written C++ stdlib modules link their baked
    // archive exactly as before; a purrc-emitted cheatah library module (a `.purr` someone
    // already ran through `--emit-library`) is VERIFIED first — its signed header, and the
    // archive when opaque, must be unchanged — so a tampered binary dependency fails the
    // build closed. The checksum is always enforced; $CHEATAH_TRUST adds Ed25519 signatures.
    const std::vector<std::string> trusted = load_trust();
    std::vector<ResolvedModule> resolved;
    resolved.reserve(modules.size());
    for (const std::string& m : modules) {
        ResolvedModule rm = resolve_module(m);
        if (rm.cheatah_lib) {
            std::string err = verify_artifact(rm.header, trusted);
            if (err.empty() && !rm.archive.empty()) err = verify_artifact(rm.archive, trusted);
            if (!err.empty()) {
                std::cerr << "purrc: refusing to import '" << m << "': " << err << "\n";
                return 1;
            }
            std::cerr << "purrc: verified cheatah module '" << m << "' (" << rm.header << ")\n";
        }
        resolved.push_back(std::move(rm));
    }

    // Build the C++ backend argv as a LIST and exec it directly — NO shell — so file
    // paths can never be interpreted as shell metacharacters (no command injection).
    // The compile+link flags (optimization, the native-arch flag, -shared/-fPIC, the
    // module extension, the vector-math link) are platform-computed in
    // cmake/Portability.cmake and baked in as '|'-joined strings, so this stays
    // platform-clean: Linux/macOS/Windows differ only in what CMake supplied.
    std::vector<std::string> args = {CHEATAH_CXX};
    for (const std::string& f : split_flags(CHEATAH_CXXFLAGS)) args.push_back(f);
    // Opt out of the runtime hardware-crypto power-on self-test (on by default). When set, a
    // capable CPU's SIMD crypto path is trusted from CPUID alone, with no known-answer check.
    if (no_crypto_selftest) args.emplace_back("-DCHEATAH_NO_CRYPTO_SELFTEST");
    for (const ResolvedModule& rm : resolved) {
        args.push_back(std::string("-I") + rm.include_dir);
    }
    // Build/biome-supplied passthrough flags (`--cxxflag` / CHEATAH_CXXFLAGS_EXTRA), before the source.
    for (const std::string& f : build_inputs().cxx_flags) args.push_back(f);
    args.push_back(gen_path);
    // --start-group makes the archives order-INDEPENDENT: the linker re-scans them until no
    // new undefined symbol is resolved. all_modules already emits them dependency-last, so
    // this is a backstop, not the mechanism — but it is a cheap one (a handful of
    // single-member archives) against a failure mode that hides until dlopen. A missing edge
    // in module_deps' table would otherwise ship as `undefined symbol` at RUNTIME.
    // The flags come from the platform seam, never a literal: this file states at the top that
    // it is "platform-clean -- Linux/macOS/Windows differ only in what CMake computed", and a
    // hardcoded GNU option here was the one place that was untrue. It broke every macOS link
    // that resolved an archive-bearing module.
    const bool group = !resolved.empty();
    const std::string group_begin = CHEATAH_GROUP_BEGIN;
    const std::string group_end = CHEATAH_GROUP_END;
    if (group && !group_begin.empty()) args.push_back(group_begin);
    for (const ResolvedModule& rm : resolved) {
        if (!rm.archive.empty()) args.push_back(rm.archive);
    }
    if (group && !group_end.empty()) args.push_back(group_end);
    // Build-supplied link inputs (`--link`): archives/flags for dependencies whose compiled
    // definitions the BUILD provides (e.g. an external project's library for a module it
    // imports by relative path / --import-root, with no co-located archive). After the
    // program object so their members resolve its undefined references.
    for (const std::string& a : build_inputs().link_inputs) args.push_back(a);
    // External libraries a module's header declares (`// cheatah-link:`) — the system
    // dependencies of a native library a module statically bundles. Honoured for ANY resolved
    // module (not just signed cheatah libs), so a relative/--import-root module's native deps
    // (e.g. monitor's -lvulkan) are linked too. After the archives so they resolve those
    // archives' undefined references (link order: users before deps).
    for (const ResolvedModule& rm : resolved) {
        if (!rm.resolved || rm.header.empty()) continue;
        for (const std::string& f : module_link_flags(rm.header)) args.push_back(f);
    }
    // After the module archives so their references resolve: the platform's vector libm
    // (glibc libmvec via -lm on Linux, the Accelerate framework on macOS) carries the
    // SIMD symbols ndarray's ufunc kernels call.
    for (const std::string& f : split_flags(CHEATAH_MATHLINK)) args.push_back(f);
    args.emplace_back("-o");
    args.push_back(output);

    const int rc = run_process(args);
    if (rc != 0) {
        std::cerr << "purrc: C++ backend failed (exit " << rc << ")\n";
        return 1;
    }
    std::cerr << "purrc: " << input << " -> " << output << "\n";

    // Integrity sidecars (after the module exists). The two tiers are independent and use
    // SEPARATE keys: code signing (--sign, the module bytes) and build-runtime signing
    // (--sign-runtime, the arch/glibc/libstdc++ manifest).
    if (!sign_key.empty()) {
        if (const int srv = sign_output(output, sign_key); srv != 0) return srv;
    } else if (want_checksum) {
        if (!write_checksum(output)) {
            std::cerr << "purrc: cannot write '" << output << ".sha512'\n";
            return 1;
        }
        std::cerr << "purrc: wrote " << output << ".sha512\n";
    }
    if (!sign_runtime_key.empty()) {
        if (const int rrv = sign_runtime(output, sign_runtime_key); rrv != 0) return rrv;
    } else if (want_runtime) {
        if (!write_runtime_manifest(output)) {
            std::cerr << "purrc: cannot write '" << output << ".rt'\n";
            return 1;
        }
        std::cerr << "purrc: wrote " << output << ".rt\n";
    }
    return 0;
}
