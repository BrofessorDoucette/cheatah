// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
// The variable table behind `purrc --types`: which variables a program declares and where each
// is visible (collect_variables), how the backend's probe reports are read back
// (absorb_reports), how a compiler's spelling is normalized, and the JSON an editor receives.
// No C++ compiler runs here — the report tests feed text captured from clang 18 and g++ 13.
#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "codegen.hpp"
#include "parser.hpp"
#include "variables.hpp"

using cheatah::ParseResult;
using cheatah::Variable;
using cheatah::VariableKind;
using cheatah::VariableTable;

namespace {

// Parse @p src, which must be well-formed. The result owns the AST the table's ids point into.
ParseResult parsed(const std::string& src) {
    ParseResult pr = cheatah::parse_source(src);
    EXPECT_TRUE(pr.ok()) << src;
    return pr;
}

// The variable called @p name; with several of that name, the one declared on @p line.
const Variable* find(const VariableTable& t, std::string_view name, unsigned line = 0) {
    for (const Variable& v : t.variables)
        if (v.name == name && (line == 0 || v.pos.line == line)) return &v;
    return nullptr;
}

// A table of @p n anonymous variables, for tests that only care about report ids.
VariableTable table_of_size(std::size_t n) {
    VariableTable t;
    t.variables.resize(n);
    return t;
}

using Types = std::vector<std::string>;

}  // namespace

// ---- collect_variables ------------------------------------------------------------------

TEST(Variables, LetRecordsWhereItsNameIsWritten) {
    const ParseResult pr = parsed("import io\nlet xs = [1, 2, 3]\nio.print(xs)\n");
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_EQ(t.variables.size(), 1U);
    const Variable& xs = t.variables[0];
    EXPECT_EQ(xs.name, "xs");
    EXPECT_EQ(xs.kind, VariableKind::Let);
    EXPECT_EQ(xs.pos.line, 2U);
    EXPECT_EQ(xs.pos.column, 5U);   // l-e-t-space, then the name
    EXPECT_EQ(xs.function, -1);     // top-level code
    EXPECT_FALSE(xs.annotated);
    EXPECT_EQ(xs.scope_end, 4U);    // a top-level name lasts to the end of input
    EXPECT_TRUE(t.functions.empty());
}

TEST(Variables, AnAnnotationIsRecorded) {
    const ParseResult pr = parsed("let d: dict<str, int> = {}\nlet e = 1\n");
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_NE(find(t, "d"), nullptr);
    ASSERT_NE(find(t, "e"), nullptr);
    EXPECT_TRUE(find(t, "d")->annotated);
    EXPECT_FALSE(find(t, "e")->annotated);  // the companion: the flag is not simply always set
}

TEST(Variables, ParametersBelongToTheirFunction) {
    const ParseResult pr = parsed(
        "fn scale(v, k: float) {\n"
        "    let out = v * k\n"
        "    return out\n"
        "}\n");
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_EQ(t.functions.size(), 1U);
    EXPECT_EQ(t.functions[0].name, "scale");
    EXPECT_EQ(t.functions[0].line, 1U);
    EXPECT_EQ(t.functions[0].end, 4U);

    const Variable* v = find(t, "v");
    const Variable* k = find(t, "k");
    const Variable* out = find(t, "out");
    ASSERT_NE(v, nullptr);
    ASSERT_NE(k, nullptr);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(v->kind, VariableKind::Parameter);
    EXPECT_EQ(v->pos.line, 1U);
    EXPECT_EQ(v->pos.column, 10U);
    EXPECT_FALSE(v->annotated);
    EXPECT_EQ(k->pos.column, 13U);
    EXPECT_TRUE(k->annotated);
    EXPECT_EQ(out->kind, VariableKind::Let);
    EXPECT_EQ(out->pos.column, 9U);
    for (const Variable* each : {v, k, out}) {
        EXPECT_EQ(each->function, 0) << each->name;
        EXPECT_EQ(each->scope_end, 4U) << each->name;  // visible to the function's closing brace
    }
}

