// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
// `purrc --types`, end to end against the real C++ backend: the JSON an editor receives for a
// program's variables, and what purrc does with the compiler process it starts. No type is
// guessed by purrc, so every expectation here is the backend's own answer.
#include "e2e_harness.hpp"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TYPES_FIXTURE_DIR
#define TYPES_FIXTURE_DIR "."
#endif

namespace {

struct Proc { int code; std::string out; };
Proc run(const std::string& cmd) {
    int code = -1;
    const std::string out = e2e::run_capture(cmd, code);
    return {code, out};
}
const std::string PURRC = PURRC_PATH;

std::string write_purr(const std::string& name, const std::string& src) {
    const std::string path = std::string(PURR_TEST_TMP) + "/" + name + ".purr";
    std::ofstream(path) << src;
    return path;
}

// `purrc --types` on @p src: the JSON on stdout (stderr discarded), with the exit code.
Proc types_of(const std::string& name, const std::string& src, const std::string& extra = "") {
    return run(PURRC + " --types \"" + write_purr(name, src) + "\" " + extra + " 2>/dev/null");
}

// The JSON line describing the variable @p name declared on source line @p line. Every
// variable is one line of the document, so the caller can assert on that line alone.
std::string entry(const std::string& json, const std::string& name, unsigned line) {
    const std::string head = "{\"name\": \"" + name + "\", ";
    const std::string at = "\"line\": " + std::to_string(line) + ", \"col\"";
    std::istringstream lines(json);
    for (std::string l; std::getline(lines, l);) {
        if (l.find(head) != std::string::npos && l.find(at) != std::string::npos) return l;
    }
    return "<no entry for " + name + " on line " + std::to_string(line) + ">\n" + json;
}

bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

}  // namespace

TEST(CliTypes, UsageDocumentsTheMode) {
    const Proc r = run(PURRC + " --help");
    EXPECT_EQ(r.code, 0);
    for (const char* flag : {"--types", "--stdin", "--timeout"}) EXPECT_TRUE(has(r.out, flag)) << flag;
}

TEST(CliTypes, LiteralsReportWhatTheBackendDeduced) {
    const Proc r = types_of("types_literals",
        "let i = 1\n"
        "let f = 2.5\n"
        "let s = \"hi\"\n"
        "let b = true\n"
        "let xs = [1.5, 2.5]\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(r.out, "{\"version\": 1,")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "i", 1), "\"types\": [\"long long\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "f", 2), "\"types\": [\"double\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "s", 3), "\"types\": [\"std::string\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "b", 4), "\"types\": [\"bool\"]")) << r.out;
    // A list literal is CTAD on std::vector. (GCC also spells out the default allocator.)
    EXPECT_TRUE(has(entry(r.out, "xs", 5), "\"types\": [\"std::vector<double")) << r.out;
    // None of these is ever read, and all of them are still reported: types mode keeps a
    // variable an ordinary compile would have removed.
}

TEST(CliTypes, AStdlibCallReportsItsReturnType) {
    const Proc r = types_of("types_stdlib",
        "import math\n"
        "import ndarray\n"
        "let r = math.sqrt(2.0)\n"
        "let a = ndarray.zeros([2])\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "r", 3), "\"types\": [\"double\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "a", 4), "\"types\": [\"cheatah::ndarray::basic_ndarray<double>\"]")) << r.out;
}

TEST(CliTypes, AGenericFunctionReportsOneTypePerDistinctCall) {
    const Proc r = types_of("types_generic",
        "fn twice(v) {\n"
        "    let out = v + v\n"
        "    return out\n"
        "}\n"
        "let a = twice(2)\n"
        "let b = twice(2.5)\n"
        "let c = twice(7)\n");   // a second int call: the same instantiation, so no third type
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "out", 2), "\"types\": [\"long long\", \"double\"], \"assumed\": []")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "v", 1), "\"types\": [\"long long\", \"double\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "a", 5), "\"types\": [\"long long\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "b", 6), "\"types\": [\"double\"]")) << r.out;
}

// The companion to the test above: the same function with no call has no type to report,
// because unannotated parameters make it a template nothing instantiates.
TEST(CliTypes, AnUnannotatedFunctionNothingCallsHasNoType) {
    const Proc r = types_of("types_uncalled",
        "fn never(v) {\n"
        "    let out = v + v\n"
        "    return out\n"
        "}\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "out", 2), "\"types\": [], \"assumed\": []")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "v", 1), "\"types\": [], \"assumed\": []")) << r.out;
}

TEST(CliTypes, AnAnnotatedFunctionNothingCallsIsTypedFromItsAnnotations) {
    const Proc r = types_of("types_assumed",
        "fn area(r: float, n: int) -> float {\n"
        "    let a = r * r * n\n"
        "    return a\n"
        "}\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "r", 1), "\"types\": [], \"assumed\": [\"double\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "n", 1), "\"types\": [], \"assumed\": [\"long long\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "a", 2), "\"types\": [], \"assumed\": [\"double\"]")) << r.out;
}

