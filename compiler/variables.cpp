// Copyright (c) 2026 BigBrain LLC. MIT-licensed (see LICENSE).
// Original work; see ACKNOWLEDGMENTS.md for the open-source ideas we build upon.
#include "variables.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace cheatah {

namespace {

bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// ---- collect_variables ------------------------------------------------------------------

// Walks the AST the way codegen lowers it — one C++ block per cheatah block — so a variable's
// recorded scope is exactly the scope its C++ declaration will have.
class Collector {
public:
    explicit Collector(VariableTable& out) : out_(&out) {}

    void run(const Program& program) {
        for (const StmtPtr& s : program.body) {
            if (!s) continue;
            if (s->kind == StmtKind::FnDef) {
                function(static_cast<const FnDef&>(*s), "");
            } else if (s->kind == StmtKind::StructDef) {
                const auto& sd = static_cast<const StructDef&>(*s);
                for (const StmtPtr& m : sd.methods)
                    if (m) function(static_cast<const FnDef&>(*m), sd.name + ".");
            } else {
                // Top-level statements are the body of one C++ function (purr_main), so a name
                // declared there lasts to the end of input — but is NOT visible inside a `fn`.
                statement(*s, program.last_line);
            }
        }
    }

private:
    VariableTable* out_;  // the caller's table (outlives the collector)
    int function_ = -1;   // index of the function being walked; -1 = top-level code

    void declare(const void* node, const std::string& name, VariableKind kind, SourcePos pos,
                 unsigned scope_end, bool annotated) {
        out_->ids.emplace(node, static_cast<int>(out_->variables.size()));
        Variable v;
        v.name = name;
        v.kind = kind;
        v.pos = pos;
        v.scope_end = scope_end;
        v.function = function_;
        v.annotated = annotated;
        out_->variables.push_back(std::move(v));
    }

    void function(const FnDef& fd, const std::string& owner) {
        function_ = static_cast<int>(out_->functions.size());
        out_->functions.push_back({owner + fd.name, fd.line, fd.body_end});
        for (std::size_t i = 0; i < fd.params.size(); ++i) {
            // A method's leading `self` is the receiver (`*this` in C++), not a variable.
            if (!owner.empty() && i == 0 && fd.params[i] == "self") continue;
            const bool annotated = i < fd.param_types.size() && !fd.param_types[i].empty();
            const SourcePos pos = i < fd.param_pos.size() ? fd.param_pos[i] : SourcePos{};
            declare(&fd.params[i], fd.params[i], VariableKind::Parameter, pos, fd.body_end, annotated);
        }
        block(fd.body, fd.body_end);
        function_ = -1;
    }

    void block(const Block& body, unsigned end) {
        for (const StmtPtr& s : body)
            if (s) statement(*s, end);
    }