TEST(Variables, ABlockScopeEndsAtItsOwnClosingBrace) {
    const ParseResult pr = parsed(
        "fn f(n) {\n"            // 1
        "    if n > 0 {\n"       // 2
        "        let a = 1\n"    // 3
        "    } else {\n"         // 4
        "        let b = 2\n"    // 5
        "    }\n"                // 6
        "    while n > 9 {\n"    // 7
        "        let w = 0\n"    // 8
        "    }\n"                // 9
        "    let c = 3\n"        // 10
        "    return c\n"         // 11
        "}\n");                  // 12
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_NE(find(t, "a"), nullptr);
    ASSERT_NE(find(t, "b"), nullptr);
    ASSERT_NE(find(t, "w"), nullptr);
    ASSERT_NE(find(t, "c"), nullptr);
    EXPECT_EQ(find(t, "a")->scope_end, 4U);   // the `then` block, not the whole `if`
    EXPECT_EQ(find(t, "b")->scope_end, 6U);
    EXPECT_EQ(find(t, "w")->scope_end, 9U);
    EXPECT_EQ(find(t, "c")->scope_end, 12U);
}

TEST(Variables, ElifAndMatchArmsScopeSeparately) {
    const ParseResult pr = parsed(
        "fn g(n) {\n"            // 1
        "    if n == 1 {\n"      // 2
        "        let a = 1\n"    // 3
        "    } elif n == 2 {\n"  // 4
        "        let b = 2\n"    // 5
        "    }\n"                // 6
        "    match n {\n"        // 7
        "        case 1 {\n"     // 8
        "            let m = 1\n"// 9
        "        }\n"            // 10
        "        case _ {\n"     // 11
        "            let d = 2\n"// 12
        "        }\n"            // 13
        "    }\n"                // 14
        "    return n\n"         // 15
        "}\n");                  // 16
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_NE(find(t, "a"), nullptr);
    ASSERT_NE(find(t, "b"), nullptr);
    ASSERT_NE(find(t, "m"), nullptr);
    ASSERT_NE(find(t, "d"), nullptr);
    EXPECT_EQ(find(t, "a")->scope_end, 4U);
    EXPECT_EQ(find(t, "b")->scope_end, 6U);
    EXPECT_EQ(find(t, "m")->scope_end, 10U);
    EXPECT_EQ(find(t, "d")->scope_end, 13U);
}

TEST(Variables, LoopWithAndExceptVariables) {
    const ParseResult pr = parsed(
        "import io\n"                            // 1
        "for x in [1, 2] {\n"                    // 2
        "    io.print(x)\n"                      // 3
        "}\n"                                    // 4
        "with io.open(\"f\", \"r\") as fh {\n"   // 5
        "    io.print(fh.read())\n"              // 6
        "}\n"                                    // 7
        "try {\n"                                // 8
        "    io.print(1)\n"                      // 9
        "} except e {\n"                         // 10
        "    io.print(e)\n"                      // 11
        "}\n");                                  // 12
    const VariableTable t = cheatah::collect_variables(pr.program);
    const Variable* x = find(t, "x");
    const Variable* fh = find(t, "fh");
    const Variable* e = find(t, "e");
    ASSERT_NE(x, nullptr);
    ASSERT_NE(fh, nullptr);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(x->kind, VariableKind::For);
    EXPECT_EQ(x->pos.line, 2U);
    EXPECT_EQ(x->pos.column, 5U);
    EXPECT_EQ(x->scope_end, 4U);
    EXPECT_EQ(fh->kind, VariableKind::With);
    EXPECT_EQ(fh->pos.line, 5U);
    EXPECT_EQ(fh->pos.column, 27U);
    EXPECT_EQ(fh->scope_end, 7U);
    EXPECT_EQ(e->kind, VariableKind::Except);
    EXPECT_EQ(e->pos.line, 10U);
    EXPECT_EQ(e->pos.column, 10U);
    EXPECT_EQ(e->scope_end, 12U);
}

TEST(Variables, AWithThatBindsNothingDeclaresNothing) {
    const ParseResult pr = parsed("import io\nwith io.open(\"f\", \"r\") {\n    io.print(1)\n}\n");
    EXPECT_TRUE(cheatah::collect_variables(pr.program).variables.empty());
}

