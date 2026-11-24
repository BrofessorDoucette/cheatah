// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ast.hpp"

// cheatah variables — the table behind `purrc --types`.
//
// purrc does not infer types: a `let` lowers to C++ `auto` and a parameter to a constrained
// `auto&&`, so the only thing that knows a variable's type is the C++ backend. This table is how
// purrc asks it. collect_variables() lists every variable a program declares and where it is
// visible; codegen_types() emits one compile-only probe per entry; the backend names each probe's
// type in a diagnostic; absorb_reports() reads those back; to_json() hands the result to an editor.
// Every function here is pure, so the whole round trip is unit-testable without a compiler.
namespace cheatah {

enum class VariableKind : std::uint8_t { Let, Parameter, For, With, Except };

struct Variable {
    std::string name;
    VariableKind kind = VariableKind::Let;
    SourcePos pos;           // where the name is written: 1-based line, 1-based BYTE column
    unsigned scope_end = 0;  // the last line the name is visible on (its block's closing brace)
    int function = -1;       // index into VariableTable::functions; -1 = top-level code
    bool annotated = false;  // the declaration spells a type (`let x: T`, `fn f(x: T)`)
    // C++ types the backend reported, distinct, first seen first. `types` come from the calls
    // the file really makes. `assumed` come from instantiating the enclosing function from its
    // parameter annotations, which is the only source when nothing in the file calls it.
    std::vector<std::string> types;
    std::vector<std::string> assumed;
};

// A function body's extent, so an editor can tell which function a line belongs to.
struct FunctionSpan {
    std::string name;   // `f`, or `Struct.method`
    unsigned line = 0;  // the `fn` line
    unsigned end = 0;   // the body's closing brace
};

struct VariableTable {
    std::vector<Variable> variables;  // a variable's index is its probe id
    std::vector<FunctionSpan> functions;
    // The probe template's name in the emitted C++. codegen_types() changes it only when the
    // program itself defines the name, and absorb_reports() matches whatever is recorded here.
    std::string probe = "probe";
    // Declaring AST node -> variable id. A `let`/`for`/`with` is keyed by its statement, an
    // `except` by its Handler, a parameter by its element of FnDef::params.
    std::unordered_map<const void*, int> ids;

    // The id of the variable @p node declares, or -1 when it declares none (a `with` without
    // `as`, a method's `self`).
    int id_of(const void* node) const;
};

// Every variable @p program declares, with C++ block scoping: a name is visible from its
// declaration to the closing brace of the block it was declared in. Top-level functions and
// struct methods are walked; a method's `self` is not a variable.
VariableTable collect_variables(const Program& program);

// Attach the types named in @p compiler_output — the backend's diagnostics for a translation
// unit built by codegen_types() — to the variables of @p table. Anything that is not exactly a
// probe report is ignored, so an unrelated diagnostic can never become a type.
void absorb_reports(VariableTable& table, std::string_view compiler_output);

// @p raw as purrc's own generated code would spell it: `std::string`, `long long`, `Student`.
// Only compiler-specific noise is rewritten (inline namespaces, `basic_string<char>`, GCC's
// integer names, spacing, the program namespace). The type itself is never changed.
std::string normalize_cpp_type(std::string_view raw);

// The table as the JSON document `purrc --types` prints (shape in docs/purrc.md).
std::string to_json(const VariableTable& table);

} // namespace cheatah