    // @p end is the closing-brace line of the block @p s sits in.
    void statement(const Stmt& s, unsigned end) {
        switch (s.kind) {
            case StmtKind::Let: {
                const auto& l = static_cast<const Let&>(s);
                declare(&s, l.name, VariableKind::Let, l.name_pos, end, l.has_type);
                break;
            }
            case StmtKind::For: {
                const auto& f = static_cast<const For&>(s);
                declare(&s, f.var, VariableKind::For, f.var_pos, f.body_end, false);
                block(f.body, f.body_end);
                break;
            }
            case StmtKind::With: {
                const auto& w = static_cast<const With&>(s);
                if (!w.bind.empty()) declare(&s, w.bind, VariableKind::With, w.bind_pos, w.body_end, false);
                block(w.body, w.body_end);
                break;
            }
            case StmtKind::Try: {
                const auto& t = static_cast<const Try&>(s);
                block(t.body, t.body_end);
                for (const Handler& h : t.handlers) {
                    if (!h.var.empty()) declare(&h, h.var, VariableKind::Except, h.var_pos, h.body_end, false);
                    block(h.body, h.body_end);
                }
                if (t.has_finally) block(t.finally_body, t.finally_end);
                break;
            }
            case StmtKind::If: {
                const auto& n = static_cast<const If&>(s);
                block(n.then_body, n.then_end);
                // An `elif` chain has no else BLOCK of its own: its else_body is the nested If,
                // which brings its own ends, so the enclosing end is only a placeholder there.
                block(n.else_body, n.else_end != 0 ? n.else_end : end);
                break;
            }
            case StmtKind::While: {
                const auto& w = static_cast<const While&>(s);
                block(w.body, w.body_end);
                break;
            }
            case StmtKind::Match:
                for (const MatchCase& c : static_cast<const Match&>(s).cases) block(c.body, c.body_end);
                break;
            default:
                break;  // every other statement declares nothing and owns no block
        }
    }
};

// ---- absorb_reports ---------------------------------------------------------------------

// The index of the `>` closing the `<` at @p open, or nullopt when the line ends first.
// Angle brackets inside parentheses are text, not nesting: a lambda's name is
// `(lambda at <path>:3:4)` and a path may contain anything.
std::optional<std::size_t> closing_angle(std::string_view text, std::size_t open) {
    int angles = 0;
    int parens = 0;
    for (std::size_t i = open; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') return std::nullopt;
        if (c == '(') {
            ++parens;
        } else if (c == ')') {
            if (parens == 0) return std::nullopt;
            --parens;
        } else if (parens == 0 && c == '<') {
            ++angles;
        } else if (parens == 0 && c == '>') {
            if (--angles == 0) return i;
        }
    }
    return std::nullopt;
}

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

// One probe specialization's template arguments, `TYPE, ID` or `TYPE, ID, true|false`.
struct Report {
    std::string_view type;
    std::size_t id = 0;
    bool assumed = false;
};

// Parse @p args (the text between the probe's angle brackets) into @p out. False for anything
// that is not exactly a report — a wrong guess here would show the user a type that is not real.
bool parse_report(std::string_view args, Report& out) {
    // Split at commas that are not nested in <>, (), [] or {}. A type is ONE template
    // argument, so a real report has exactly one or two such commas.
    std::array<std::size_t, 2> commas{};
    std::size_t found = 0;
    int depth = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const char c = args[i];
        if (c == '<' || c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == '>' || c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (c == ',' && depth == 0) {
            if (found == commas.size()) return false;
            commas[found++] = i;
        }
    }
    if (found == 0) return false;
    std::string_view id = trimmed(args.substr(commas[0] + 1));
    if (found == 2) {
        const std::string_view flag = trimmed(args.substr(commas[1] + 1));
        if (flag != "true" && flag != "false") return false;
        out.assumed = flag == "true";
        id = trimmed(args.substr(commas[0] + 1, commas[1] - commas[0] - 1));
    }
    out.type = trimmed(args.substr(0, commas[0]));
    if (out.type.empty() || id.empty() || id.size() > 9) return false;  // 9 digits cannot overflow
    out.id = 0;
    for (const char c : id) {
        if (c < '0' || c > '9') return false;
        out.id = out.id * 10 + static_cast<std::size_t>(c - '0');
    }
    return true;
}

// ---- normalize_cpp_type -----------------------------------------------------------------

void replace_all(std::string& s, std::string_view from, std::string_view to) {
    for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
        s.replace(at, from.size(), to);
    }
}

// Like replace_all, but only where @p from stands as whole words — so `long int` inside
// `point_long_int` or `cheatah_program::` inside `my_cheatah_program::` is left alone.
void replace_words(std::string& s, std::string_view from, std::string_view to) {
    std::size_t at = s.find(from);
    while (at != std::string::npos) {
        const std::size_t after = at + from.size();
        const bool starts = at == 0 || !is_ident_char(s[at - 1]);
        const bool ends = after >= s.size() || !is_ident_char(from.back()) || !is_ident_char(s[after]);
        if (starts && ends) {
            s.replace(at, from.size(), to);
            at = s.find(from, at + to.size());
        } else {
            at = s.find(from, at + 1);
        }
    }
}

// ---- to_json ----------------------------------------------------------------------------

void append_json_string(std::string& out, std::string_view s) {
    static constexpr std::string_view hex = "0123456789abcdef";
    out += '"';
    for (const char c : s) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c == '\r') {
            out += "\\r";
        } else if (byte < 0x20) {
            out += "\\u00";
            out += hex[byte >> 4U];
            out += hex[byte & 0x0FU];
        } else {
            out += c;  // UTF-8 passes through unchanged
        }
    }
    out += '"';
}

void append_json_strings(std::string& out, const std::vector<std::string>& items) {
    out += '[';
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) out += ", ";
        append_json_string(out, items[i]);
    }
    out += ']';
}

std::string_view kind_word(VariableKind kind) {
    switch (kind) {
        case VariableKind::Let: return "let";
        case VariableKind::Parameter: return "param";
        case VariableKind::For: return "for";
        case VariableKind::With: return "with";
        case VariableKind::Except: return "except";
    }
    return "let";  // unreachable: the switch covers every enumerator
}

}  // namespace