TEST(Variables, MethodsAreNamedByTheirStructAndSelfIsNotAVariable) {
    const ParseResult pr = parsed(
        "struct Acc {\n"                             // 1
        "    total: float\n"                         // 2
        "    fn add(self, v) {\n"                    // 3
        "        self.total = self.total + v\n"      // 4
        "        return self.total\n"                // 5
        "    }\n"                                    // 6
        "}\n");                                      // 7
    const VariableTable t = cheatah::collect_variables(pr.program);
    ASSERT_EQ(t.functions.size(), 1U);
    EXPECT_EQ(t.functions[0].name, "Acc.add");
    EXPECT_EQ(t.functions[0].line, 3U);
    EXPECT_EQ(t.functions[0].end, 6U);
    ASSERT_EQ(t.variables.size(), 1U);  // `v` only
    EXPECT_EQ(t.variables[0].name, "v");
    EXPECT_EQ(t.variables[0].pos.column, 18U);
    EXPECT_EQ(find(t, "self"), nullptr);
}

TEST(Variables, ShadowingKeepsBothDeclarations) {
    const ParseResult pr = parsed(
        "let n = 4\n"            // 1
        "fn f() {\n"             // 2
        "    let n = 1.5\n"      // 3
        "    return n\n"         // 4
        "}\n");                  // 5
    const VariableTable t = cheatah::collect_variables(pr.program);
    const Variable* outer = find(t, "n", 1);
    const Variable* inner = find(t, "n", 3);
    ASSERT_NE(outer, nullptr);
    ASSERT_NE(inner, nullptr);
    EXPECT_EQ(outer->function, -1);
    EXPECT_EQ(inner->function, 0);
    EXPECT_EQ(inner->scope_end, 5U);
}

TEST(Variables, IdsPointBackAtTheDeclaringNodes) {
    const ParseResult pr = parsed(
        "fn f(a) {\n"
        "    for i in range(3) {\n"
        "        let s = a + i\n"
        "    }\n"
        "    return a\n"
        "}\n");
    const VariableTable t = cheatah::collect_variables(pr.program);
    const auto& fn = static_cast<const cheatah::FnDef&>(*pr.program.body[0]);
    const auto& loop = static_cast<const cheatah::For&>(*fn.body[0]);
    const cheatah::Stmt* let = loop.body[0].get();

    const int a = t.id_of(fn.params.data());
    const int i = t.id_of(static_cast<const cheatah::Stmt*>(&loop));
    const int s = t.id_of(let);
    ASSERT_GE(a, 0);
    ASSERT_GE(i, 0);
    ASSERT_GE(s, 0);
    EXPECT_EQ(t.variables[static_cast<std::size_t>(a)].name, "a");
    EXPECT_EQ(t.variables[static_cast<std::size_t>(i)].name, "i");
    EXPECT_EQ(t.variables[static_cast<std::size_t>(s)].name, "s");
    EXPECT_EQ(t.id_of(&fn), -1);  // a function is not a variable
}

// ---- absorb_reports ---------------------------------------------------------------------

// Verbatim clang 18 output for a four-variable unit: a plain report, its note, a report from
// inside a template instantiation, and one from an annotation-driven instantiation.
TEST(VariablesReports, ClangOutputAttachesTypes) {
    VariableTable t = table_of_size(4);
    cheatah::absorb_reports(t,
        "<stdin>:20:34: warning: 'probe<std::vector<long long>, 2>' is deprecated [-Wdeprecated-declarations]\n"
        "<stdin>:7:3: note: 'probe<std::vector<long long>, 2>' has been explicitly marked deprecated here\n"
        "<stdin>:13:34: warning: 'probe<long long, 0>' is deprecated [-Wdeprecated-declarations]\n"
        "<stdin>:21:14: note: in instantiation of function template specialization "
        "'cheatah_program::area<false, long long>' requested here\n"
        "<stdin>:7:3: note: 'probe<long long, 0>' has been explicitly marked deprecated here\n"
        "<stdin>:13:34: warning: 'probe<double, 0, true>' is deprecated [-Wdeprecated-declarations]\n"
        "<stdin>:15:34: warning: 'probe<std::basic_string<char>, 1>' is deprecated [-Wdeprecated-declarations]\n");
    EXPECT_EQ(t.variables[0].types, Types{"long long"});
    EXPECT_EQ(t.variables[0].assumed, Types{"double"});
    EXPECT_EQ(t.variables[1].types, Types{"std::string"});
    EXPECT_EQ(t.variables[2].types, Types{"std::vector<long long>"});
    EXPECT_TRUE(t.variables[3].types.empty());    // never reported: stays unknown
    EXPECT_TRUE(t.variables[3].assumed.empty());
}