TEST(CliTypes, AMethodNothingCallsIsTypedFromItsAnnotations) {
    const Proc r = types_of("types_method",
        "struct Acc {\n"
        "    total: float\n"
        "    fn mean(self, n: int) {\n"
        "        let m = self.total / n\n"
        "        return m\n"
        "    }\n"
        "}\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(r.out, "{\"name\": \"Acc.mean\", \"line\": 3, \"end\": 6}")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "n", 3), "\"assumed\": [\"long long\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "m", 4), "\"types\": [], \"assumed\": [\"double\"]")) << r.out;
}

// An annotation does not bind the caller (a parameter lowers to a template parameter), so a
// real call can disagree with it. Both are reported, apart, and a reader shows the call.
TEST(CliTypes, ARealCallIsReportedApartFromTheAnnotation) {
    const Proc r = types_of("types_call_wins",
        "fn area(r: float) -> float {\n"
        "    let a = r * r\n"
        "    return a\n"
        "}\n"
        "let x = area(3)\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "r", 1), "\"types\": [\"long long\"], \"assumed\": [\"double\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "a", 2), "\"types\": [\"long long\"], \"assumed\": [\"double\"]")) << r.out;
}

TEST(CliTypes, LoopVariablesKeepTheirReference) {
    const Proc r = types_of("types_loops",
        "import io\n"
        "struct Student {\n"
        "    name: str\n"
        "}\n"
        "let roster = [Student(\"Ada\"), Student(\"Linus\")]\n"
        "for s in roster {\n"
        "    io.print(s.name)\n"
        "}\n"
        "for i in range(3) {\n"
        "    io.print(i)\n"
        "}\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "roster", 5), "\"types\": [\"std::vector<Student")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "s", 6), "\"kind\": \"for\"")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "s", 6), "\"types\": [\"Student&\"]")) << r.out;   // it aliases the element
    EXPECT_TRUE(has(entry(r.out, "i", 9), "\"types\": [\"long long\"]")) << r.out;
}

// One declaration that does not compile costs only its own type: the answer still comes,
// with everything around it typed. (`--check` is what reports the error itself.)
TEST(CliTypes, ABrokenInitializerCostsOnlyItsOwnType) {
    const Proc r = types_of("types_broken",
        "let good = 1\n"
        "let bad = no_such_function(3)\n"
        "let after = 2.5\n");
    ASSERT_EQ(r.code, 0) << r.out;
    EXPECT_TRUE(has(entry(r.out, "good", 1), "\"types\": [\"long long\"]")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "bad", 2), "\"types\": [], \"assumed\": []")) << r.out;
    EXPECT_TRUE(has(entry(r.out, "after", 3), "\"types\": [\"double\"]")) << r.out;
}

TEST(CliTypes, AParseErrorIsNoAnswer) {
    const std::string p = write_purr("types_parse_error", "let = 3\n");
    const Proc out_only = run(PURRC + " --types \"" + p + "\" 2>/dev/null");
    EXPECT_EQ(out_only.code, 1);
    EXPECT_TRUE(out_only.out.empty()) << out_only.out;   // never half a document
    const Proc with_err = run(PURRC + " --types \"" + p + "\" 2>&1");
    EXPECT_TRUE(has(with_err.out, ":1:")) << with_err.out;
    EXPECT_TRUE(has(with_err.out, "error:")) << with_err.out;
}

TEST(CliTypes, AnUnresolvedImportIsNoAnswer) {
    const Proc r = types_of("types_bad_import", "import no_such_module_anywhere\nlet x = 1\n");
    EXPECT_EQ(r.code, 1);
    EXPECT_TRUE(r.out.empty()) << r.out;
}

