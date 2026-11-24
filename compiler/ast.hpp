// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "token.hpp"  // SourcePos — where a declared name is written (editor tooling)

// cheatah AST — the parser's output and the codegen's input. Each node carries
// a `kind` tag so the codegen dispatches with a switch + static_cast (no RTTI /
// dynamic_cast). Memory is owned through unique_ptr throughout (no raw owning
// pointers).
namespace cheatah {

// A type reference: a primitive/struct name, or a container with type args.
//   int -> {name:"int"} ; list[float] -> {name:"list", args:[float]} ;
//   dict[str,int] -> {name:"dict", args:[str,int]} ; array[int,8] -> {…, array_size:"8"}
// Defined before the expression nodes because Call carries explicit template args as
// TypeRefs (std::vector<TypeRef> needs the complete type at Call's destructor).
struct TypeRef {
    std::string name;
    std::vector<TypeRef> args;
    std::string array_size;  // only for array[T, N]
    bool is_value = false;   // a NON-TYPE template argument (e.g. `1024`) — `name` is the literal,
                             // emitted verbatim into the C++ template-argument list.
    std::string qualified;   // for a MODULE-QUALIFIED type (`fixarray.Fixed<f32, 3>`, `state.State`):
                             // the full dotted+generic spelling, mapped via the module-aware
                             // map_type_string. Empty for a plain/container/width type (name/args).
};

// ---- Expressions ----
enum class ExprKind : std::uint8_t {
    StringLit, NumberLit, BoolLit, Ident, Member, Index, Slice, Call, Unary, Binary,
    ListLit, DictLit, StructInit,
};

struct Expr {
    ExprKind kind;
    explicit Expr(ExprKind k) : kind(k) {}
    Expr(const Expr&) = delete;  // nodes live behind ExprPtr; no copies, no slicing
    Expr& operator=(const Expr&) = delete;
    Expr(Expr&&) = delete;
    Expr& operator=(Expr&&) = delete;
    virtual ~Expr() = default;
};
using ExprPtr = std::unique_ptr<Expr>;

struct StringLit : Expr {
    std::string value;  // decoded value (no quotes)
    explicit StringLit(std::string v) : Expr(ExprKind::StringLit), value(std::move(v)) {}
};

struct NumberLit : Expr {
    std::string text;  // "3" -> int (long long), "3.14" -> double
    explicit NumberLit(std::string t) : Expr(ExprKind::NumberLit), text(std::move(t)) {}
};

struct BoolLit : Expr {
    bool value;
    explicit BoolLit(bool v) : Expr(ExprKind::BoolLit), value(v) {}
};

struct Ident : Expr {
    std::string name;
    explicit Ident(std::string n) : Expr(ExprKind::Ident), name(std::move(n)) {}
};

struct Member : Expr {  // object.name
    ExprPtr object;
    std::string name;
    Member(ExprPtr o, std::string n)
        : Expr(ExprKind::Member), object(std::move(o)), name(std::move(n)) {}
};

struct Index : Expr {  // object[index]  or multi-index object[i, j, ...] (ndarray)
    ExprPtr object;
    ExprPtr index;
    std::vector<ExprPtr> extra;  // indices after the first: x[i, j, k] -> {j, k}
    Index(ExprPtr o, ExprPtr i) : Expr(ExprKind::Index), object(std::move(o)), index(std::move(i)) {}
};

struct Slice : Expr {  // object[start:stop]  (start and/or stop may be null)
    ExprPtr object;
    ExprPtr start;  // null -> from the beginning
    ExprPtr stop;   // null -> to the end
    Slice(ExprPtr o, ExprPtr a, ExprPtr b)
        : Expr(ExprKind::Slice), object(std::move(o)), start(std::move(a)), stop(std::move(b)) {}
};

struct Call : Expr {  // callee(args...)  or  callee<T, ...>(args...)
    ExprPtr callee;
    std::vector<ExprPtr> args;
    std::vector<std::string> arg_names;  // parallel to args; "" = positional, else `name = value`
    std::vector<TypeRef> type_args;      // explicit template args: `Store<float, 1024>(…)`; empty = none
    Call(ExprPtr c, std::vector<ExprPtr> a)
        : Expr(ExprKind::Call), callee(std::move(c)), args(std::move(a)) {}
};

struct ListLit : Expr {  // [a, b, c]  -> std::vector
    std::vector<ExprPtr> elements;
    bool multiline = false;  // the `[`…`]` spanned >1 source line -> codegen keeps the
                             // generated C++ multi-line too (readable .gen.cpp).
    ListLit() : Expr(ExprKind::ListLit) {}
};

struct DictLit : Expr {  // {k: v, …}  -> std::unordered_map
    std::vector<ExprPtr> keys;
    std::vector<ExprPtr> values;
    bool multiline = false;  // as ListLit: a multi-line literal stays multi-line in codegen.
    DictLit() : Expr(ExprKind::DictLit) {}
};

// A struct designated initializer: `{.field = value, …}` (distinguished from a dict by the
// leading `.`). Used as the sole argument of a struct call — `Type({.f = v})` — and lowered
// to a C++20 designated initializer `Type{.f = v}`, so unspecified fields default-initialize.
struct StructInit : Expr {
    std::vector<std::string> fields;   // field names (without the leading '.')
    std::vector<ExprPtr> values;       // parallel to fields
    bool multiline = false;            // keep a multi-line initializer multi-line in codegen
    StructInit() : Expr(ExprKind::StructInit) {}
};

struct Unary : Expr {  // op operand  (op is the C++ operator: "-" or "!")
    std::string op;
    ExprPtr operand;
    Unary(std::string o, ExprPtr e) : Expr(ExprKind::Unary), op(std::move(o)), operand(std::move(e)) {}
};

struct Binary : Expr {  // lhs op rhs  (op is the C++ operator: "+","==","&&", …)
    std::string op;
    ExprPtr lhs;
    ExprPtr rhs;
    Binary(std::string o, ExprPtr l, ExprPtr r)
        : Expr(ExprKind::Binary), op(std::move(o)), lhs(std::move(l)), rhs(std::move(r)) {}
};

struct Field {
    std::string name;
    TypeRef type;
    unsigned line = 0;   // 1-based source line of the field — for doc-comment attachment.
    std::string doc;     // the `#` doc block directly above this field (library mode re-emits
                         // it as the field's Javadoc, like fn/struct/enum docs).
};

// ---- Statements ----
enum class StmtKind : std::uint8_t {
    Import, ExprStmt, Let, Assign, If, While, For, Return, Try, Raise, StructDef, FnDef, RawCpp,
    Break, Continue, Match, InterfaceDef, EnumDef, With,
};

struct Stmt {
    StmtKind kind;
    unsigned line = 0;  // 1-based source line (0 = unknown). Set by the parser; codegen
                        // emits `#line` from it so the C++ backend's diagnostics — and the
                        // editor's — point at the original .purr line.
    std::string doc;    // the `#` doc-comment block directly above this declaration ('\n'-
                        // joined, leading "# " stripped). Attached by the parser for fn/
                        // struct/enum/interface (incl. methods); the library emitter re-emits
                        // it as the declaration's Javadoc so generated headers carry the same
                        // documentation convention as the hand-written stdlib headers.
    explicit Stmt(StmtKind k) : kind(k) {}
    Stmt(const Stmt&) = delete;  // nodes live behind StmtPtr; no copies, no slicing
    Stmt& operator=(const Stmt&) = delete;
    Stmt(Stmt&&) = delete;
    Stmt& operator=(Stmt&&) = delete;
    virtual ~Stmt() = default;
};
using StmtPtr = std::unique_ptr<Stmt>;
using Block = std::vector<StmtPtr>;

struct Import : Stmt {  // import <module> [as <alias>]   OR   import <sym>[, <sym>…] from <module>
    std::vector<std::string> module;   // the dotted module path (the SOURCE module in a from-import)
    std::string alias;                 // empty if no `as`
    std::vector<std::string> symbols;  // non-empty => a from-import: these names bind to <module>::<name>
                                       // and are usable WITHOUT the module prefix (structs/enums as
                                       // first-class objects, e.g. `import QuatCol from quat` → QuatCol.X)
    Import() : Stmt(StmtKind::Import) {}
};

struct ExprStmt : Stmt {
    ExprPtr expr;
    explicit ExprStmt(ExprPtr e) : Stmt(StmtKind::ExprStmt), expr(std::move(e)) {}
};

struct Let : Stmt {  // [constexpr] let <name> [: <type>] = <value>
    std::string name;
    SourcePos name_pos;        // where `name` is written — `purrc --types` reports a variable here
    bool has_type = false;     // an explicit `: <type>` annotation was given
    TypeRef type;              // valid iff has_type — declares the C++ type (e.g. empty list[int])
    ExprPtr value;
    bool is_constexpr = false; // `constexpr let x = …` — emitted as C++ `constexpr`, so the
                               // binding is a compile-time constant and `if`/`match` over it
                               // auto-lower to their `if constexpr` forms. (cheatah has one
                               // compile-time keyword: `constexpr`; `consteval` is cpp{}-only.)
    Let() : Stmt(StmtKind::Let) {}
};

struct Assign : Stmt {  // <target> <op> <value>  (target is an lvalue: ident/member/index)
    ExprPtr target;
    ExprPtr value;
    std::string op = "=";  // "=", or compound: "+=" "-=" "*=" "/="
    Assign() : Stmt(StmtKind::Assign) {}
};

// Every block owner below records the 1-based line of its closing `}` (`*_end`, 0 = none).
// A name declared in a block is visible up to that line, which is how `purrc --types` tells
// an editor where a variable's scope stops. Codegen does not read these.
struct If : Stmt {
    ExprPtr cond;
    Block then_body;
    Block else_body;       // empty if no else
    unsigned then_end = 0;
    unsigned else_end = 0; // 0 for an `elif` chain too: its else_body is the nested If, not a block
    bool is_constexpr = false;  // `if constexpr (cond) {…}` — lowered to C++ `if constexpr`,
                                // a COMPILE-TIME branch (the dead arm is discarded, not just
                                // unexecuted). Propagated down the elif/else-if chain.
    If() : Stmt(StmtKind::If) {}
};

struct While : Stmt {
    ExprPtr cond;
    Block body;
    unsigned body_end = 0;
    While() : Stmt(StmtKind::While) {}
};

struct For : Stmt {  // for <var> in <iterable> { … }
    std::string var;
    SourcePos var_pos;   // where `var` is written
    ExprPtr iterable;
    Block body;
    unsigned body_end = 0;
    For() : Stmt(StmtKind::For) {}
};

struct Return : Stmt {
    ExprPtr value;  // may be null (`return`)
    Return() : Stmt(StmtKind::Return) {}
};

// with <resource> [as <name>] { … } — deterministic scope-bound resource management.
// Lowers to a plain C++ block `{ auto <name> = <resource>; … }`, so the resource's
// RAII destructor runs at the end of the block: a guard type (e.g. socket::Conn,
// io::File) closes its handle exactly when the `with` body exits, on every path
// including exceptions. `name` is empty when there is no `as` (the resource is still
// bound to a hidden local so its destructor fires at block end, not immediately).
struct With : Stmt {
    ExprPtr resource;
    std::string bind;   // empty if no `as`
    SourcePos bind_pos; // where `bind` is written (meaningful only when `bind` is non-empty)
    Block body;
    unsigned body_end = 0;
    With() : Stmt(StmtKind::With) {}
};

// One `except [name] [of <kind>] { … }` clause. `name` binds the error (usable as its message, and
// carrying .kind / .message); `kind` selects which errors this clause handles — absent means all of them.
struct Handler {
    std::string var;
    SourcePos var_pos;  // where `var` is written (meaningful only when `var` is non-empty)
    ExprPtr kind;   // null = catch-all
    Block body;
    unsigned body_end = 0;
};

// try { … } except … { … } [except …] [finally { … }]
// Handlers are tried in order, so a catch-all belongs last; anything no handler claims keeps travelling.
struct Try : Stmt {
    Block body;
    std::vector<Handler> handlers;
    Block finally_body;
    bool has_finally = false;
    unsigned body_end = 0;
    unsigned finally_end = 0;
    Try() : Stmt(StmtKind::Try) {}
};

// raise <error>  —  or a bare `raise` inside a handler, which re-raises what is being handled.
struct Raise : Stmt {
    ExprPtr value;   // null = re-raise
    Raise() : Stmt(StmtKind::Raise) {}
};

struct Break : Stmt {  // break — exit the nearest loop
    Break() : Stmt(StmtKind::Break) {}
};

struct Continue : Stmt {  // continue — next iteration of the nearest loop
    Continue() : Stmt(StmtKind::Continue) {}
};

// match <subject> { case <expr> { … }  case _ { … } }  — value match; `_` is the
// default. Lowers to an if/else-if chain comparing the subject with `==`.
struct MatchCase {
    ExprPtr pattern;   // null when `wildcard` (the `_` default)
    bool wildcard = false;
    Block body;
    unsigned body_end = 0;
};
struct Match : Stmt {
    ExprPtr subject;
    std::vector<MatchCase> cases;
    bool is_constexpr = false;  // `constexpr match <subject> { … }` — lowered to a COMPILE-TIME
                                // `if constexpr` / `else if constexpr` chain over a `constexpr`
                                // copy of the subject (C++ has no `switch constexpr`).
    Match() : Stmt(StmtKind::Match) {}
};

struct StructDef : Stmt {  // struct Name [: Iface, …] { field: type … [fn method(self,…){…}] }
    std::string name;
    std::vector<Field> fields;
    std::vector<StmtPtr> methods;       // each is a FnDef; first param is `self`
    std::vector<std::string> fulfills;  // interfaces this struct must satisfy (-> static_assert)
    StructDef() : Stmt(StmtKind::StructDef) {}
};

struct FnDef : Stmt {  // fn <name>(<params>) { … }  (untyped params -> auto)
    std::string name;
    std::vector<std::string> params;
    std::vector<SourcePos> param_pos;      // parallel to params: where each name is written
    std::vector<std::string> param_types;  // parallel to params; "" = untyped (auto). An
                                           // interface name here constrains that param.
    std::vector<ExprPtr> param_defaults;   // parallel to params; null = required. Defaults must
                                           // be TRAILING; they lower to forwarding overloads.
    std::string return_type;               // optional `-> Type` hint; "" = untyped (auto return).
    Block body;
    unsigned body_end = 0;                 // line of the body's closing `}` (see If)
    bool is_constexpr = false;             // `constexpr fn …` — emitted as a C++ `constexpr`
                                           // function, so calls with constant args are
                                           // themselves compile-time constants (the C++
                                           // compiler enforces the body is constexpr-valid).
    FnDef() : Stmt(StmtKind::FnDef) {}
};

// interface Name { fn method(self [, p: type]…) [-> type] … } — a contract that
// lowers to a C++ concept; a struct that lists it in `fulfills` is static_asserted.
struct InterfaceMethod {
    std::string name;
    std::vector<TypeRef> param_types;  // types of params AFTER self (self is the receiver)
    bool has_return = false;
    TypeRef return_type;
};
struct InterfaceDef : Stmt {
    std::string name;
    std::vector<InterfaceMethod> methods;
    InterfaceDef() : Stmt(StmtKind::InterfaceDef) {}
};

// enum Name { A [= expr], B, … } — a scoped, type-safe enumeration that lowers to a
// C++ `enum class`. Members are accessed scoped (`Name.A` -> `Name::A`); a value is
// an optional explicit initializer (an integer literal or a constant expression,
// which may reference earlier members of the same enum).
struct Enumerator {
    std::string name;
    ExprPtr value;  // null if no explicit `= …` value
};
struct EnumDef : Stmt {
    std::string name;
    std::vector<Enumerator> enumerators;
    EnumDef() : Stmt(StmtKind::EnumDef) {}
};

// Raw C++ escape hatch: `cpp { … }`. `code` is the verbatim body. Emitted at FILE
// SCOPE when written at the program top level (so it can carry #includes, helper
// functions, and types); emitted INLINE when written inside a function or block.
struct RawCpp : Stmt {
    std::string code;
    explicit RawCpp(std::string c) : Stmt(StmtKind::RawCpp), code(std::move(c)) {}
};

struct Program {
    std::vector<StmtPtr> body;
    unsigned last_line = 0;  // 1-based line of the end of input: a top-level name is visible up to here.
    std::string module_doc;  // the file's leading `#` comment block (above the first
                             // statement, not attached to a declaration) — becomes the
                             // generated library header's `@file` Javadoc.
};

} // namespace cheatah