// The same program through g++ 13: qualified probe name, `long long int`, an explicit `false`.
TEST(VariablesReports, GccOutputAttachesTheSameTypes) {
    VariableTable t = table_of_size(4);
    cheatah::absorb_reports(t,
        "<stdin>: In function 'void cheatah_program::purr_main()':\n"
        "<stdin>:20:34: warning: 'purr_types_::probe<std::vector<long long int>, 2>' is deprecated "
        "[-Wdeprecated-declarations]\n"
        "<stdin>: In instantiation of 'constexpr double cheatah_program::area(auto:1&&) "
        "[with bool PurrAssumed = false; auto:1 = long long int]':\n"
        "<stdin>:21:18:   required from here\n"
        "<stdin>:13:34: warning: 'purr_types_::probe<long long int, 0, false>' is deprecated "
        "[-Wdeprecated-declarations]\n"
        "<stdin>:13:34: warning: 'purr_types_::probe<double, 0, true>' is deprecated [-Wdeprecated-declarations]\n"
        "<stdin>:15:34: warning: 'purr_types_::probe<std::__cxx11::basic_string<char>, 1>' is deprecated "
        "[-Wdeprecated-declarations]\n");
    EXPECT_EQ(t.variables[0].types, Types{"long long"});
    EXPECT_EQ(t.variables[0].assumed, Types{"double"});
    EXPECT_EQ(t.variables[1].types, Types{"std::string"});
    EXPECT_EQ(t.variables[2].types, Types{"std::vector<long long>"});
}

TEST(VariablesReports, DistinctTypesKeepFirstSeenOrder) {
    VariableTable t = table_of_size(1);
    cheatah::absorb_reports(t,
        "a:1:1: warning: 'probe<double, 0>' is deprecated\n"
        "a:1:1: warning: 'probe<long long, 0>' is deprecated\n"
        "a:1:1: warning: 'probe<double, 0>' is deprecated\n"
        "a:1:1: warning: 'probe<long long &, 0>' is deprecated\n");
    EXPECT_EQ(t.variables[0].types, (Types{"double", "long long", "long long&"}));
}

// Nothing that merely resembles a report may become a type. Each line below differs from a real
// report in exactly one way; ClangOutputAttachesTypes proves the real shape IS accepted.
TEST(VariablesReports, LookalikesAreIgnored) {
    VariableTable t = table_of_size(2);
    cheatah::absorb_reports(t,
        "a:1:1: note: 'probe<int, 0>' has been explicitly marked deprecated here\n"   // a note
        "a:1:1: error: no matching function for call to 'probe<int, 0>'\n"            // not a deprecation
        "a:1:1: warning: 'xprobe<int, 0>' is deprecated\n"                            // another template
        "a:1:1: warning: 'probe_<int, 0>' is deprecated\n"                            // another template
        "a:1:1: warning: 'probe<int, 7>' is deprecated\n"                             // no such variable
        "a:1:1: warning: 'probe<int, -1>' is deprecated\n"                            // not an id
        "a:1:1: warning: 'probe<int, x>' is deprecated\n"                             // not an id
        "a:1:1: warning: 'probe<std::vector<int, 0>' is deprecated\n"                 // unbalanced
        "a:1:1: warning: 'probe<int>' is deprecated\n"                                // no id at all
        "a:1:1: warning: 'probe<, 0>' is deprecated\n");                              // no type
    EXPECT_TRUE(t.variables[0].types.empty());
    EXPECT_TRUE(t.variables[0].assumed.empty());
    EXPECT_TRUE(t.variables[1].types.empty());
}

TEST(VariablesReports, TypesWithCommasParensAndLambdasSurviveWhole) {
    VariableTable t = table_of_size(5);
    cheatah::absorb_reports(t,
        "a:1:1: warning: 'probe<std::unordered_map<std::basic_string<char>, std::vector<double>>, 0>' is deprecated\n"
        "a:1:1: warning: 'probe<void (*)(int, double), 1>' is deprecated\n"
        "a:1:1: warning: 'probe<(lambda at /tmp/a dir/x.purr:14:16), 2>' is deprecated\n"
        "a:1:1: warning: 'purr_types_::probe<cheatah_program::purr_main()::<lambda(auto:17&&)>, 3>' is deprecated\n"
        "a:1:1: warning: 'probe<std::array<std::array<double, 3>, 3> &, 4, true>' is deprecated\n");
    EXPECT_EQ(t.variables[0].types, Types{"std::unordered_map<std::string, std::vector<double>>"});
    EXPECT_EQ(t.variables[1].types, Types{"void (*)(int, double)"});
    EXPECT_EQ(t.variables[2].types, Types{"(lambda at /tmp/a dir/x.purr:14:16)"});
    EXPECT_EQ(t.variables[3].types, Types{"purr_main()::<lambda(auto:17&&)>"});
    EXPECT_EQ(t.variables[4].assumed, Types{"std::array<std::array<double, 3>, 3>&"});
    EXPECT_TRUE(t.variables[4].types.empty());
}