// --stdin: the text comes from standard input, the path only names the document. The file on
// disk says `1`; stdin says `2.5`; the answer must be stdin's.
TEST(CliTypes, StdinIsTheSourceAndThePathOnlyNamesIt) {
    const std::string on_disk = write_purr("types_stdin", "let a = 1\n");
    const Proc from_file = run(PURRC + " --types \"" + on_disk + "\" 2>/dev/null");
    ASSERT_EQ(from_file.code, 0);
    EXPECT_TRUE(has(entry(from_file.out, "a", 1), "\"types\": [\"long long\"]")) << from_file.out;

    const Proc from_stdin = run("printf 'let a = 2.5\\n' | " + PURRC + " --types \"" + on_disk + "\" --stdin 2>/dev/null");
    ASSERT_EQ(from_stdin.code, 0);
    EXPECT_TRUE(has(entry(from_stdin.out, "a", 1), "\"types\": [\"double\"]")) << from_stdin.out;

    // The same text through either door gives the same document.
    const Proc same = run(PURRC + " --types \"" + on_disk + "\" --stdin 2>/dev/null < \"" + on_disk + "\"");
    EXPECT_EQ(same.out, from_file.out);

    // An unsaved buffer: the path need not exist at all.
    const std::string unsaved = std::string(PURR_TEST_TMP) + "/types_never_written.purr";
    std::filesystem::remove(unsaved);
    const Proc r = run("printf 'let a = 2.5\\n' | " + PURRC + " --types \"" + unsaved + "\" --stdin 2>/dev/null");
    EXPECT_EQ(r.code, 0);
    EXPECT_TRUE(has(entry(r.out, "a", 1), "\"types\": [\"double\"]")) << r.out;
}

// The types run writes nothing: its translation unit goes to the backend through a pipe.
TEST(CliTypes, LeavesNoFileBehind) {
    const std::filesystem::path dir = std::filesystem::path(PURR_TEST_TMP) / "types_clean_dir";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::filesystem::path input = dir / "prog.purr";
    std::ofstream(input) << "import math\nlet r = math.sqrt(2.0)\nlet bad = nope(1)\n";
    for (const std::string& mode : {std::string("--types"), std::string("--types --stdin")}) {
        const Proc r = run("cd \"" + dir.string() + "\" && " + PURRC + " " + mode + " prog.purr 2>/dev/null < prog.purr");
        EXPECT_EQ(r.code, 0) << mode;
        std::vector<std::string> names;
        for (const auto& e : std::filesystem::directory_iterator(dir)) names.push_back(e.path().filename().string());
        EXPECT_EQ(names, std::vector<std::string>{"prog.purr"}) << mode;
    }
    // The companion: `--check` DOES write a transient unit there (and removes it), so this
    // directory listing is able to see a stray file — the assertion above is not vacuous.
    const Proc c = run("cd \"" + dir.string() + "\" && " + PURRC + " --no-remove-variables prog.purr -o prog.so 2>/dev/null");
    EXPECT_NE(c.code, 0);   // `nope` is undeclared
    EXPECT_TRUE(std::filesystem::exists(dir / "prog.so.gen.cpp"));
}

// One program, one golden, shared with the editor's own tests (editors/vscode/test/run.js reads
// the same file): if the compiler's output and the extension's expectations ever drift apart,
// one of the two suites fails. Cut with clang; GCC spells some of these types differently.
TEST(CliTypes, MatchesTheGoldenTheEditorTestsRead) {
#if !defined(__clang__)
    GTEST_SKIP() << "sample.types.json holds clang's spellings; this backend is not clang";
#else
    const std::string dir = TYPES_FIXTURE_DIR;
    const Proc r = run(PURRC + " --types \"" + dir + "/sample.purr\" 2>/dev/null");
    ASSERT_EQ(r.code, 0);
    std::ifstream golden(dir + "/sample.types.json");
    ASSERT_TRUE(golden.good()) << "missing " << dir << "/sample.types.json";
    std::stringstream want;
    want << golden.rdbuf();
    EXPECT_EQ(r.out, want.str());
#endif
}

// ---- what purrc does with the compiler process it starts ---------------------------------
//
// The backend is made to hang deterministically: it is told to `-include` a FIFO that nobody
// writes to, so it blocks opening it. The FIFO's path is in the compiler's command line, which
// is how these tests find the compiler — and how they can tell it is gone.

namespace {

class HungCompiler {
public:
    explicit HungCompiler(const std::string& tag)
        : fifo_(std::string(PURR_TEST_TMP) + "/types_hang_" + tag + ".fifo"),
          // `[t]ypes…` matches the path but not this pattern's own text, so the shell that runs
          // pgrep never finds itself.
          pattern_("[t]ypes_hang_" + tag + "\\.fifo"),
          input_(write_purr("types_hang_" + tag, "let x = 1\n")) {
        std::filesystem::remove(fifo_);
        EXPECT_EQ(::mkfifo(fifo_.c_str(), 0600), 0);
    }
    ~HungCompiler() {
        int rc = 0;
        e2e::run_capture("pkill -9 -f '" + pattern_ + "'", rc);   // never leave one behind on failure
        std::filesystem::remove(fifo_);
    }
    HungCompiler(const HungCompiler&) = delete;
    HungCompiler& operator=(const HungCompiler&) = delete;