int VariableTable::id_of(const void* node) const {
    const auto found = ids.find(node);
    return found == ids.end() ? -1 : found->second;
}

VariableTable collect_variables(const Program& program) {
    VariableTable table;
    Collector(table).run(program);
    return table;
}

void absorb_reports(VariableTable& table, std::string_view compiler_output) {
    // Both compiler families print a deprecated variable template as its quoted specialization
    // followed by this text (GCC qualifies the name, clang does not). purrc runs the backend
    // under LC_ALL=C, so the quote is always an ASCII apostrophe and the words are English.
    static constexpr std::string_view tail = "' is deprecated";
    const std::string needle = table.probe + "<";
    for (std::size_t at = compiler_output.find(needle); at != std::string_view::npos;
         at = compiler_output.find(needle, at + 1)) {
        if (at != 0 && is_ident_char(compiler_output[at - 1])) continue;  // `xprobe<`: another name
        const std::size_t open = at + needle.size() - 1;
        const std::optional<std::size_t> close = closing_angle(compiler_output, open);
        if (!close || compiler_output.substr(*close + 1, tail.size()) != tail) continue;
        Report report;
        if (!parse_report(compiler_output.substr(open + 1, *close - open - 1), report)) continue;
        if (report.id >= table.variables.size()) continue;
        Variable& v = table.variables[report.id];
        std::vector<std::string>& seen = report.assumed ? v.assumed : v.types;
        std::string type = normalize_cpp_type(report.type);
        if (std::ranges::find(seen, type) == seen.end()) seen.push_back(std::move(type));
    }
}

std::string normalize_cpp_type(std::string_view raw) {
    std::string s(raw);
    // The standard library's inline namespaces (libstdc++, libc++) are an ABI detail.
    replace_all(s, "std::__cxx11::", "std::");
    replace_all(s, "std::__1::", "std::");
    replace_all(s, "> >", ">>");  // GCC separates closing brackets; each pass closes one pair
    replace_all(s, "> >", ">>");
    // `std::string` is how generated code spells it; GCC sometimes spells out the defaults too.
    replace_all(s, "std::basic_string<char, std::char_traits<char>, std::allocator<char>>", "std::string");
    replace_all(s, "std::basic_string<char>", "std::string");
    // GCC's names for the integer types, longest first so a shorter rule never splits a longer one.
    replace_words(s, "long long unsigned int", "unsigned long long");
    replace_words(s, "long unsigned int", "unsigned long");
    replace_words(s, "short unsigned int", "unsigned short");
    replace_words(s, "long long int", "long long");
    replace_words(s, "long int", "long");
    replace_words(s, "short int", "short");
    // Program types are written unqualified inside the generated program namespace.
    replace_words(s, "cheatah_program::", "");
    // clang puts a space before a reference or pointer declarator; generated code does not.
    replace_all(s, " &", "&");
    replace_all(s, " *", "*");
    return s;
}

std::string to_json(const VariableTable& table) {
    std::string out = "{\"version\": 1,\n \"functions\": [";
    for (std::size_t i = 0; i < table.functions.size(); ++i) {
        const FunctionSpan& f = table.functions[i];
        out += i == 0 ? "\n  {\"name\": " : ",\n  {\"name\": ";
        append_json_string(out, f.name);
        out += ", \"line\": " + std::to_string(f.line) + ", \"end\": " + std::to_string(f.end) + "}";
    }
    out += table.functions.empty() ? "],\n \"variables\": [" : "\n ],\n \"variables\": [";
    for (std::size_t i = 0; i < table.variables.size(); ++i) {
        const Variable& v = table.variables[i];
        out += i == 0 ? "\n  {\"name\": " : ",\n  {\"name\": ";
        append_json_string(out, v.name);
        out += ", \"kind\": ";
        append_json_string(out, kind_word(v.kind));
        out += ", \"line\": " + std::to_string(v.pos.line) + ", \"col\": " + std::to_string(v.pos.column) +
               ", \"end\": " + std::to_string(v.scope_end) + ", \"fn\": " + std::to_string(v.function) +
               ", \"annotated\": " + (v.annotated ? "true" : "false") + ", \"types\": ";
        append_json_strings(out, v.types);
        out += ", \"assumed\": ";
        append_json_strings(out, v.assumed);
        out += "}";
    }
    out += table.variables.empty() ? "]}\n" : "\n ]}\n";
    return out;
}

} // namespace cheatah