// When a program defines `probe` itself, codegen renames the template and records the new name.
TEST(VariablesReports, TheRecordedProbeNameIsTheOneMatched) {
    VariableTable t = table_of_size(1);
    t.probe = "probe_";
    cheatah::absorb_reports(t, "a:1:1: warning: 'probe<int, 0>' is deprecated\n");
    EXPECT_TRUE(t.variables[0].types.empty());   // the user's own `probe`, not ours
    cheatah::absorb_reports(t, "a:1:1: warning: 'purr_types_::probe_<double, 0>' is deprecated\n");
    EXPECT_EQ(t.variables[0].types, Types{"double"});
}

// ---- normalize_cpp_type -----------------------------------------------------------------

TEST(VariablesNormalize, SpellsATypeAsGeneratedCodeDoes) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        // inline namespaces and the string alias
        {"std::__cxx11::basic_string<char>", "std::string"},
        {"std::basic_string<char>", "std::string"},
        {"std::__1::basic_string<char>", "std::string"},
        {"std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >", "std::string"},
        {"std::__1::vector<double>", "std::vector<double>"},
        // GCC's integer names
        {"long long int", "long long"},
        {"long long unsigned int", "unsigned long long"},
        {"long unsigned int", "unsigned long"},
        {"long int", "long"},
        {"short int", "short"},
        {"short unsigned int", "unsigned short"},
        {"std::vector<long long int>", "std::vector<long long>"},
        // spacing
        {"std::vector<std::vector<double> >", "std::vector<std::vector<double>>"},
        {"long long &", "long long&"},
        {"double &&", "double&&"},
        {"char *", "char*"},
        // the program's own namespace
        {"cheatah_program::Student", "Student"},
        {"const cheatah_program::Acc &", "const Acc&"},
        {"std::vector<cheatah_program::Student>", "std::vector<Student>"},
        // GCC's spelled-out allocator is left alone: it is correct, only longer
        {"std::vector<cheatah_program::Student, std::allocator<cheatah_program::Student> >",
         "std::vector<Student, std::allocator<Student>>"},
    };
    for (const auto& [raw, want] : cases) EXPECT_EQ(cheatah::normalize_cpp_type(raw), want) << raw;
}

// The rewrites match whole words only: a name that merely contains one must come through intact.
TEST(VariablesNormalize, LeavesEverythingElseExactlyAsWritten) {
    for (const char* same : {"int", "unsigned int", "double", "bool", "wchar_t", "std::int64_t",
                             "cheatah::ndarray::basic_ndarray<double>", "my_cheatah_program::T",
                             "point_long_int", "std::basic_string<char16_t>", "std::basic_string_view<char>",
                             "void (*)(int, double)", "(lambda at a.purr:3:4)"}) {
        EXPECT_EQ(cheatah::normalize_cpp_type(same), same);
    }
}

// ---- to_json ----------------------------------------------------------------------------

TEST(VariablesJson, WritesTheDocumentedShape) {
    VariableTable t;
    t.functions.push_back({"scale", 3, 9});
    Variable v;
    v.name = "out";
    v.kind = VariableKind::Let;
    v.pos = {4, 9};
    v.scope_end = 9;
    v.function = 0;
    v.types = {"std::vector<double>", "std::vector<long long>"};
    t.variables.push_back(v);
    Variable p;
    p.name = "k";
    p.kind = VariableKind::Parameter;
    p.pos = {3, 13};
    p.scope_end = 9;
    p.function = 0;
    p.annotated = true;
    p.assumed = {"double"};
    t.variables.push_back(p);
    EXPECT_EQ(cheatah::to_json(t),
        "{\"version\": 1,\n"
        " \"functions\": [\n"
        "  {\"name\": \"scale\", \"line\": 3, \"end\": 9}\n"
        " ],\n"
        " \"variables\": [\n"
        "  {\"name\": \"out\", \"kind\": \"let\", \"line\": 4, \"col\": 9, \"end\": 9, \"fn\": 0, "
        "\"annotated\": false, \"types\": [\"std::vector<double>\", \"std::vector<long long>\"], \"assumed\": []},\n"
        "  {\"name\": \"k\", \"kind\": \"param\", \"line\": 3, \"col\": 13, \"end\": 9, \"fn\": 0, "
        "\"annotated\": true, \"types\": [], \"assumed\": [\"double\"]}\n"
        " ]}\n");
}