    // Start `purrc --types` (output discarded) and return its pid.
    pid_t start(const std::string& timeout_seconds) const {
        const pid_t pid = ::fork();
        if (pid == 0) {
            const int null = ::open("/dev/null", O_RDWR);
            ::dup2(null, 0);
            ::dup2(null, 1);
            ::dup2(null, 2);
            ::execl(PURRC.c_str(), PURRC.c_str(), "--types", input_.c_str(), "--timeout", timeout_seconds.c_str(),
                    "--cxxflag", "-include", "--cxxflag", fifo_.c_str(), static_cast<char*>(nullptr));
            ::_exit(126);
        }
        return pid;
    }

    bool compiler_alive() const {
        int rc = 0;
        e2e::run_capture("pgrep -f '" + pattern_ + "' >/dev/null", rc);
        return rc == 0;
    }

    // Poll until compiler_alive() == @p want or @p ms elapse; true iff it got there.
    bool wait_compiler(bool want, int ms) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (compiler_alive() == want) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        return compiler_alive() == want;
    }

private:
    std::string fifo_;
    std::string pattern_;
    std::string input_;
};

// Wait for @p pid for at most @p ms. Returns its wait status, or -1 if it is still running.
int wait_status(pid_t pid, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) return status;
        if (std::chrono::steady_clock::now() >= deadline) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace

TEST(CliTypes, ATimeoutStopsTheCompilerAndSaysSo) {
    const HungCompiler hung("timeout");
    const auto t0 = std::chrono::steady_clock::now();
    const pid_t purrc = hung.start("1");
    ASSERT_GT(purrc, 0);
    ASSERT_TRUE(hung.wait_compiler(true, 20000)) << "the backend never started, so nothing was tested";

    const int status = wait_status(purrc, 30000);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    ASSERT_NE(status, -1) << "purrc outlived its own --timeout";
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 3);            // "the compiler could not answer in time"
    EXPECT_GE(elapsed.count(), 900);              // it did wait the second it was given
    EXPECT_LT(elapsed.count(), 30000);            // and not the default 30 s plus a compile
    EXPECT_TRUE(hung.wait_compiler(false, 10000)) << "the compiler survived purrc's timeout";
}

TEST(CliTypes, TerminatingPurrcTakesTheCompilerWithIt) {
    const HungCompiler hung("sigterm");
    const pid_t purrc = hung.start("60");
    ASSERT_GT(purrc, 0);
    ASSERT_TRUE(hung.wait_compiler(true, 20000)) << "the backend never started, so nothing was tested";

    ASSERT_EQ(::kill(purrc, SIGTERM), 0);
    const int status = wait_status(purrc, 15000);
    ASSERT_NE(status, -1) << "purrc ignored SIGTERM";
    EXPECT_TRUE(hung.wait_compiler(false, 10000)) << "the compiler was orphaned";
}

#if defined(__linux__)
// SIGKILL cannot be handled, so no handler runs. On Linux the backend asked the kernel to end
// it when its parent dies.
TEST(CliTypes, KillingPurrcOutrightTakesTheCompilerWithItOnLinux) {
    const HungCompiler hung("sigkill");
    const pid_t purrc = hung.start("60");
    ASSERT_GT(purrc, 0);
    ASSERT_TRUE(hung.wait_compiler(true, 20000)) << "the backend never started, so nothing was tested";

    ASSERT_EQ(::kill(purrc, SIGKILL), 0);
    ASSERT_NE(wait_status(purrc, 15000), -1);
    EXPECT_TRUE(hung.wait_compiler(false, 10000)) << "the compiler was orphaned";
}
#endif

// The companion that proves the three tests above can fail: `--check` has no supervision, so
// the same hang and the same SIGTERM leave its compiler running. (`--check` is documented as
// unchanged by the types work; the editor stops it by process group instead.)
TEST(CliTypes, TheHangIsRealWithoutSupervision) {
    const HungCompiler hung("unsupervised");
    const std::string input = write_purr("types_hang_check", "let x = 1\n");
    const pid_t purrc = ::fork();
    ASSERT_GE(purrc, 0);
    if (purrc == 0) {
        const int null = ::open("/dev/null", O_RDWR);
        ::dup2(null, 0);
        ::dup2(null, 1);
        ::dup2(null, 2);
        const std::string fifo = std::string(PURR_TEST_TMP) + "/types_hang_unsupervised.fifo";
        ::execl(PURRC.c_str(), PURRC.c_str(), "--check", input.c_str(), "--cxxflag", "-include", "--cxxflag",
                fifo.c_str(), static_cast<char*>(nullptr));
        ::_exit(126);
    }
    ASSERT_TRUE(hung.wait_compiler(true, 20000));
    ASSERT_EQ(::kill(purrc, SIGTERM), 0);
    ASSERT_NE(wait_status(purrc, 15000), -1);
    EXPECT_TRUE(hung.compiler_alive()) << "an unsupervised compiler died by itself: the hang is not a hang";
    std::filesystem::remove(input + ".check.gen.cpp");   // what the killed --check left behind
}