TEST(VariablesJson, AnEmptyProgramIsStillADocument) {
    EXPECT_EQ(cheatah::to_json(VariableTable{}),
              "{\"version\": 1,\n \"functions\": [],\n \"variables\": []}\n");
}

TEST(VariablesJson, EveryKindHasItsOwnWord) {
    VariableTable t;
    for (const VariableKind k : {VariableKind::Let, VariableKind::Parameter, VariableKind::For,
                                 VariableKind::With, VariableKind::Except}) {
        Variable v;
        v.name = "v";
        v.kind = k;
        t.variables.push_back(v);
    }
    const std::string json = cheatah::to_json(t);
    for (const char* word : {R"("kind": "let")", R"("kind": "param")", R"("kind": "for")",
                             R"("kind": "with")", R"("kind": "except")"}) {
        EXPECT_NE(json.find(word), std::string::npos) << word << "\n" << json;
    }
}

// A type can contain anything a path can (a lambda's location), so strings are escaped.
TEST(VariablesJson, EscapesQuotesBackslashesAndControlBytes) {
    VariableTable t;
    Variable v;
    v.name = "f";
    v.types = {"(lambda at C:\\dir\\\"odd\"\tname.purr:1:2)"};
    t.variables.push_back(v);
    const std::string json = cheatah::to_json(t);
    EXPECT_NE(json.find("(lambda at C:\\\\dir\\\\\\\"odd\\\"\\tname.purr:1:2)"), std::string::npos) << json;
    EXPECT_EQ(json.find('\t'), std::string::npos);  // no raw control byte reaches the output
}

// ---- codegen_types ----------------------------------------------------------------------
// What the types translation unit must contain. These assert the EMITTED source; the CliTypes
// suite then proves a real backend answers it.

namespace {

// The types translation unit for @p src, with the table it was built from in @p table.
std::string types_unit(const std::string& src, VariableTable& table) {
    const ParseResult pr = parsed(src);
    table = cheatah::collect_variables(pr.program);
    const cheatah::CodegenResult cg = cheatah::codegen_types(pr.program, table);
    EXPECT_TRUE(cg.ok());
    return cg.source;
}

// The probe line codegen writes for variable @p name (the first of that name).
std::string probe_of(const VariableTable& t, std::string_view name, const std::string& type_expr,
                     const std::string& flag = "") {
    for (std::size_t id = 0; id < t.variables.size(); ++id) {
        if (t.variables[id].name == name) {
            std::string line = "static_assert(::purr_types_::probe<";
            line += type_expr;
            line += ", ";
            line += std::to_string(id);
            line += flag;
            line += ">);";
            return line;
        }
    }
    return "<no variable named " + std::string(name) + ">";
}

bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }

}  // namespace

TEST(VariablesCodegen, DeclaresTheProbeOnceBeforeTheProgram) {
    VariableTable t;
    const std::string u = types_unit("let x = 1\n", t);
    const std::size_t probe = u.find("[[deprecated]] inline constexpr bool probe = true;");
    const std::size_t program = u.find("namespace cheatah_program {");
    ASSERT_NE(probe, std::string::npos) << u;
    ASSERT_NE(program, std::string::npos) << u;
    EXPECT_LT(probe, program);
    // Constrained like every template purrc emits, and forced on as a WARNING whatever the flags.
    EXPECT_TRUE(has(u, "template <class T, int Id, bool Assumed = false> requires ProbeId<Id>")) << u;
    EXPECT_TRUE(has(u, "#pragma GCC diagnostic warning \"-Wdeprecated-declarations\"")) << u;
}

TEST(VariablesCodegen, ProbesEachKindOfDeclarationRightAfterIt) {
    VariableTable t;
    const std::string u = types_unit(
        "import io\n"
        "let xs = [1, 2, 3]\n"
        "let d: dict<str, int> = {}\n"
        "for x in xs {\n"
        "    io.print(x)\n"
        "}\n"
        "for i in range(3) {\n"
        "    io.print(i)\n"
        "}\n"
        "with io.open(\"f\", \"r\") as fh {\n"
        "    io.print(fh.read())\n"
        "}\n"
        "try {\n"
        "    io.print(1)\n"
        "} except e {\n"
        "    io.print(e)\n"
        "}\n", t);
    EXPECT_TRUE(has(u, "    auto xs = std::vector{1LL, 2LL, 3LL};\n    " + probe_of(t, "xs", "decltype(xs)"))) << u;
    EXPECT_TRUE(has(u, "    std::unordered_map<std::string, long long> d;\n    " + probe_of(t, "d", "decltype(d)"))) << u;
    EXPECT_TRUE(has(u, "    for (auto& x : xs) {\n        " + probe_of(t, "x", "decltype(x)"))) << u;
    EXPECT_TRUE(has(u, "; ++i) {\n        " + probe_of(t, "i", "decltype(i)"))) << u;
    EXPECT_TRUE(has(u, "        auto fh = io::open(std::string(\"f\"), std::string(\"r\"));\n        " +
                           probe_of(t, "fh", "decltype(fh)"))) << u;
    EXPECT_TRUE(has(u, "const auto& e = _purr_err;\n            " + probe_of(t, "e", "decltype(e)"))) << u;
}

// A parameter is a forwarding reference, so its probe asks what it REFERS to — otherwise one
// parameter would report `double&` for one call and `double&&` for the next.
TEST(VariablesCodegen, AParameterProbesItsReferent) {
    VariableTable t;
    const std::string u = types_unit("fn twice(v) {\n    let out = v + v\n    return out\n}\nlet y = twice(2)\n", t);
    EXPECT_TRUE(has(u, "auto twice(builtins::Value auto&& v) {\n    " +
                           probe_of(t, "v", "std::remove_reference_t<decltype(v)>"))) << u;
    EXPECT_TRUE(has(u, "    auto out = (v + v);\n    " + probe_of(t, "out", "decltype(out)"))) << u;
    // Not annotated, so nothing can be assumed about it: no flag parameter, no instantiation.
    EXPECT_FALSE(has(u, "PurrAssumed")) << u;
    EXPECT_FALSE(has(u, "template auto twice<")) << u;
}

TEST(VariablesCodegen, AFullyAnnotatedFunctionIsInstantiatedFromItsAnnotations) {
    VariableTable t;
    const std::string u = types_unit(
        "fn area(r: float, n: int) -> float {\n"
        "    let a = r * r * n\n"
        "    return a\n"
        "}\n", t);
    EXPECT_TRUE(has(u, "template <bool PurrAssumed = false> static double area("
                       "builtins::Value auto&& r, builtins::Value auto&& n) {")) << u;
    // Inside it every probe carries the flag, so an annotation-driven report is told apart.
    EXPECT_TRUE(has(u, probe_of(t, "r", "std::remove_reference_t<decltype(r)>", ", PurrAssumed"))) << u;
    EXPECT_TRUE(has(u, probe_of(t, "a", "decltype(a)", ", PurrAssumed"))) << u;
    // The instantiation itself: after the program body, inside the program namespace.
    const std::size_t inst = u.find("template double area<true, double&, long long&>(double&, long long&);");
    ASSERT_NE(inst, std::string::npos) << u;
    EXPECT_GT(inst, u.find("void purr_main() {"));
    EXPECT_LT(inst, u.find("}  // namespace cheatah_program"));
}

TEST(VariablesCodegen, AnnotationsMapThroughTheSameTypeTableAsDeclarations) {
    VariableTable t;
    const std::string u = types_unit(
        "struct Student {\n    name: str\n}\n"
        "fn label(s: Student, tags: list<str>, m: dict<str, int>, k: i32) {\n"
        "    return s.name\n"
        "}\n", t);
    EXPECT_TRUE(has(u, "template auto label<true, Student&, std::vector<std::string>&, "
                       "std::unordered_map<std::string, long long>&, std::int32_t&>("
                       "Student&, std::vector<std::string>&, std::unordered_map<std::string, long long>&, "
                       "std::int32_t&);")) << u;
}

TEST(VariablesCodegen, AMethodIsInstantiatedThroughItsStruct) {
    VariableTable t;
    const std::string u = types_unit(
        "struct Acc {\n"
        "    total: float\n"
        "    fn mean(self, n: int) {\n"
        "        let m = self.total / n\n"
        "        return m\n"
        "    }\n"
        "    fn add(self, v: float) {\n"
        "        self.total = self.total + v\n"
        "    }\n"
        "}\n", t);
    EXPECT_TRUE(has(u, "    template <bool PurrAssumed = false> auto mean(builtins::Value auto&& n) const {")) << u;
    EXPECT_TRUE(has(u, "template auto Acc::mean<true, long long&>(long long&) const;")) << u;
    // `add` writes through self, so it is not const — and neither is its instantiation.
    EXPECT_TRUE(has(u, "template auto Acc::add<true, double&>(double&);")) << u;
    EXPECT_FALSE(has(u, "template auto Acc::add<true, double&>(double&) const;")) << u;
}

// Each line here is one reason a function's annotations cannot stand in for a call.
TEST(VariablesCodegen, NothingIsAssumedWithoutACompleteConcreteSignature) {
    VariableTable t;
    const std::string u = types_unit(
        "interface Shape {\n    fn area(self)\n}\n"
        "fn partly(a: int, b) {\n    return a\n}\n"               // one parameter unannotated
        "fn shaped(s: Shape) {\n    return s.area()\n}\n"          // an interface is a concept, not a type
        "fn none() -> int {\n    return 1\n}\n"                    // no parameters: already not a template
        "fn spelled(a: int) {\n    return a\n}\n"
        "let z = spelled<int>(3)\n", t);                           // called with explicit <…>
    EXPECT_FALSE(has(u, "PurrAssumed")) << u;
    EXPECT_FALSE(has(u, "<true")) << u;
}

TEST(VariablesCodegen, AnUnusedVariableIsStillDeclaredAndProbed) {
    VariableTable t;
    const std::string u = types_unit("let unused = 7\n", t);
    EXPECT_TRUE(has(u, "    auto unused = 7LL;\n    " + probe_of(t, "unused", "decltype(unused)"))) << u;
    // The companion: an ordinary compile drops it, which is why types mode must not.
    const ParseResult pr = parsed("let unused = 7\n");
    EXPECT_FALSE(has(cheatah::codegen(pr.program).source, "unused")) << "dead-variable removal changed";
}

TEST(VariablesCodegen, ADeferredLetIsProbedWhereItFirstGetsAValue) {
    VariableTable t;
    const std::string u = types_unit("let later\nlater = 2.5\n", t);
    EXPECT_TRUE(has(u, "    auto later = 2.5;\n    " + probe_of(t, "later", "decltype(later)"))) << u;
}

// The helper names step aside for a program that uses them itself, and the table records the
// probe's final name so the reports can still be matched.
TEST(VariablesCodegen, HelperNamesAvoidTheProgramsOwn) {
    VariableTable t;
    const std::string u = types_unit(
        "fn probe(PurrAssumed: int) {\n    let purr_types_ = PurrAssumed\n    return purr_types_\n}\n", t);
    EXPECT_EQ(t.probe, "probe_");
    EXPECT_TRUE(has(u, "namespace purr_types__ {")) << u;
    EXPECT_TRUE(has(u, "inline constexpr bool probe_ = true;")) << u;
    EXPECT_TRUE(has(u, "template <bool PurrAssumed_ = false> static auto probe(")) << u;
    EXPECT_TRUE(has(u, "static_assert(::purr_types__::probe_<decltype(purr_types_), ")) << u;

    VariableTable plain;
    types_unit("let x = 1\n", plain);
    EXPECT_EQ(plain.probe, "probe");  // the companion: untouched when there is no clash
}

// Types mode must not leak into an ordinary compile.
TEST(VariablesCodegen, AnOrdinaryCompileCarriesNoProbe) {
    const ParseResult pr = parsed("fn area(r: float) -> float {\n    return r * r\n}\nlet a = area(2.0)\nlet b = a\n");
    for (const bool remove_unused : {true, false}) {
        const std::string src = cheatah::codegen(pr.program, "", remove_unused).source;
        EXPECT_FALSE(has(src, "purr_types_")) << src;
        EXPECT_FALSE(has(src, "static_assert")) << src;
        EXPECT_FALSE(has(src, "PurrAssumed")) << src;
        EXPECT_FALSE(has(src, "template double area")) << src;
    }
}
