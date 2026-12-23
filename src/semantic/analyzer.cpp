// SPDX-License-Identifier: MIT
#include "semantic/analyzer.h"
#include "semantic/uaf_check.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace Elica::Semantic {

namespace {

using Elica::Parsing::Decl;
using Elica::Parsing::Expr;
using Elica::Parsing::ExprPtr;
using Elica::Parsing::Program;
using Elica::Parsing::Stmt;
using Elica::Parsing::StmtPtr;
using Elica::Parsing::TypeRef;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string pos(const std::string &file, size_t line) {
    return file + (line ? (":" + std::to_string(line)) : "");
}

bool isIntegerType(const std::string &t) {
    return t == "int" || t == "uint" || t == "byte" || t == "ubyte" ||
           t == "short" || t == "ushort" || t == "more" || t == "umore" ||
           t == "long" || t == "sizeT";
}

bool isNumType(const std::string &t) {
    return t == "int" || t == "flt" || t == "double" || t == "float" || t == "noised"
        || t == "byte" || t == "ubyte" || t == "short" || t == "ushort"
        || t == "uint" || t == "more" || t == "umore" || t == "long";
}

bool isBoolConditionType(const std::string &t) {
    return t == "bool" || t == "any" || isNumType(t);
}

bool isBuiltinType(const std::string &t) {
    std::string base = t;
    while (!base.empty() && (base.back() == '*' || base.back() == '&'))
        base.pop_back();
    if (base.rfind("const ", 0) == 0) base = base.substr(6);
    if (base.rfind("volatile ", 0) == 0) base = base.substr(9);
    base = base.substr(0, base.find('<'));
    if (base == "dict" || base == "arr") return true;   // ready-made C++ classes
    return base == "void" || base == "bool" || base == "str" || base == "char" || base == "any"
        || base == "auto" || base == "atom" || base == "sentinel" || base == "noised" || isNumType(base);
}

// ---------------------------------------------------------------------------
// Internal state
// ---------------------------------------------------------------------------

struct ClassInfo {
    std::string name;
    std::string file;
    size_t line = 0;
    std::vector<SymbolInfo> funcs;    // methods (incl. ctors)
    std::vector<SymbolInfo> vars;     // fields
    std::vector<std::string> templateParams;
    std::shared_ptr<Decl> decl;       // original AST declaration
    bool native = false;
    std::vector<std::string> modifiers;
    std::map<std::string, const SymbolInfo*> byName;
    std::map<std::string, SymbolInfo> ops;   // fieldop operator table
    std::vector<std::string> waitFields;
    std::vector<std::string> unwaitFields;
    std::vector<std::string> directBases;
    std::vector<std::string> ancestors;   // flattened chain, parent first
    bool ancestryBuilt = false;

    void rebuild() {
        byName.clear();
        for (const auto &f : funcs) byName[f.name] = &f;
        for (const auto &v : vars) byName[v.name] = &v;
    }
};

struct Analyzer {
    AnalysisResult out;

    std::vector<SymbolInfo> globals;             // functions & global vars & typedefs
    std::map<std::string, const SymbolInfo*> gByFileLine; // position dedupe
    std::map<std::string, ClassInfo> classes;    // by class name
    std::map<std::string, std::string> typedefs; // alias -> base
    std::set<std::string> enumTypes;             // enum type names (qualified + simple aliases)
    std::map<std::string, std::string> enumCanonical; // enum alias -> canonical qualified type
    std::set<std::string> builtins;              // all known type tokens
    bool hasNative = false;                      // project contains C/C++ code
    int nextGcToken = 1;                         // allocation identity generator
    std::string currentFunction;
    FunctionEffects *currentFx = nullptr;

    Analyzer() {
        for (const char *t : {"int", "flt", "str", "void", "bool", "char", "double",
                              "float", "byte", "ubyte", "short", "ushort", "uint",
                              "more", "umore", "any", "atom", "sentinel", "auto",
                              "dict", "arr", "noised"}) {
            builtins.insert(t);
        }
    }

    void error(const std::string &file, size_t line, const std::string &msg,
               size_t column = 1) {
        out.diagnostics.push_back({Diagnostic::ERROR, file, line, msg, column});
        out.errors++;
    }
    void warn(const std::string &file, size_t line, const std::string &msg,
              size_t column = 1) {
        out.diagnostics.push_back({Diagnostic::WARN, file, line, msg, column});
        out.warnings++;
    }
    void error(const std::string &file, const ::Elica::Core::Position &p,
               const std::string &msg) {
        error(file, p.line, msg, p.column ? p.column : 1);
    }
    void warn(const std::string &file, const ::Elica::Core::Position &p,
              const std::string &msg) {
        warn(file, p.line, msg, p.column ? p.column : 1);
    }

    // ---- type resolution --------------------------------------------------

    std::string canonicalType(const TypeRef &t) const {
        return t.toString();
    }

    // Normalize a qualified name so `mod.Class` and `mod::Class` and
    // `mod Sub` (multi-word) all find the same registered class.
    static std::string normName(std::string name) {
        // Treat '.', spaces and :: as the same qualified-name separator and
        // collapse any run of separators to a single C++-style `::`.
        std::string out;
        bool pendingSep = false;
        for (char c : name) {
            if (c == ':' || c == '.' || c == ' ' || c == '\t') {
                pendingSep = true;
                continue;
            }
            if (pendingSep && !out.empty()) out += "::";
            pendingSep = false;
            out += c;
        }
        return out;
    }

    // Resolve a type token to a known type: typedef -> base, class -> itself.
    static std::string trimStr(const std::string &s) {
        size_t a = s.find_first_not_of(" \t");
        size_t b = s.find_last_not_of(" \t");
        return (a == std::string::npos) ? std::string() : s.substr(a, b - a + 1);
    }

    // Split `Ptr<T, int>` into base `Ptr` and args `{"T","int"}`.
    static bool splitGeneric(const std::string &tok, std::string &base,
                             std::vector<std::string> &args) {
        size_t lt = tok.find('<');
        if (lt == std::string::npos) return false;
        size_t depth = 0, rt = std::string::npos;
        for (size_t i = lt; i < tok.size(); ++i) {
            if (tok[i] == '<') depth++;
            else if (tok[i] == '>') { depth--; if (depth == 0) { rt = i; break; } }
        }
        if (rt == std::string::npos) return false;
        base = trimStr(tok.substr(0, lt));
        std::string inner = tok.substr(lt + 1, rt - lt - 1);
        // split on top-level commas
        std::string cur; int d = 0;
        for (char c : inner) {
            if (c == '<' || c == '(') d++;
            else if (c == '>' || c == ')') d--;
            if (c == ',' && d == 0) { args.push_back(trimStr(cur)); cur.clear(); }
            else cur.push_back(c);
        }
        if (!cur.empty()) args.push_back(trimStr(cur));
        return true;
    }
    static std::string stripGeneric(const std::string &tok) {
        size_t lt = tok.find('<');
        return lt == std::string::npos ? tok : trimStr(tok.substr(0, lt));
    }
    static std::string substType(const std::string &tok,
                                 const std::map<std::string, std::string> &subst) {
        if (subst.empty()) return tok;
        std::string out;
        for (size_t i = 0; i < tok.size();) {
            char c = tok[i];
            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                size_t j = i;
                while (j < tok.size() && (std::isalnum(static_cast<unsigned char>(tok[j])) || tok[j] == '_')) j++;
                std::string w = tok.substr(i, j - i);
                auto it = subst.find(w);
                out += (it != subst.end()) ? it->second : w;
                i = j;
            } else { out.push_back(c); ++i; }
        }
        return out;
    }
    static std::map<std::string, std::string> makeSubst(
        const std::vector<std::string> &params, const std::vector<std::string> &args) {
        std::map<std::string, std::string> m;
        for (size_t i = 0; i < params.size() && i < args.size(); ++i)
            m[params[i]] = args[i];
        return m;
    }

    const ClassInfo *findClass(const std::string &tok) const {
        std::string base = normName(stripGeneric(tok));
        auto it = classes.find(base);
        if (it != classes.end()) return &it->second;
        // Nested classes can be referenced by their unqualified name from
        // inside the enclosing class (or when unambiguous).
        if (base.find("::") == std::string::npos) {
            const ClassInfo *found = nullptr;
            for (const auto &kv : classes) {
                const std::string &k = kv.first;
                if (k.size() > base.size() + 2 &&
                    k.compare(k.size() - base.size() - 2, base.size() + 2,
                              "::" + base) == 0) {
                    if (found) return nullptr; // ambiguous
                    found = &kv.second;
                }
            }
            return found;
        }
        return nullptr;
    }
    const SymbolInfo *findFieldop(const std::string &type, const std::string &op) const {
        const ClassInfo *ci = findClass(type);
        if (!ci) return nullptr;
        auto it = ci->ops.find(op);
        if (it != ci->ops.end()) return &it->second;
        for (const auto &anc : ci->ancestors) {
            auto ait = classes.find(anc);
            if (ait == classes.end()) continue;
            auto x = ait->second.ops.find(op);
            if (x != ait->second.ops.end()) return &x->second;
        }
        return nullptr;
    }

    // Access control is intentionally not enforced: every member (own or
    // inherited, public/private/protected) is visible everywhere.
    const SymbolInfo *findInClass(const ClassInfo *ci, const std::string &name) const {
        if (!ci) return nullptr;
        auto it = ci->byName.find(name);
        if (it != ci->byName.end()) return it->second;
        for (const auto &anc : ci->ancestors) {
            auto ait = classes.find(anc);
            if (ait == classes.end()) continue;
            auto x = ait->second.byName.find(name);
            if (x != ait->second.byName.end()) return x->second;
        }
        return nullptr;
    }

    // Check a type spelling and its generic shape. Returns an empty string when
    // valid; otherwise a diagnostic reason. For native projects unknown C++
    // types stay allowed, but built-in container shapes and template arities are
    // still enforced.
    std::string typeSpecError(const std::string &type,
                              const std::vector<std::string> &tparams) const {
        std::string t = trimStr(type);
        for (;;) {
            bool changed = false;
            for (const char *q : {"const ", "volatile ", "struct ", "class ",
                                  "typename ", "enum "}) {
                if (t.rfind(q, 0) == 0) {
                    t = trimStr(t.substr(std::string(q).size()));
                    changed = true;
                }
            }
            if (!changed) break;
        }
        while (!t.empty() && (t.back() == '*' || t.back() == '&')) t.pop_back();
        t = trimStr(t);
        if (t.empty()) return {};

        const size_t lt = t.find('<');
        if (lt != std::string::npos) {
            std::string base;
            std::vector<std::string> args;
            if (!splitGeneric(t, base, args)) return "malformed generic type '" + type + "'";
            base = trimStr(base);
            if (base == "dict") {
                if (args.size() != 1)
                    return "dict<V> requires exactly one type argument (the key is always str)";
                std::string sub = typeSpecError(args[0], tparams);
                if (!sub.empty()) return sub;
                return {};
            }
            if (base == "arr") {
                if (args.size() != 1)
                    return "arr<T> requires exactly one type argument";
                std::string sub = typeSpecError(args[0], tparams);
                if (!sub.empty()) return sub;
                return {};
            }
            const ClassInfo *ci = findClass(base);
            if (ci) {
                if (ci->templateParams.size() != args.size())
                    return "generic class '" + ci->name + "' expects " +
                           std::to_string(ci->templateParams.size()) +
                           " type argument(s), got " + std::to_string(args.size());
                for (const auto &a : args) {
                    std::string sub = typeSpecError(a, tparams);
                    if (!sub.empty()) return sub;
                }
                return {};
            }
            if (isBuiltinType(base))
                return "type '" + base + "' does not take type arguments";
            if (hasNative) return {};
            return "unknown type '" + base + "'";
        }

        if (t == "dict")
            return "dict<V> requires a value type argument (the key is always str)";
        if (t == "arr")
            return "arr<T> requires an element type argument";

        const ClassInfo *ci = findClass(t);
        if (ci && !ci->templateParams.empty())
            return "generic class '" + ci->name + "' requires template arguments <...>";
        if (isBuiltinType(t)) return {};
        for (const auto &tp : tparams) {
            if (tp == t) return {};
            if (tp.size() > 3 && tp.compare(tp.size() - 3, 3, "...") == 0 &&
                tp.substr(0, tp.size() - 3) == t) return {};
        }
        if (findClass(t) || enumTypes.count(normName(t)) ||
            typedefs.count(normName(t))) return {};
        if (t.find('.') != std::string::npos || t.find("::") != std::string::npos) return {};
        // C-style multi-word types (unsigned long, long long, ...)
        {
            std::istringstream is(t);
            std::string w;
            bool any = false, all = true;
            while (is >> w) {
                any = true;
                if (w == "const" || w == "volatile" || w == "unsigned" ||
                    w == "signed" || w == "long" || w == "short" || w == "int" ||
                    w == "char" || w == "void" || w == "bool" || w == "double" ||
                    w == "float" || w == "struct" || w == "class" ||
                    w == "typename" || w == "enum" || w == ".") {
                    continue;
                }
                if (!isBuiltinType(w)) { all = false; break; }
            }
            if (any && all) return {};
        }
        if (hasNative) return {};
        return "unknown type '" + t + "'";
    }

    bool isKnownType(const std::string &type,
                     const std::vector<std::string> &tparams) const {
        return typeSpecError(type, tparams).empty();
    }

    void validateTypes() {
        for (const auto &s : out.symbols) {
            if (s.kind != "typedef" || s.type.empty()) continue;
            std::string e = typeSpecError(s.type, {});
            if (!e.empty())
                error(s.file, s.line, "invalid typedef '" + s.name + "': " + e);
        }
        auto declaredPack = [](const std::vector<std::string> &tp, const std::string &type) {
            for (const auto &p : tp) {
                if (p.size() > 3 && p.compare(p.size() - 3, 3, "...") == 0 &&
                    p.substr(0, p.size() - 3) == type) return true;
            }
            return false;
        };
        for (const auto &g : globals) {
            if (g.kind == "func") {
                std::vector<std::string> tp = g.templateParams;
                if (g.variadic) {
                    if (g.params.empty()) {
                        error(g.file, g.line, "variadic parameter is missing a type pack in '" +
                              g.name + "'");
                    } else if (!declaredPack(tp, g.params.back())) {
                        error(g.file, g.line, "variadic parameter type '" + g.params.back() +
                              "' must be a template type pack such as <Args...> "
                              "(use `args ...Args`; concrete types like `any` are not allowed)");
                    }
                }
                if (!g.ret.empty()) {
                    std::string e = typeSpecError(g.ret, tp);
                    if (!e.empty())
                        error(g.file, g.line, "invalid return type '" + g.ret + "' for '" +
                              g.name + "': " + e);
                }
                for (const auto &p : g.params) {
                    std::string e = typeSpecError(p, tp);
                    if (!e.empty())
                        error(g.file, g.line, "invalid parameter type '" + p + "' in '" +
                              g.name + "': " + e);
                }
            } else if (g.kind == "var" && !g.type.empty()) {
                std::string e = typeSpecError(g.type, {});
                if (!e.empty())
                    error(g.file, g.line, "invalid type '" + g.type + "' for variable '" +
                          g.name + "': " + e);
            }
        }
        for (const auto &kv : classes) {
            const ClassInfo &ci = kv.second;
            for (const auto &f : ci.vars) {
                std::string e = typeSpecError(f.type, ci.templateParams);
                if (!e.empty())
                    error(f.file, f.line, "invalid type '" + f.type + "' for field '" +
                          f.name + "' in '" + ci.name + "': " + e);
            }
            for (const auto &f : ci.funcs) {
                if (hasModifier(f.modifiers, "synthesized")) continue;
                std::vector<std::string> tp = ci.templateParams;
                tp.insert(tp.end(), f.templateParams.begin(), f.templateParams.end());
                if (f.variadic) {
                    if (f.params.empty()) {
                        error(f.file, f.line, "variadic parameter is missing a type pack in '" +
                              f.name + "'");
                    } else if (!declaredPack(tp, f.params.back())) {
                        error(f.file, f.line, "variadic parameter type '" + f.params.back() +
                              "' must be a template type pack such as <Args...> "
                              "(use `args ...Args`; concrete types like `any` are not allowed)");
                    }
                }
                if (!f.ret.empty()) {
                    std::string e = typeSpecError(f.ret, tp);
                    if (!e.empty())
                        error(f.file, f.line, "invalid return type '" + f.ret + "' for method '" +
                              f.name + "' in '" + ci.name + "': " + e);
                }
                for (const auto &p : f.params) {
                    std::string e = typeSpecError(p, tp);
                    if (!e.empty())
                        error(f.file, f.line, "invalid parameter type '" + p + "' in method '" +
                              f.name + "' of '" + ci.name + "': " + e);
                }
            }
            for (const auto &op : ci.ops) {
                const SymbolInfo &f = op.second;
                std::vector<std::string> tp = ci.templateParams;
                if (!f.ret.empty()) {
                    std::string e = typeSpecError(f.ret, tp);
                    if (!e.empty())
                        error(f.file, f.line, "invalid return type '" + f.ret +
                              "' for fieldop '" + f.name + "' in '" + ci.name + "': " + e);
                }
                for (const auto &p : f.params) {
                    std::string e = typeSpecError(p, tp);
                    if (!e.empty())
                        error(f.file, f.line, "invalid parameter type '" + p +
                              "' in fieldop '" + f.name + "' of '" + ci.name + "': " + e);
                }
            }
        }
    }

    std::string resolveType(const std::string &tok) const {
        std::string clean = tok;
        if (clean.rfind("const ", 0) == 0) clean = clean.substr(6);
        if (clean.rfind("volatile ", 0) == 0) clean = clean.substr(9);
        if (clean != tok && (isBuiltinType(clean) || classes.count(normName(clean)) ||
                             typedefs.count(normName(clean))))
            return resolveType(clean);
        auto it = typedefs.find(normName(clean));
        if (it != typedefs.end()) return it->second;
        if (isBuiltinType(tok)) return tok;
        if (enumTypes.count(normName(tok))) {
            auto eit = enumCanonical.find(normName(tok));
            return eit == enumCanonical.end() ? normName(tok) : eit->second;
        }
        if (classes.count(normName(tok))) return normName(tok);
        // Nested/local class possibly referenced without its full qualifier.
        if (const ClassInfo *ci = findClass(tok)) return ci->name;
        // generics: Ptr<int> resolves by its base class Ptr
        if (tok.find('<') != std::string::npos && findClass(tok)) return tok;

        // C++ qualified type (e.g. std::string, std::vector<int>)
        if (hasNative && (tok.find("::") != std::string::npos || tok.find(".") != std::string::npos)) {
            return tok;  // accept as-is, codegen will handle
        }

        // unknown — still valid in C++ space
        return tok;
    }

    static bool hasModifier(const std::vector<std::string> &mods,
                            const std::string &want) {
        for (const auto &m : mods) if (m == want) return true;
        return false;
    }

    static void applyMods(SymbolInfo &s, const std::vector<std::string> &mods) {
        s.modifiers = mods;
        for (const auto &m : mods) {
            if (m == "wait") s.isWait = true;
            else if (m == "unwait") s.isUnwait = true;
            else if (m == "temp") { s.isTemp = true; s.storage = "temp"; }
            else if (m == "stack") { s.isStack = true; s.storage = "stack"; }
            else if (m == "heap") { s.isHeap = true; s.storage = "heap"; }
            else if (m == "static") { s.isStaticStorage = true; s.storage = "static"; }
            else if (m == "const") s.isConst = true;
            else if (m == "abstract") s.isAbstract = true;
        }
    }
    static size_t requiredParams(const std::vector<ExprPtr> &defaults) {
        size_t n = 0;
        for (const auto &d : defaults) if (!d) n++;
        return n;
    }

    // ---- declaration collection -------------------------------------------

    void declareVar(SymbolInfo v, bool isGlobal) {
        (void)isGlobal;
        out.symbols.push_back(v);
    }

    void collectDecl(const std::shared_ptr<Decl> &d, const std::string &file,
                     const std::string &qual = "", bool native = false) {
        if (!d) return;
        if (native) hasNative = true;
        if (hasModifier(d->modifiers, "temp")) {
            error(file, d->pos,
                  "modifier 'temp' is only allowed on fields inside a struct or class");
        }
        const std::string qname =
            qual.empty() ? d->name : (qual + "::" + d->name);
        switch (d->kind) {
            case Decl::TYPEDEF: {
                std::string base = canonicalType(d->aliasType);
                auto it = typedefs.find(normName(qname));
                if (it != typedefs.end() && it->second != base) {
                    error(file, d->pos, "redefinition of typedef '" + d->name + "'");
                } else if (it == typedefs.end()) {
                    typedefs[normName(qname)] = base;
                    builtins.insert(normName(qname));
                }
                SymbolInfo s{d->name, base, "typedef", file, d->pos.line, false, true, {}, "", true, native};
                out.symbols.push_back(s);
                return;
            }
            case Decl::TEMPLATE: {
                std::string tname = qname.empty() ? d->name : qname;
                builtins.insert(tname);
                for (const auto &inner : d->nested) {
                    collectDecl(inner, file, qual, native);
                }
                return;
            }
            case Decl::CLASS:
            case Decl::STRUCT: {
                const std::string key = normName(qname);
                if (classes.count(key)) {
                    error(file, d->pos, "duplicate class/struct '" + d->name + "'");
                    return;
                }
                ClassInfo ci;
                ci.name = key;
                ci.file = file;
                ci.line = d->pos.line;
                ci.templateParams = d->templateParams;
                ci.decl = d;
                ci.native = native;
                ci.modifiers = d->modifiers;
                for (const auto &b : d->bases) {
                    ci.directBases.push_back(normName(b));
                }
                for (const auto &m : d->members) {
                    if (!m) continue;
                    SymbolInfo si;
                    si.name = m->name;
                    if (m->isOperator && si.name.empty())
                        si.name = "operator" + m->operatorString;
                    si.file = file;
                    si.line = m->pos.line;
                    si.outer = true;
                    si.native = native;
                    applyMods(si, m->modifiers);
                    if ((m->kind == Decl::FUNCTION || m->kind == Decl::OPERATOR) &&
                        hasModifier(m->modifiers, "temp")) {
                        error(file, m->pos,
                              "modifier 'temp' is only allowed on fields, not on methods");
                    }
                    if (m->kind == Decl::FUNCTION && hasModifier(m->modifiers, "abstract") &&
                        m->body) {
                        error(file, m->pos,
                              "abstract method '" + m->name + "' cannot have a body");
                    }
                    if (m->kind == Decl::FUNCTION) {
                        si.kind = "func";
                        si.ret = canonicalType(m->ret);
                        for (const auto &p : m->params) si.params.push_back(canonicalType(p.first));
                        si.templateParams = m->templateParams;
                        si.variadic = m->variadic;
                        si.minParams = m->variadic
                            ? (si.params.empty() ? 0 : si.params.size() - 1)
                            : (m->defaultArgs.empty()
                                ? si.params.size() : requiredParams(m->defaultArgs));
                        bool duplicate = false;
                        for (const auto &f : ci.funcs) {
                            if (!native && f.name == si.name && f.params == si.params) {
                                error(file, m->pos,
                                      "duplicate method '" + si.name + "(" +
                                      joinTypes(si.params) + ")' in '" + d->name + "'");
                                duplicate = true;
                                break;
                            }
                        }
                        if (!duplicate) ci.funcs.push_back(si);
                    } else if (m->kind == Decl::VARIABLE) {
                        si.kind = "field";
                        si.type = canonicalType(m->ret);
                        si.hasInitializer = static_cast<bool>(m->initExpr);
                        if (m->ret.isConst) si.isConst = true;
                        if (hasModifier(m->modifiers, "const")) si.isConst = true;
                        bool duplicate = false;
                        for (const auto &v : ci.vars) {
                            if (!native && v.name == si.name) {
                                error(file, m->pos,
                                      "duplicate field '" + si.name + "' in '" + d->name + "'");
                                duplicate = true;
                                break;
                            }
                        }
                        if (!duplicate) {
                            ci.vars.push_back(si);
                            if (si.isWait) ci.waitFields.push_back(m->name);
                            if (si.isUnwait) ci.unwaitFields.push_back(m->name);
                        }
                    } else if (m->kind == Decl::OPERATOR) {
                        si.kind = "op";
                        si.name = m->operatorString;
                        si.ret = canonicalType(m->ret);
                        for (const auto &p : m->params) si.params.push_back(canonicalType(p.first));
                        si.variadic = m->variadic;
                        si.minParams = m->variadic
                            ? (si.params.empty() ? 0 : si.params.size() - 1)
                            : requiredParams(m->defaultArgs);
                        auto existing = ci.ops.find(m->operatorString);
                        if (!native && existing != ci.ops.end() && existing->second.params == si.params) {
                            error(file, m->pos,
                                  "duplicate fieldop '" + m->operatorString + "' in '" +
                                  d->name + "' with the same parameter types");
                        } else {
                            ci.ops[m->operatorString] = si;
                            FieldOpInfo fo;
                            fo.className = key;
                            fo.op = m->operatorString;
                            fo.ret = si.ret;
                            fo.params = si.params;
                            out.fieldOps.push_back(fo);
                        }
                    }
                    if (si.kind == "field" || si.kind == "func") {
                        SymbolInfo q = si;
                        q.name = key + "::" + m->name;
                        out.symbols.push_back(q);
                    } else if (si.kind == "op") {
                        SymbolInfo q = si;
                        q.name = key + "::fieldop " + si.name;
                        out.symbols.push_back(q);
                    }
                }
                ci.rebuild();
                classes[key] = std::move(ci);
                builtins.insert(key);
                builtins.insert(d->name);   // unqualified alias too
                SymbolInfo s{d->name, key, (d->kind == Decl::CLASS ? "class" : "struct"),
                             file, d->pos.line, false, true, {}, "", true, native};
                out.symbols.push_back(s);
                // Nested class/struct/enum declarations inside this class.
                for (const auto &m : d->members) {
                    if (!m) continue;
                    if (m->kind == Decl::CLASS || m->kind == Decl::STRUCT ||
                        m->kind == Decl::ENUM)
                        collectDecl(m, file, key, native);
                }
                return;
            }
            case Decl::ENUM: {
                const std::string ekey = normName(qname);
                enumTypes.insert(ekey);
                if (!d->name.empty()) enumTypes.insert(d->name);
                enumCanonical[ekey] = ekey;
                if (!d->name.empty() && !enumCanonical.count(d->name))
                    enumCanonical[d->name] = ekey;
                builtins.insert(ekey);
                if (!d->name.empty()) builtins.insert(d->name);
                for (size_t i = 0; i < d->enumItems.size(); ++i) {
                    const std::string &item = d->enumItems[i];
                    if (item.empty()) continue;
                    SymbolInfo s;
                    s.name = ekey + "::" + item;
                    s.kind = "var";
                    s.type = ekey;
                    s.file = file;
                    s.line = d->pos.line;
                    s.outer = true;
                    s.native = native;
                    s.isStatic = true;
                    globals.push_back(s);
                    out.symbols.push_back(s);
                    if (ekey != d->name) {
                        SymbolInfo alias = s;
                        alias.name = d->name + "::" + item;
                        alias.type = d->name;
                        globals.push_back(alias);
                        out.symbols.push_back(alias);
                    }
                }
                SymbolInfo es{d->name, ekey, "enum", file, d->pos.line, false, true,
                              {}, "", true, native};
                out.symbols.push_back(es);
                return;
            }
            case Decl::FUNCTION: {
                SymbolInfo s;
                s.name = qname.empty() ? d->name : qname;
                s.kind = "func";
                s.file = file;
                s.line = d->pos.line;
                s.ret = canonicalType(d->ret);
                for (const auto &p : d->params) s.params.push_back(canonicalType(p.first));
                s.outer = true;
                s.native = native;
                s.templateParams = d->templateParams;
                s.variadic = d->variadic;
                s.minParams = d->variadic
                    ? (s.params.empty() ? 0 : s.params.size() - 1)
                    : (d->defaultArgs.empty()
                        ? s.params.size() : requiredParams(d->defaultArgs));
                applyMods(s, d->modifiers);
                // one code space: check duplicates against BOTH Ely and native
                for (const auto &prev : globals) {
                    if (prev.kind != "func") continue;
                    if (normName(prev.name) != normName(s.name)) continue;
                    if (prev.params == s.params) {
                        // Ely + native identities with bodies both defined
                        // would be a real duplicate; declaration+definition
                        // pairs (Ely arr) are fine.
                        error(file, d->pos,
                              "duplicate function '" + s.name + "(" + joinTypes(s.params) +
                              ")' — previously declared at " + pos(prev.file, prev.line) +
                              (prev.native ? " [native]" : "") +
                              " (overloads must differ in parameter types)");
                        return;
                    }
                }
                globals.push_back(s);
                out.symbols.push_back(s);
                return;
            }
            case Decl::VARIABLE: {
                SymbolInfo s;
                s.name = qname.empty() ? d->name : qname;
                s.kind = "var";
                s.file = file;
                s.line = d->pos.line;
                s.isStatic = !d->ret.empty();
                s.type = d->ret.empty() ? "any" : canonicalType(d->ret);
                s.duckTyped = d->ret.empty();
                s.hasInitializer = static_cast<bool>(d->initExpr);
                s.isConst = d->ret.isConst || hasModifier(d->modifiers, "const");
                s.outer = true;
                s.native = native;
                applyMods(s, d->modifiers);
                globals.push_back(s);
                out.symbols.push_back(s);
                return;
            }
            case Decl::NAMESPACE:
                for (const auto &m : d->nested)
                    collectDecl(m, file, qname, native);
                return;
            case Decl::EXTERN_BLOCK:
                for (const auto &m : d->nested)
                    collectDecl(m, file, qual, native);
                return;
            default:
                return;   // using/include/enum/template — not semantic core
        }
    }

    static std::string joinTypes(const std::vector<std::string> &v) {
        std::string s;
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s += ", ";
            s += v[i];
        }
        return s;
    }

    // Auto-detect methods that override a base-class method (same name and
    // parameter types). Marks the AST declaration and the symbol table flag
    // so codegen can emit `override`/vtable entries.
    void markOverrides() {
        for (auto &kv : classes) {
            ClassInfo &ci = kv.second;
            if (!ci.decl || ci.native) continue;
            for (auto &m : ci.decl->members) {
                if (!m || m->kind != Decl::FUNCTION || m->isCtor ||
                    m->isDtor || m->isOperator || m->name.empty())
                    continue;
                std::vector<std::string> params;
                for (const auto &p : m->params) params.push_back(canonicalType(p.first));
                bool overridden = false;
                for (const auto &anc : ci.ancestors) {
                    auto ait = classes.find(anc);
                    if (ait == classes.end()) continue;
                    for (const auto &bf : ait->second.funcs) {
                        if (bf.name != m->name || bf.params != params) continue;
                        if (hasModifier(bf.modifiers, "static")) continue;
                        if (hasModifier(bf.modifiers, "sealed")) {
                            error(ci.file, m->pos,
                                  "cannot override sealed method '" + m->name + "' of '" + anc + "'");
                        }
                        overridden = true;
                    }
                }
                if (!overridden) continue;
                m->isOverride = true;
                for (auto &f : ci.funcs) {
                    if (f.name == m->name && f.params == params) {
                        f.isOverride = true;
                        break;
                    }
                }
                for (auto &s : out.symbols) {
                    if (s.kind == "func" && s.name == ci.name + "::" + m->name)
                        s.isOverride = true;
                }
            }
        }
    }

    void validateClassContracts() {
        for (const auto &kv : classes) {
            const ClassInfo &ci = kv.second;
            if (ci.native) continue;
            // Every field must be initialized: either default/initializer or
            // a `wait` constructor argument.
            for (const auto &f : ci.vars) {
                if (f.isStaticStorage) continue;
                if (f.isWait && f.isUnwait) {
                    error(f.file, f.line,
                          "field '" + f.name + "' in '" + ci.name +
                          "' cannot be both 'wait' and 'unwait'");
                }
                if (f.isUnwait) {
                    const SymbolInfo *baseWait = nullptr;
                    for (const auto &anc : ci.ancestors) {
                        auto ait = classes.find(anc);
                        if (ait == classes.end()) continue;
                        for (const auto &bv : ait->second.vars) {
                            if (bv.name == f.name && bv.isWait) {
                                baseWait = &bv;
                                break;
                            }
                        }
                        if (baseWait) break;
                    }
                    if (!baseWait) {
                        error(f.file, f.line,
                              "'unwait' field '" + f.name + "' in '" + ci.name +
                              "' must redeclare a 'wait' field of a base class");
                    } else if (resolveType(f.type) != resolveType(baseWait->type)) {
                        error(f.file, f.line,
                              "'unwait' field '" + f.name + "' in '" + ci.name +
                              "' has type '" + f.type + "', expected base wait type '" +
                              baseWait->type + "'");
                    }
                }
                if (!f.isWait && !f.hasInitializer) {
                    const std::string rt = resolveType(f.type);
                    const bool defaultConstructible =
                        rt.rfind("arr<", 0) == 0 || rt.rfind("dict<", 0) == 0 ||
                        rt.rfind("Ptr<", 0) == 0;
                    if (!defaultConstructible)
                        error(f.file, f.line,
                              "field '" + f.name + "' in '" + ci.name +
                              "' must be initialized (or declared 'wait')");
                }
            }
            const bool isAbstractClass = hasModifier(ci.modifiers, "abstract");
            for (const auto &f : ci.funcs) {
                if (f.isAbstract && !isAbstractClass) {
                    error(f.file, f.line,
                          "class '" + ci.name + "' declares abstract method '" + f.name +
                          "' but is not marked abstract");
                }
            }
            if (!isAbstractClass) {
                for (const auto &anc : ci.ancestors) {
                    auto ait = classes.find(anc);
                    if (ait == classes.end() || ait->second.native) continue;
                    for (const auto &bf : ait->second.funcs) {
                        if (!bf.isAbstract) continue;
                        bool implemented = false;
                        for (const auto &df : ci.funcs) {
                            if (df.name == bf.name && df.params == bf.params &&
                                !df.isAbstract) { implemented = true; break; }
                        }
                        if (!implemented) {
                            error(ci.file, ci.line,
                                  "concrete class '" + ci.name +
                                  "' must implement abstract method '" + bf.name + "' from '" +
                                  anc + "'");
                        }
                    }
                }
            }
        }
    }

    void recordCall(const std::string &callee) {
        if (!currentFx) return;
        currentFx->calls.push_back(callee);
        out.callGraph.push_back({currentFunction, callee});
        if (callee == "send" || callee == "call") currentFx->hasIO = true;
    }

    bool isDictType(const std::string &raw) const {
        std::string t = raw;
        while (!t.empty() && (t.back() == '*' || t.back() == '&')) t.pop_back();
        if (t.rfind("const ", 0) == 0) t = t.substr(6);
        if (t.rfind("volatile ", 0) == 0) t = t.substr(9);
        t = t.substr(0, t.find('<'));
        return t == "dict";
    }



    static bool splitContainerType(const std::string &raw, std::string &base,
                                   std::vector<std::string> &args) {
        std::string t = trimStr(raw);
        for (const char *q : {"const ", "volatile "}) {
            if (t.rfind(q, 0) == 0) t = trimStr(t.substr(std::string(q).size()));
        }
        while (!t.empty() && (t.back() == '*' || t.back() == '&')) t.pop_back();
        if (t.find('<') == std::string::npos) return false;
        return splitGeneric(t, base, args);
    }

    // dict<V>: the key is always str; returns V (empty when not a dict).
    std::string dictValueType(const std::string &raw) const {
        std::string base;
        std::vector<std::string> args;
        if (!splitContainerType(raw, base, args)) return {};
        if (trimStr(base) != "dict" || args.size() != 1) return {};
        return args[0];
    }

    // arr<T>: returns T (empty when not an array).
    std::string arrElementType(const std::string &raw) const {
        std::string base;
        std::vector<std::string> args;
        if (!splitContainerType(raw, base, args)) return {};
        if (trimStr(base) != "arr" || args.size() != 1) return {};
        return args[0];
    }

    bool isPrimitiveTransferType(const std::string &raw) const {
        std::string t = raw;
        while (!t.empty() && (t.back() == '*' || t.back() == '&')) t.pop_back();
        if (t.rfind("const ", 0) == 0) t = t.substr(6);
        if (t.rfind("volatile ", 0) == 0) t = t.substr(9);
        return isNumType(t) || t == "bool" || t == "char";
    }

    void propagateEffects() {
        std::map<std::string, const FunctionEffects*> byName;
        for (const auto &fx : out.functionEffects) byName[fx.name] = &fx;
        bool changed = true;
        size_t guard = 0;
        while (changed && guard++ < 64) {
            changed = false;
            for (auto &fx : out.functionEffects) {
                for (const auto &call : fx.calls) {
                    auto it = byName.find(call);
                    if (it == byName.end()) continue;
                    const FunctionEffects *callee = it->second;
                    if (callee == &fx) continue;
                    auto merge = [&](bool &dst, bool src) {
                        if (src && !dst) { dst = true; changed = true; }
                    };
                    merge(fx.readsGlobals, callee->readsGlobals);
                    merge(fx.writesGlobals, callee->writesGlobals);
                    merge(fx.hasIO, callee->hasIO);
                    merge(fx.hasRaise, callee->hasRaise);
                    merge(fx.hasNative, callee->hasNative);
                }
            }
        }
    }

    // ---- per-function analysis --------------------------------------------

    struct LocalScope {
        // Lexical block scopes: scopes[0] is the function parameter scope,
        // every `{ ... }` pushes a nested one.
        std::vector<std::map<std::string, SymbolInfo>> scopes;
        std::string currentClass;   // when analyzing a method
        std::string returnType;
        int loopDepth = 0;
        bool constMethod = false;
        std::vector<std::string> templateParams;
        std::map<std::pair<std::string, std::string>, int> dictAccessCount;
        const ClassInfo *cls = nullptr;

        LocalScope() { scopes.emplace_back(); }
        void push() { scopes.emplace_back(); }
        void pop() { if (scopes.size() > 1) scopes.pop_back(); }
        SymbolInfo *find(const std::string &name) {
            for (size_t i = scopes.size(); i-- > 0;) {
                auto it = scopes[i].find(name);
                if (it != scopes[i].end()) return &it->second;
            }
            return nullptr;
        }
        SymbolInfo *findCurrent(const std::string &name) {
            if (scopes.empty()) return nullptr;
            auto it = scopes.back().find(name);
            return it == scopes.back().end() ? nullptr : &it->second;
        }
        bool declare(const SymbolInfo &s) {
            auto &cur = scopes.back();
            if (cur.count(s.name)) return false;
            cur[s.name] = s;
            return true;
        }
    };

    bool noteVar(LocalScope &scope, std::string name, std::string type,
                 const std::string &file, size_t line, bool duck,
                 const std::string &storage = "stack") {
        SymbolInfo s{name, type, "var", file, line, duck, false, {}, "", false};
        s.storage = storage;
        return scope.declare(s);
    }

    const SymbolInfo *findGlobal(const std::string &name) const {
        for (const auto &g : globals) {
            if (g.name == name) return &g;
        }
        return nullptr;
    }

    // Dict-only repeated-access detection: same dict variable + same field/
    // method seen more than once (or accessed inside a loop) -> mark the
    // member expression as `cached` for the code generator.
    void noteDictAccess(const Expr &memberExpr, LocalScope &scope) {
        if (memberExpr.kind != Expr::MEMBER || memberExpr.members.empty() ||
            !memberExpr.base || memberExpr.base->kind != Expr::IDENT)
            return;
        const std::string &var = memberExpr.base->text;
        std::string type;
        if (SymbolInfo *v = scope.find(var)) type = v->type;
        else if (const SymbolInfo *g = findGlobal(var)) type = g->type;
        else return;
        if (!isDictType(type)) return;
        const auto key = std::make_pair(var, memberExpr.members.front());
        const int count = ++scope.dictAccessCount[key];
        if ((count >= 2 || scope.loopDepth > 0) && !memberExpr.isCached) {
            memberExpr.isCached = true;
            out.cachedAccesses++;
        }
    }

    void checkLiteralValue(const std::string &expected, const ExprPtr &v,
                           LocalScope &scope, const std::string &file,
                           const ::Elica::Core::Position &pos) {
        if (!v) return;
        const std::string exp = resolveType(expected);
        if (v->kind == Expr::DICT_LIT) {
            const std::string vtype = dictValueType(exp);
            if (!vtype.empty()) {
                for (const auto &kv : v->dictItems) {
                    std::string kt = kv.first ? inferExpr(*kv.first, scope, file) : "any";
                    if (kt != "str" && kt != "any" && resolveType(kt) != "str")
                        error(file, v->pos, "dict key must be 'str' (got '" + kt + "')");
                    checkLiteralValue(vtype, kv.second, scope, file, pos);
                }
                return;
            }
        } else if (v->kind == Expr::ARRAY_LIT) {
            const std::string etype = arrElementType(exp);
            if (!etype.empty()) {
                for (const auto &item : v->arrayItems)
                    checkLiteralValue(etype, item, scope, file, pos);
                return;
            }
        }
        const std::string vt = inferExpr(*v, scope, file);
        if (!coerce(vt, resolveType(expected), file, pos.line))
            error(file, pos, "cannot use '" + vt + "' as '" + expected +
                  "' in collection literal");
    }

    std::string inferLiteralWithExpected(const std::string &expected,
                                         const ExprPtr &lit, LocalScope &scope,
                                         const std::string &file,
                                         const ::Elica::Core::Position &pos) {
        if (!lit) return "any";
        const std::string exp = resolveType(expected);
        if (lit->kind == Expr::DICT_LIT) {
            const std::string vtype = dictValueType(exp);
            if (vtype.empty() && !arrElementType(exp).empty()) {
                error(file, lit->pos, "array literal cannot initialize '" + expected + "'");
                return "any";
            }
            for (const auto &kv : lit->dictItems) {
                std::string kt = kv.first ? inferExpr(*kv.first, scope, file) : "any";
                if (kt != "str" && kt != "any" && resolveType(kt) != "str")
                    error(file, lit->pos, "dict key must be 'str' (got '" + kt + "')");
                if (!vtype.empty()) checkLiteralValue(vtype, kv.second, scope, file, pos);
                else if (kv.second) (void)inferExpr(*kv.second, scope, file);
            }
            return vtype.empty() ? "any" : ("dict<" + vtype + ">");
        }
        if (lit->kind == Expr::ARRAY_LIT) {
            const std::string etype = arrElementType(exp);
            if (etype.empty() && !dictValueType(exp).empty()) {
                error(file, lit->pos, "dict literal cannot initialize '" + expected + "'");
                return "any";
            }
            for (const auto &v : lit->arrayItems) {
                if (!etype.empty()) checkLiteralValue(etype, v, scope, file, pos);
                else if (v) (void)inferExpr(*v, scope, file);
            }
            return etype.empty() ? "any" : ("arr<" + etype + ">");
        }
        return inferExpr(*lit, scope, file);
    }

    // Build a `NS::name` / `a::b::c` path from a dotted member expression.
    // Returns "" when the expression is not a pure qualified name (e.g. this.x
    // or a call chain).
    static std::string qualifiedPath(const Expr &e) {
        if (e.kind == Expr::IDENT) return e.text;
        if (e.kind == Expr::MEMBER && !e.members.empty() && e.base) {
            const std::string base = qualifiedPath(*e.base);
            if (base.empty()) return {};
            return base + "::" + e.members.front();
        }
        return {};
    }

    // Storage location of a value expression (for stack/heap compatibility).
    std::string exprStorage(const Expr &e, LocalScope &scope, const std::string &file) {
        if (e.kind == Expr::IDENT) {
            if (SymbolInfo *v = scope.find(e.text)) return v->storage;
            if (const SymbolInfo *g = findGlobal(e.text)) return g->storage;
            return "";
        }
        if (e.kind == Expr::MEMBER && !e.members.empty() && e.base) {
            // Qualified enum item / namespace constant: not a runtime object
            // field, so don't try to type-check its type-name base as a value.
            const std::string qp = qualifiedPath(e);
            if (!qp.empty() && (findGlobal(qp) || findGlobal(normName(qp))))
                return "";
            std::string bt;
            if (e.base->kind == Expr::IDENT) {
                if (SymbolInfo *bv = scope.find(e.base->text)) bt = bv->type;
                else if (const SymbolInfo *bg = findGlobal(e.base->text)) bt = bg->type;
                else bt = inferExpr(*e.base, scope, file);
            } else {
                bt = inferExpr(*e.base, scope, file);
            }
            if (const ClassInfo *ci = findClass(bt)) {
                if (const SymbolInfo *fm = findInClass(ci, e.members.front()))
                    return fm->storage;
            }
            return "";
        }
        // `new` produces a GC reference that can be stored in a stack binding;
        // literals/temporaries have no explicit location.
        return "";
    }

    void checkLocationAssign(const std::string &targetName, const std::string &targetStore,
                             const std::string &valueStore, const std::string &file,
                             const ::Elica::Core::Position &pos) {
        // heap = stack is allowed as an implicit move (source is invalidated
        // by the caller). stack = heap is forbidden: heap values are shared
        // across the whole thread and cannot be moved onto the stack.
        if (targetStore == "stack" && valueStore == "heap") {
            error(file, pos,
                  "cannot assign a shared heap value to stack variable '" + targetName +
                  "' (heap is thread-shared; heap = stack is the allowed move direction)");
        }
    }

    void invalidateHeapToken(LocalScope &scope, SymbolInfo &v,
                             const std::string &name, const std::string &file,
                             const ::Elica::Core::Position &pos) {
        if (!v.gcManaged) {
            error(file, pos, "cannot free '" + name + "': value is not a GC-heap allocation");
            return;
        }
        if (v.freed) {
            error(file, pos, "double free / use after free: '" + name + "' is already freed");
            return;
        }
        const int token = v.gcToken;
        for (auto &sc : scope.scopes) {
            for (auto &kv : sc) {
                if (kv.second.gcManaged && kv.second.gcToken == token)
                    kv.second.freed = true;
            }
        }
        v.freed = true;
    }

    // ---- inheritance (linear ancestor vector, not a bitmask) ---------------

    // is B an ancestor of A (A derives from B, possibly transitively)?
    bool isAncestor(const std::string &A, const std::string &B) const {
        if (A == B) return true;
        auto it = classes.find(normName(A));
        if (it == classes.end()) return false;
        for (const auto &a : it->second.ancestors) {
            if (a == normName(B)) return true;
        }
        return false;
    }

    // Flatten the full chain of a class into `ancestors` (direct parents
    // first, then their own parents, order-preserving; cycles guarded).
    void buildAncestryFor(const std::string &name) {
        auto it = classes.find(name);
        if (it == classes.end() || it->second.ancestryBuilt) return;
        ClassInfo &ci = it->second;
        ci.ancestryBuilt = true;

        std::vector<std::string> result;
        std::set<std::string> seen;
        seen.insert(name);

        // DFS over direct bases
        std::function<void(const std::string &)> visit = [&](const std::string &cur) {
            auto cit = classes.find(cur);
            if (cit == classes.end()) return;
            for (const auto &parent : cit->second.directBases) {
                if (!classes.count(parent)) continue;       // extern/native base? keep name
                if (seen.count(parent)) continue;           // cycle guard
                seen.insert(parent);
                visit(parent);                               // parent's chain first
                result.push_back(parent);                    // then the parent itself
            }
        };
        visit(name);
        ci.ancestors = std::move(result);
    }

    void buildAllAncestry() {
        // validate base classes before flattening
        for (const auto &kv : classes) {
            for (const auto &base : kv.second.directBases) {
                if (base == kv.first) {
                    error(kv.second.file, kv.second.line,
                          "class '" + kv.first + "' cannot inherit from itself");
                } else if (classes.count(base)) {
                    if (hasModifier(classes.at(base).modifiers, "sealed")) {
                        error(kv.second.file, kv.second.line,
                              "cannot inherit from sealed class '" + base + "'");
                    }
                } else if (!hasNative && !typedefs.count(base)) {
                    error(kv.second.file, kv.second.line,
                          "unknown base class '" + base + "' of '" + kv.first + "'");
                }
            }
        }
        // build the flattened chains lazily for every class
        for (auto &kv : classes) buildAncestryFor(kv.first);
        // fill the report
        for (const auto &kv : classes) {
            InheritanceInfo ii;
            ii.name = kv.first;
            ii.directBases = kv.second.directBases;
            ii.ancestors = kv.second.ancestors;
            out.inheritance.push_back(std::move(ii));
        }
    }

    // ---- smart type conversions --------------------------------------------

    // Try to convert `from` to `to`. Records the conversion for the codegen
    // and returns true when it is legal (any is compatible with everything).
    bool coerce(const std::string &from, const std::string &to,
                const std::string &file, size_t line) {
        if (to == "any" || from == "any") {
            return true;
        }
        
        const std::string fn = resolveType(normName(from));
        const std::string tn = resolveType(normName(to));
        
        if (fn == tn) return true;
        
        // str is an alias for the native string type
        if ((fn == "str" && classes.count(tn)) || (tn == "str" && classes.count(fn))) {
            return true;
        }
        
        // numeric widening
        if (isNumType(from) && isNumType(to)) {
            out.conversions.push_back(TypeConversion{from, to, "numeric", file, line});
            return true;
        }
        
        // upcast: derived -> ancestor
        if (isAncestor(from, to)) {
            out.conversions.push_back(TypeConversion{from, to, "upcast", file, line});
            return true;
        }
        
        // downcast: ancestor -> derived
        if (isAncestor(to, from)) {
            out.conversions.push_back(TypeConversion{from, to, "downcast", file, line});
            return true;
        }
        
        return false;
    }

    void recordVarType(const std::string &file, const std::string &name,
                       const std::string &type) {
        out.variableTypes.emplace_back(file + "::" + name, type);
    }

    std::string checkCall(const std::string &rawName, const std::vector<ExprPtr> &args,
                          LocalScope &scope, const std::string &file,
                          const ::Elica::Core::Position &pos) {
        // compute actual argument types
        std::vector<std::string> actuals;
        for (const auto &a : args) actuals.push_back(inferExpr(*a, scope, file));

        // Calling a lambda stored in an `auto` local: the C++ backend checks
        // the real signature, semantic keeps the result open.
        if (const SymbolInfo *lv = scope.find(rawName)) {
            if (lv->type == "lambda") return "any";
        }

        // Generic call: `foo<int>(x)` / `Ptr<T>(x)` — split base + template args.
        std::string baseName, dummy;
        std::vector<std::string> targs;
        const bool genericCall = splitGeneric(rawName, baseName, targs);
        const std::string lookupName = genericCall ? baseName : rawName;
        if (genericCall) {
            bool badTypeArgs = false;
            for (const auto &ta : targs) {
                std::string te = typeSpecError(ta, scope.templateParams);
                if (!te.empty()) {
                    error(file, pos, "invalid type argument '" + ta + "' for '" +
                          rawName + "': " + te);
                    badTypeArgs = true;
                }
            }
            if (badTypeArgs) return "any";
        }
        // Built-in runtime functions.
        if (rawName == "except" || rawName == "send" || rawName == "call" ||
            rawName == "free" || rawName == "getThread" || rawName == "freeze" ||
            rawName == "cook")
            return "any";

        // Constructor call of a generic/non-generic class: `Ptr<T>(obj)`.
        if (const ClassInfo *ci = findClass(lookupName)) {
            bool genericBad = false;
            if (!ci->templateParams.empty()) {
                if (!genericCall || targs.size() != ci->templateParams.size()) {
                    error(file, pos, "generic class '" + ci->name + "' expects " +
                          std::to_string(ci->templateParams.size()) +
                          " type argument(s)");
                    genericBad = true;
                }
            } else if (genericCall && !targs.empty()) {
                error(file, pos, "class '" + ci->name + "' is not generic");
                genericBad = true;
            }
            if (hasModifier(ci->modifiers, "abstract")) {
                error(file, pos, "cannot instantiate abstract class '" + ci->name + "'");
            }
            // If a constructor/method with the class name exists, check arity/params.
            const SymbolInfo *ctor = nullptr;
            for (const auto &f : ci->funcs) {
                if (f.name == stripGeneric(normName(lookupName))) { ctor = &f; break; }
            }
            if (ctor && (actuals.size() > ctor->params.size() || actuals.size() < ctor->minParams)) {
                error(file, pos, "constructor '" + ci->name + "' expects " +
                      std::to_string(ctor->minParams) + ".." +
                      std::to_string(ctor->params.size()) + " args, got " +
                      std::to_string(actuals.size()));
            } else if (ctor && !genericBad) {
                auto subst = makeSubst(ci->templateParams, targs);
                for (size_t i = 0; i < actuals.size(); ++i) {
                    std::string expected = substType(resolveType(ctor->params[i]), subst);
                    if (!coerce(actuals[i], expected, file, pos.line)) {
                        error(file, pos, "cannot pass '" + actuals[i] + "' as '" +
                              ctor->params[i] + "' to constructor '" + ci->name + "'");
                    }
                }
            }
            if (genericCall && args.empty() && !ci->templateParams.empty()) {
                // e.g. `Ptr<T>` used without args is a type, not a call; still ok
            }
            // instantiate return type with the class template args
            auto subst = makeSubst(ci->templateParams, targs);
            return substType(normName(rawName), subst);
        }

        // gather candidate signatures (globals + class methods via `this` too)
        std::vector<const SymbolInfo*> cands;
        for (const auto &g : globals) {
            if (g.kind == "func" && g.name == lookupName) cands.push_back(&g);
        }
        if (cands.empty()) {
            // maybe a class method via current class (this.xxx())
            if (scope.cls) {
                const SymbolInfo *m = findInClass(scope.cls, lookupName);
                if (m && m->kind == "func") cands.push_back(m);
            }
        }
        if (cands.empty()) {
            // one code space: an unresolved call may be a native C++ symbol
            // (no extern needed); accept with a warning and unknown type.
            if (hasNative) {
                warn(file, pos, "call to '" + rawName +
                     "' not declared in Ely — assumed native C++ symbol (one code space), type unknown");
                return "any";
            }
            error(file, pos, "call to undeclared function '" + rawName + "'");
            return "any";
        }

        // exact match first; wrong types are accepted if a smart conversion exists
        const SymbolInfo *best = nullptr;
        std::map<std::string, std::string> bestSubst;
        for (const SymbolInfo *c : cands) {
            const size_t fixed = c->variadic && !c->params.empty() ? c->params.size() - 1 : c->params.size();
            if (actuals.size() < c->minParams || (!c->variadic && actuals.size() > c->params.size())) continue;
            const bool cHasPack = std::any_of(c->templateParams.begin(), c->templateParams.end(),
                [](const std::string &p) {
                    return p.size() > 3 && p.compare(p.size() - 3, 3, "...") == 0;
                });
            if (cHasPack) {
                // C++-style deduction: print("a", 1, true) infers Args...
                if (genericCall && !targs.empty() && targs.size() != c->templateParams.size()) continue;
            } else if (!c->templateParams.empty()) {
                if (!genericCall || targs.size() != c->templateParams.size()) continue;
            } else if (genericCall && !targs.empty()) {
                // non-template called with template args: not a match
                continue;
            }
            auto subst = makeSubst(c->templateParams, targs);
            bool ok = true;
            for (size_t i = 0; i < actuals.size(); ++i) {
                if (c->variadic && i >= fixed) continue; // type pack is unconstrained
                const size_t pi = i;
                if (pi >= c->params.size()) { ok = false; break; }
                std::string expected = substType(resolveType(c->params[pi]), subst);
                if (expected != "any" && actuals[i] != "any"
                    && !coerce(actuals[i], expected, file, pos.line)) {
                    ok = false;
                    break;
                }
            }
            if (ok) { best = c; bestSubst = std::move(subst); break; }
        }
        if (!best) {
            bool arity = false;
            for (const SymbolInfo *c : cands) {
                const size_t fixed = c->variadic && !c->params.empty() ? c->params.size() - 1 : c->params.size();
                if (actuals.size() < c->minParams ||
                    (!c->variadic && actuals.size() > c->params.size())) {
                    (void)fixed;
                    arity = true;
                    break;
                }
            }
            std::string want = "(" + joinTypes(cands[0]->params) + ")";
            if (cands.size() > 1) want += " (overloads available)";
            error(file, pos, "no matching overload for '" + rawName + want +
                  "' with args (" + joinTypes(actuals) + ")" + (arity ? " (wrong arg count)" : ""));
            return cands[0]->ret;
        }
        return substType(best->ret, bestSubst);
    }

    void analyzeExpr(const Expr &e, LocalScope &scope, const std::string &file) {
        (void)inferExpr(e, scope, file);
    }

    std::string inferExpr(const Expr &e, LocalScope &scope, const std::string &file) {
        switch (e.kind) {
            case Expr::INT_LIT:   return "int";
            case Expr::FLT_LIT:   return "flt";
            case Expr::STR_LIT:   return "str";
            case Expr::CHAR_LIT:  return "char";
            case Expr::BOOL_LIT:  return "bool";
            case Expr::THIS:      return scope.currentClass.empty() ? "any" : scope.currentClass;
            case Expr::NULLPTR:   return "any";
            case Expr::NATIVE:    return "any";
            case Expr::RAW:       return "any";
            case Expr::LAMBDA:    return "lambda";
            case Expr::INTERP_STR: {
                for (const auto &p : e.parts) if (p) (void)inferExpr(*p, scope, file);
                return "str";
            }
            // dict/arr literals are backed by ready-made C++ classes — no
            // special semantic literal type is invented here.
            case Expr::DICT_LIT:
                for (const auto &kv : e.dictItems) {
                    if (kv.first) (void)inferExpr(*kv.first, scope, file);
                    if (kv.second) (void)inferExpr(*kv.second, scope, file);
                }
                return "any";
            case Expr::ARRAY_LIT:
                for (const auto &v : e.arrayItems)
                    if (v) (void)inferExpr(*v, scope, file);
                return "any";
            case Expr::IDENT: {
                if (SymbolInfo *v = scope.find(e.text)) {
                    if (v->moved)
                        error(file, e.pos, "use of moved value '" + e.text +
                              "' (moved into a heap variable)");
                    return v->type;
                }
                if (scope.cls) {
                    if (const SymbolInfo *fm = findInClass(scope.cls, e.text)) {
                        if (!fm->type.empty()) return fm->type;
                        if (!fm->ret.empty()) return fm->ret;
                    }
                }
                const SymbolInfo *g = findGlobal(e.text);
                if (g && !g->type.empty()) {
                    if (currentFx) currentFx->readsGlobals = true;
                    return g->type;                                  // var
                }
                if (g && !g->ret.empty()) return g->ret;            // function name
                if (findClass(e.text)) return normName(e.text);
                if (hasNative) {
                    warn(file, e.pos, "identifier '" + e.text +
                         "' not declared in Ely — assumed native C++ symbol (one code space)");
                    return "any";
                }
                error(file, e.pos, "undeclared identifier '" + e.text + "'");
                return "any";
            }
            case Expr::BINARY: {
                std::string lt = inferExpr(*e.lhs, scope, file);
                std::string rt = inferExpr(*e.rhs, scope, file);
                const std::string bop = e.op.empty() ? e.text : e.op;
                const bool isCmp = (bop == "==" || bop == "!=" || bop == "<" ||
                                    bop == ">" || bop == "<=" || bop == ">=");
                // F3OPL fieldop dispatch: LHS class first, then commutative RHS.
                const SymbolInfo *fop = findFieldop(lt, bop);
                if (!fop && (bop == "+" || bop == "*" || bop == "==" || bop == "!="))
                    fop = findFieldop(rt, bop);
                if (fop) {
                    if (fop->params.size() != 1) {
                        error(file, e.pos, "fieldop '" + bop + "' expects " +
                              std::to_string(fop->params.size()) + " args, got 1");
                    } else if (!coerce(rt, resolveType(fop->params[0]), file, e.pos.line)) {
                        error(file, e.pos, "fieldop '" + bop + "' cannot accept '" + rt + "'");
                    }
                    return fop->ret;
                }
                if (lt == "rt" && bop == "==") return "bool";
                if (bop == "+" && (lt == "str" || rt == "str" || lt == "char" || rt == "char")) {
                    const bool okL = (lt == "str" || lt == "any" || lt == "char");
                    const bool okR = (rt == "str" || rt == "any" || rt == "char");
                    if (okL && okR && (lt == "str" || rt == "str")) return "str";
                    if (lt == "char" && rt == "char") return "int";
                    error(file, e.pos, "operator '+' cannot combine '" + lt + "' and '" +
                          rt + "'");
                    return "str";
                }
                if (isCmp) {
                    const bool compatible = (lt == rt) || (lt == "any") || (rt == "any") ||
                                            (isNumType(lt) && isNumType(rt));
                    if (!compatible)
                        error(file, e.pos, "operator '" + bop + "' cannot compare '" + lt +
                              "' and '" + rt + "'");
                    return "bool";
                }
                if (isNumType(lt) && isNumType(rt)) {
                    if (lt == "double" || rt == "double") return "double";
                    if (lt == "flt" || rt == "flt" || lt == "float" ||
                        rt == "float" || lt == "noised" || rt == "noised")
                        return "flt";
                    return "int";
                }
                if (lt == "str" && rt == "str" && bop == "+") return "str";
                if (bop == "&&" || bop == "||") {
                    if (!isBoolConditionType(lt) || !isBoolConditionType(rt))
                        error(file, e.pos, "logical operator '" + bop +
                              "' requires bool operands (got '" + lt + "' and '" + rt + "')");
                    return "bool";
                }
                if (bop == "+" || bop == "-" || bop == "*" || bop == "/" || bop == "%" ||
                    bop == "^" || bop == "&" || bop == "|" || bop == "<<" ||
                    bop == ">>") {
                    // `any` is a dynamic tagged value; a lambda call stored in
                    // `auto` also surfaces as `any` until C++ sees the real type.
                    if (lt == "any" || rt == "any") return "any";
                    if (!isNumType(lt) || !isNumType(rt)) {
                        error(file, e.pos, "operator '" + bop +
                              "' requires numeric operands (got '" + lt + "' and '" +
                              rt + "')");
                        return "any";
                    }
                    if (lt == "double" || rt == "double") return "double";
                    if (lt == "flt" || rt == "flt" || lt == "float" ||
                        rt == "float" || lt == "noised" || rt == "noised")
                        return "flt";
                    return "int";
                }
                return "any";
            }
            case Expr::UNARY: {
                const std::string op = e.op.empty() ? e.text : e.op;
                if (op == "&" && e.lhs && e.lhs->kind == Expr::IDENT) {
                    if (SymbolInfo *v = scope.find(e.lhs->text)) {
                        v->addressTaken = true;
                        v->unique = false;
                    }
                }
                if (op == "delete") {
                    if (e.lhs) (void)inferExpr(*e.lhs, scope, file);
                    return "any";
                }
                // infer operand first
                std::string ot = e.lhs ? inferExpr(*e.lhs, scope, file) : "any";
                if ((op == "!" || op == "-" || op == "+" || op == "~") &&
                    findFieldop(ot, op)) {
                    const SymbolInfo *fop = findFieldop(ot, op);
                    if (!fop->params.empty())
                        error(file, e.pos, "unary fieldop '" + op + "' expects 0 arguments");
                    return fop->ret;
                }
                if (op == "!") {
                    if (!isBoolConditionType(ot))
                        error(file, e.pos, "operator '!' requires a bool/any operand (got '" +
                              ot + "')");
                    return "bool";
                }
                if (op == "-" || op == "+" || op == "~") {
                    if (ot != "any" && !isNumType(ot))
                        error(file, e.pos, "unary operator '" + op +
                              "' requires a numeric operand (got '" + ot + "')");
                    return ot == "any" ? "any" : ot;
                }
                return "any";
            }
            case Expr::ASSIGN: {
                std::string vt = inferExpr(*e.value, scope, file);
                const bool isAddrOf = e.value && e.value->kind == Expr::UNARY &&
                                      (e.value->op == "&" || e.value->text == "&");
                if (e.target->kind == Expr::IDENT) {
                    SymbolInfo *v = scope.find(e.target->text);
                    const SymbolInfo *g = v ? nullptr : findGlobal(e.target->text);
                    if (g && currentFx) currentFx->writesGlobals = true;
                    const SymbolInfo *field = (!v && !g && scope.cls)
                        ? findInClass(scope.cls, e.target->text) : nullptr;
                    if (!v && !g && !field && !findClass(e.target->text)) {
                        error(file, e.pos, "assignment to undeclared variable '" +
                              e.target->text + "' (explicit declaration required)");
                    } else if (v || g || field) {
                        const std::string tname = e.target->text;
                        const std::string ttype = v ? v->type : (g ? g->type : field->type);
                        const bool constViolated = 
                            (v && v->isConst && v->initialized) ||
                            (g && g->isConst && g->initialized) ||
                            (field && field->isConst && field->initialized);
                        if (constViolated) {
                            error(file, e.pos, "cannot assign to const variable/field '" + tname + "'");
                        }
                        if (field && scope.constMethod)
                            error(file, e.pos, "cannot modify field '" + tname + "' in a const method");
                        const std::string aop = e.op.empty() ? e.text : e.op;
                        const bool strConcatAssign = aop == "+=" && ttype == "str" &&
                            (vt == "char" || vt == "str" || vt == "std::string" || vt == "any");
                        if (!coerce(vt, ttype, file, e.pos.line) && !strConcatAssign) {
                            error(file, e.pos, "cannot assign '" + vt + "' to '" + tname +
                                  "' of type '" + ttype + "'");
                        }
                        const std::string ts = v ? v->storage : (g ? g->storage : field->storage);
                        const std::string ss = e.value ? exprStorage(*e.value, scope, file) : "";
                        checkLocationAssign(tname, ts, ss, file, e.pos);
                        if (v) {
                            if (e.value && e.value->kind == Expr::NEW_EXPR) {
                                v->gcManaged = true;
                                v->gcToken = nextGcToken++;
                                v->freed = false;
                                v->moved = false;
                                v->pointsToStack = false;
                            } else if (e.value && e.value->kind == Expr::IDENT) {
                                if (SymbolInfo *src = scope.find(e.value->text)) {
                                    v->gcManaged = src->gcManaged;
                                    v->gcToken = src->gcToken;
                                    v->freed = src->freed;
                                    v->pointsToStack = src->pointsToStack;
                                    v->moved = false;
                                }
                            } else if (isAddrOf) {
                                v->gcManaged = false;
                                v->freed = false;
                                v->moved = false;
                                v->pointsToStack = true;
                            } else {
                                v->gcManaged = false;
                                v->freed = false;
                                v->moved = false;
                                v->pointsToStack = false;
                            }
                            if (v->storage == "heap" && ss == "stack" &&
                                e.value && e.value->kind == Expr::IDENT) {
                                if (SymbolInfo *src = scope.find(e.value->text)) {
                                    src->moved = true;       // implicit move stack -> heap
                                }
                                v->gcManaged = true;
                                v->gcToken = nextGcToken++;
                                v->freed = false;
                            }
                        }
                        if (isAddrOf && ((v && (v->storage == "heap" || v->storage == "static")) ||
                                         (g && (g->storage == "heap" || g->storage == "static")) ||
                                         (field && (field->storage == "heap" || field->storage == "static")))) {
                            error(file, e.pos, "address of a local stack value escapes into '" +
                                  tname + "'");
                        }
                        if (v) const_cast<SymbolInfo*>(v)->initialized = true;
                        if (g) const_cast<SymbolInfo*>(g)->initialized = true;
                        if (field) const_cast<SymbolInfo*>(field)->initialized = true;
                    }
                } else if (e.target->kind == Expr::MEMBER && e.value) {
                    std::string bt = e.target->base ? inferExpr(*e.target->base, scope, file) : "";
                    noteDictAccess(*e.target, scope);
                    const ClassInfo *ci = findClass(bt);
                    const std::string &mname = e.target->members.empty()
                        ? std::string() : e.target->members.front();
                    const SymbolInfo *fm = ci ? findInClass(ci, mname) : nullptr;
                    if (ci && !ci->native) {
                        if (!fm)
                            error(file, e.pos, "no field '" + mname + "' in class '" +
                                  ci->name + "'");
                        else if (fm->kind != "field")
                            error(file, e.pos, "cannot assign to method '" + mname +
                                  "' of class '" + ci->name + "'");
                    }
                    if (e.target->base && e.target->base->kind == Expr::THIS && scope.constMethod)
                        error(file, e.pos, "cannot modify field '" + mname + "' in a const method");
                    if (fm && fm->isConst)
                        error(file, e.pos, "cannot assign to const field '" + mname + "'");
                    if (fm && !coerce(vt, fm->type, file, e.pos.line))
                        error(file, e.pos, "cannot assign '" + vt + "' to field '" + mname +
                              "' of type '" + fm->type + "'");
                    const std::string ts = fm ? fm->storage : "";
                    const std::string ss = exprStorage(*e.value, scope, file);
                    checkLocationAssign(mname, ts, ss, file, e.pos);
                    if (isAddrOf)
                        error(file, e.pos, "address of a local stack value escapes into field '" +
                              mname + "'");
                    if (e.value->kind == Expr::IDENT && fm && !fm->type.empty()) {
                        if (SymbolInfo *src = scope.find(e.value->text))
                            src->moved = (ts == "heap" && ss == "stack");
                    }
                } else if (e.target->kind == Expr::INDEX && e.value) {
                    std::string tt = inferExpr(*e.target, scope, file);
                    if (tt != "any" && !coerce(vt, tt, file, e.pos.line))
                        error(file, e.pos, "cannot assign '" + vt + "' to element of type '" +
                              tt + "'");
                } else {
                    (void)inferExpr(*e.target, scope, file);
                }
                return "any";
            }
            case Expr::TERNARY: {
                std::string ct = inferExpr(*e.cond, scope, file);
                if (!isBoolConditionType(ct))
                    error(file, e.pos, "ternary condition must be bool/num (got '" + ct + "')");
                std::string tt = inferExpr(*e.thenBranch, scope, file);
                std::string ft = inferExpr(*e.elseBranch, scope, file);
                if (tt == ft) return tt;
                return "any";
            }
            case Expr::CALL: {
                // callee may be plain IDENT or MEMBER (console.print)
                std::vector<std::string> temps;
                if (e.callee->kind == Expr::IDENT) {
                    const std::string &callee = e.callee->text;
                    recordCall(callee);
                    if ((callee == "send" || callee == "call") && e.args.size() >= 2) {
                        // Mailbox boundary: only prepared/frozen primitive values;
                        // heap/any/pointers/non-primitives cannot cross directly.
                        const ExprPtr &msg = e.args[1];
                        const bool frozen = msg && msg->kind == Expr::CALL &&
                            msg->callee && msg->callee->kind == Expr::IDENT &&
                            (msg->callee->text == "freeze" || msg->callee->text == "cook");
                        std::string mt = msg ? inferExpr(*msg, scope, file) : "any";
                        bool bad = false;
                        bool heapValue = msg && msg->kind == Expr::UNARY &&
                                         (msg->op == "&" || msg->text == "&");
                        if (mt.find('*') != std::string::npos ||
                            mt.find('&') != std::string::npos)
                            bad = true;
                        if (msg && msg->kind == Expr::IDENT) {
                            if (SymbolInfo *v = scope.find(msg->text)) {
                                if (v->storage == "heap" || v->gcManaged)
                                    heapValue = true;
                            }
                        }
                        if (!frozen) {
                            if (heapValue) bad = true;
                            if (mt == "any" || !isPrimitiveTransferType(mt)) bad = true;
                        }
                        if (bad) {
                            error(file, e.pos,
                                  "cannot send heap/any/non-primitive value across a thread boundary in '" +
                                  callee + "' — call freeze()/cook() to produce a copyable value");
                        }
                        for (size_t i = 0; i < e.args.size(); ++i) {
                            if (i != 1) (void)inferExpr(*e.args[i], scope, file);
                        }
                        return "any";
                    }
                    return checkCall(callee, e.args, scope, file, e.pos);
                }
                if (e.callee->kind == Expr::MEMBER) {
                    const std::string qpath = qualifiedPath(*e.callee);
                    if (!qpath.empty()) {
                        const SymbolInfo *qg = findGlobal(qpath);
                        if (!qg) qg = findGlobal(normName(qpath));
                        if (qg && qg->kind == "func")
                            return checkCall(qg->name, e.args, scope, file, e.pos);
                    }
                    std::string baseType = inferExpr(*e.callee->base, scope, file);
                    noteDictAccess(*e.callee, scope);
                    if (!e.callee->members.empty()) {
                        const std::string &mnameFull = e.callee->members.front();
                        std::string mname, mb;
                        std::vector<std::string> mtargs;
                        const bool mgeneric = splitGeneric(mnameFull, mb, mtargs);
                        if (mgeneric) mname = mb; else mname = mnameFull;
                        if (const ClassInfo *ci = findClass(baseType)) {
                            std::vector<std::string> actuals;
                            for (const auto &a : e.args) actuals.push_back(inferExpr(*a, scope, file));
                            const SymbolInfo *m = nullptr;
                            // Pick an overload by arity and exact parameter types
                            // before falling back to the first arity-compatible one.
                            for (const auto &cand : ci->funcs) {
                                if (cand.name != mname) continue;
                                if (actuals.size() < cand.minParams ||
                                    (!cand.variadic && actuals.size() > cand.params.size()))
                                    continue;
                                bool exact = true;
                                for (size_t ai = 0; ai < actuals.size() && ai < cand.params.size(); ++ai) {
                                    if (actuals[ai] != "any" && cand.params[ai] != "any" &&
                                        actuals[ai] != resolveType(cand.params[ai])) {
                                        exact = false;
                                        break;
                                    }
                                }
                                if (exact) { m = &cand; break; }
                                if (!m) m = &cand;
                            }
                            if (!m) m = findInClass(ci, mname);
                            if (m && m->kind == "func") {
                                const bool mHasPack = std::any_of(m->templateParams.begin(), m->templateParams.end(),
                                    [](const std::string &p) {
                                        return p.size() > 3 && p.compare(p.size() - 3, 3, "...") == 0;
                                    });
                                if (!mHasPack && !m->templateParams.empty() && !mgeneric) {
                                    error(file, e.pos, "generic method '" + baseType + "." + m->name +
                                          "' expects template arguments <...>");
                                } else if (!mHasPack && mgeneric && m->templateParams.size() != mtargs.size()) {
                                    error(file, e.pos, "generic method '" + baseType + "." + m->name +
                                          "' expects " + std::to_string(m->templateParams.size()) +
                                          " type argument(s), got " + std::to_string(mtargs.size()));
                                }
                                // member call: check args (arity AND types)
                                std::string gbase; std::vector<std::string> gargs;
                                splitGeneric(baseType, gbase, gargs);
                                auto subst = makeSubst(ci->templateParams, gargs);
                                if (mgeneric) {
                                    auto msubst = makeSubst(m->templateParams, mtargs);
                                    for (const auto &kv : msubst) subst[kv.first] = kv.second;
                                }
                                const size_t mfixed = m->variadic && !m->params.empty()
                                    ? m->params.size() - 1 : m->params.size();
                                if (actuals.size() < m->minParams ||
                                    (!m->variadic && actuals.size() > m->params.size())) {
                                    error(file, e.pos, "call to '" + baseType + "." + mnameFull +
                                          "('" + joinTypes(m->params) + ")' with " +
                                          std::to_string(actuals.size()) + " args");
                                } else {
                                    for (size_t i = 0; i < actuals.size(); ++i) {
                                        if (m->variadic && i >= mfixed) continue; // pack
                                        const size_t pi = i;
                                        if (pi >= m->params.size()) break;
                                        std::string expected = substType(resolveType(m->params[pi]), subst);
                                        if (expected != "any" && actuals[i] != "any" &&
                                            !coerce(actuals[i], expected, file, e.pos.line)) {
                                            error(file, e.pos, "cannot pass '" + actuals[i] +
                                                  "' as '" + m->params[pi] + "' to '" + baseType + "." + m->name + "'");
                                        }
                                    }
                                }
                                return substType(m->ret, subst);
                            }
                            if (!ci->native) {
                                if (m)
                                    error(file, e.pos, "'" + mname + "' in class '" + ci->name +
                                          "' is not a method");
                                else
                                    error(file, e.pos, "no method '" + mname + "' in class '" +
                                          ci->name + "'");
                            }
                        }
                    }
                }
                // fallback: eval all args
                for (const auto &a : e.args) inferExpr(*a, scope, file);
                return "any";
            }
            case Expr::INDEX: {
                std::string bt = inferExpr(*e.base, scope, file);
                std::string it = e.index ? inferExpr(*e.index, scope, file) : "any";
                if (bt == "str" || bt == "std::string") {
                    if (it != "any" && !isIntegerType(resolveType(it))) {
                        error(file, e.pos, "string index must be an integer (got '" + it + "')");
                    }
                    return "char";
                }
                const std::string dictVal = dictValueType(bt);
                if (!dictVal.empty()) {
                    if (it != "str" && it != "any" && resolveType(it) != "str") {
                        error(file, e.pos, "dict key must be 'str' (got '" + it + "')");
                    }
                    return dictVal.empty() ? "any" : dictVal;
                }
                const std::string arrElem = arrElementType(bt);
                if (!arrElem.empty()) {
                    if (it != "any" && !isIntegerType(resolveType(it))) {
                        error(file, e.pos, "array index must be an integer (got '" + it + "')");
                    }
                    return arrElem.empty() ? "any" : arrElem;
                }
                if (const SymbolInfo *fop = findFieldop(bt, "[]")) {
                    if (fop->params.size() != 1) {
                        error(file, e.pos, "fieldop '[]' expects 1 index argument");
                    } else if (!coerce(it, resolveType(fop->params[0]), file, e.pos.line)) {
                        error(file, e.pos, "fieldop '[]' cannot accept index of type '" + it + "'");
                    }
                    return fop->ret;
                }
                if (bt != "any") {
                    error(file, e.pos, "value of type '" + bt + "' cannot be indexed");
                }
                return "any";
            }
            case Expr::MEMBER: {
                // Qualified global/function reference: `NS.CONST` / `ns.sub.f`.
                const std::string qpath = qualifiedPath(e);
                if (!qpath.empty()) {
                    const SymbolInfo *qg = findGlobal(qpath);
                    if (!qg) qg = findGlobal(normName(qpath));
                    if (qg) {
                        if (!qg->type.empty()) return qg->type;
                        if (!qg->ret.empty()) return qg->ret;
                    }
                }
                std::string baseType = inferExpr(*e.base, scope, file);
                noteDictAccess(e, scope);
                if (!e.members.empty()) {
                    const std::string &mname = e.members.front();
                    if (isDictType(baseType)) {
                        const std::string vt = dictValueType(baseType);
                        return vt.empty() ? "any" : vt;
                    }
                    if (const ClassInfo *ci = findClass(baseType)) {
                        if (const SymbolInfo *fm = findInClass(ci, mname)) {
                            std::string gbase; std::vector<std::string> gargs;
                            splitGeneric(baseType, gbase, gargs);
                            auto subst = makeSubst(ci->templateParams, gargs);
                            const std::string raw = !fm->type.empty() ? fm->type : fm->ret;
                            return substType(raw, subst);
                        }
                        if (!ci->native)
                            error(file, e.pos, "no field or method '" + mname +
                                  "' in class '" + ci->name + "'");
                    }
                }
                return "any";
            }
            case Expr::INC_DEC: {
                std::string it = inferExpr(*e.lhs, scope, file);
                if (it != "any" && !isNumType(it))
                    error(file, e.pos, "increment/decrement requires a numeric operand (got '" +
                          it + "')");
                return it;
            }
            case Expr::NEW_EXPR: {
                if (e.newType.empty()) return "any";
                std::string t = canonicalType(e.newType);
                if (findClass(t)) return checkCall(t, e.args, scope, file, e.pos);
                return t;
            }
            case Expr::SIZEOF:
                (void)inferExpr(*e.lhs, scope, file);
                return "int";
        }
        return "any";
    }

    void analyzeStmt(const Stmt &s, LocalScope &scope, const std::string &file) {
        switch (s.kind) {
            case Stmt::BLOCK:
                scope.push();
                analyzeStmts(s.body, scope, file);
                scope.pop();
                return;
            case Stmt::DECL:
                // Local class/struct/enum declarations were collected in
                // phase 1; method bodies are analyzed by collectBodiesInStmt.
                return;
            case Stmt::EXPR_STMT:
                analyzeExpr(*s.expr, scope, file);
                return;
            case Stmt::VAR_DECL: {
                if (s.type.empty()) {
                    error(file, s.pos, "variable '" + s.name +
                          "' requires an explicit type (duck typing removed)");
                    if (!noteVar(scope, s.name, "any", file, s.pos.line, false))
                        error(file, s.pos, "redeclaration of variable '" + s.name + "'");
                    out.symbols.push_back(
                        SymbolInfo{s.name, "any", "var", file, s.pos.line, false, true, {}, "", false});
                    recordVarType(file, s.name, "any");
                    return;
                }
                std::string t = canonicalType(s.type);
                // explicit typing: type must be known
                std::string resolved = resolveType(t);
                const bool autoType = (t == "auto");
                bool isCppType = hasNative && (t.find("::") != std::string::npos || t.find(".") != std::string::npos);
                if (!isCppType) {
                    std::string te = typeSpecError(t, scope.templateParams);
                    if (!te.empty())
                        error(file, s.pos, "invalid type '" + t + "' for variable '" +
                              s.name + "': " + te);
                }
                if (s.initExpr) {
                    std::string it;
                    if ((s.initExpr->kind == Expr::DICT_LIT ||
                         s.initExpr->kind == Expr::ARRAY_LIT) &&
                        (!dictValueType(resolved).empty() ||
                         !arrElementType(resolved).empty())) {
                        it = inferLiteralWithExpected(resolved, s.initExpr, scope, file, s.pos);
                    } else {
                        it = inferExpr(*s.initExpr, scope, file);
                    }
                    if (autoType) resolved = it;
                    // Skip type check for C++ types (we don't know their structure)
                    if (!autoType && !isCppType && !coerce(it, resolved, file, s.pos.line)) {
                        error(file, s.pos, "cannot initialize '" + s.name + "' of type '" +
                              resolved + "' with value of type '" + it + "'");
                    }
                }
                // A local binding defaults to stack storage; `heap`/`stack`
                // prefix explicitly selects a location. `new` allocates a
                // GC-managed heap object referenced by that binding.
                const std::string storage = s.storage.empty() ? "stack" : s.storage;
                const std::string initStore =
                    s.initExpr ? exprStorage(*s.initExpr, scope, file) : "";
                checkLocationAssign(s.name, storage, initStore, file, s.pos);
                const bool ok = noteVar(scope, s.name, resolved, file, s.pos.line, false, storage);
                if (!ok)
                    error(file, s.pos, "redeclaration of variable '" + s.name + "' in the same scope");
                else if (s.initExpr && s.initExpr->kind == Expr::NEW_EXPR) {
                    if (SymbolInfo *v = scope.find(s.name)) {
                        v->gcManaged = true;
                        v->gcToken = nextGcToken++;
                        v->freed = false;
                        v->unique = true;
                    }
                } else if (s.initExpr && s.initExpr->kind == Expr::IDENT) {
                    if (SymbolInfo *v = scope.find(s.name)) {
                        if (SymbolInfo *src = scope.find(s.initExpr->text)) {
                            v->gcManaged = src->gcManaged;
                            v->gcToken = src->gcToken;
                            v->freed = src->freed;
                            v->pointsToStack = src->pointsToStack;
                        }
                    }
                } else if (s.initExpr && s.initExpr->kind == Expr::UNARY &&
                           (s.initExpr->op == "&" || s.initExpr->text == "&")) {
                    if (SymbolInfo *v = scope.find(s.name)) {
                        v->pointsToStack = true;
                    }
                    if (storage == "heap" || storage == "static") {
                        error(file, s.pos, "cannot store address of a local stack value in '" +
                              storage + "' variable '" + s.name + "'");
                    }
                }
                if (SymbolInfo *v = scope.find(s.name)) {
                    v->isConst = s.type.isConst;
                    if (v->isConst && !s.initExpr)
                        error(file, s.pos, "const variable '" + s.name + "' must be initialized");
                    if (storage == "heap" && initStore == "stack" &&
                        s.initExpr && s.initExpr->kind == Expr::IDENT) {
                        if (SymbolInfo *src = scope.find(s.initExpr->text)) {
                            src->moved = true;
                        }
                        v->gcManaged = true;
                        v->gcToken = nextGcToken++;
                        v->freed = false;
                    }
                }
                out.symbols.push_back(
                    SymbolInfo{s.name, resolved, "var", file, s.pos.line, false, true, {}, "", false});
                recordVarType(file, s.name, resolved);
                return;
            }
            case Stmt::IF:
                if (s.cond) {
                    std::string ct = inferExpr(*s.cond, scope, file);
                    if (!isBoolConditionType(ct))
                        error(file, s.pos, "if condition must be bool/num (got '" + ct + "')");
                }
                if (s.thenBranch) {
                    scope.push();
                    analyzeStmt(*s.thenBranch, scope, file);
                    scope.pop();
                }
                if (s.elseBranch) {
                    scope.push();
                    analyzeStmt(*s.elseBranch, scope, file);
                    scope.pop();
                }
                return;
            case Stmt::WHILE:
                if (s.cond) {
                    std::string ct = inferExpr(*s.cond, scope, file);
                    if (!isBoolConditionType(ct))
                        error(file, s.pos, "while condition must be bool/num (got '" + ct + "')");
                }
                if (!s.body.empty()) {
                    scope.push();
                    scope.loopDepth++;
                    analyzeStmt(*s.body[0], scope, file);
                    scope.loopDepth--;
                    scope.pop();
                }
                return;
            case Stmt::DO:
                if (!s.body.empty()) {
                    scope.push();
                    scope.loopDepth++;
                    analyzeStmt(*s.body[0], scope, file);
                    scope.loopDepth--;
                    scope.pop();
                }
                if (s.cond) {
                    std::string ct = inferExpr(*s.cond, scope, file);
                    if (!isBoolConditionType(ct))
                        error(file, s.pos, "do-while condition must be bool/num (got '" + ct + "')");
                }
                return;
            case Stmt::FOR: {
                scope.push();
                if (s.init) analyzeStmt(*s.init, scope, file);
                if (s.cond) {
                    std::string ct = inferExpr(*s.cond, scope, file);
                    if (!isBoolConditionType(ct))
                        error(file, s.pos, "for condition must be bool/num (got '" + ct + "')");
                }
                if (s.incr) analyzeStmt(*s.incr, scope, file);
                scope.loopDepth++;
                if (!s.body.empty()) analyzeStmt(*s.body[0], scope, file);
                scope.loopDepth--;
                scope.pop();
                return;
            }
            case Stmt::FOR_IN: {
                scope.push();
                std::string vt = s.type.empty() ? "any" : resolveType(canonicalType(s.type));
                if (!s.type.empty()) {
                    std::string te = typeSpecError(vt, scope.templateParams);
                    if (!te.empty())
                        error(file, s.pos, "invalid loop element type '" + vt + "' for '" +
                              s.name + "': " + te);
                }
                if (s.expr) (void)inferExpr(*s.expr, scope, file);
                if (!noteVar(scope, s.name, vt, file, s.pos.line, s.type.empty()))
                    error(file, s.pos, "redeclaration of loop variable '" + s.name + "'");
                recordVarType(file, s.name, vt);
                scope.loopDepth++;
                for (const auto &st : s.body) if (st) analyzeStmt(*st, scope, file);
                scope.loopDepth--;
                scope.pop();
                return;
            }
            case Stmt::SWITCH:
                if (s.cond) inferExpr(*s.cond, scope, file);
                if (!s.body.empty()) analyzeStmt(*s.body[0], scope, file);
                return;
            case Stmt::RETURN: {
                const std::string rt = scope.returnType;
                if (s.expr) {
                    // Escape checks: stack/local address must never outlive the frame.
                    if (s.expr->kind == Expr::UNARY &&
                        (s.expr->op == "&" || s.expr->text == "&") &&
                        s.expr->lhs && s.expr->lhs->kind == Expr::IDENT) {
                        if (SymbolInfo *v = scope.find(s.expr->lhs->text)) {
                            (void)v;
                            error(file, s.pos, "cannot return address of local variable '" +
                                  s.expr->lhs->text + "' (stack escape)");
                        }
                    }
                    if (!rt.empty() && s.expr->kind == Expr::IDENT) {
                        if (SymbolInfo *v = scope.find(s.expr->text)) {
                            if (v->pointsToStack &&
                                (rt.find('*') != std::string::npos ||
                                 rt.find('&') != std::string::npos)) {
                                error(file, s.pos,
                                      "cannot return pointer/reference to local stack value '" +
                                      s.expr->text + "'");
                            } else if (rt.find('&') != std::string::npos) {
                                error(file, s.pos, "cannot return local variable '" + s.expr->text +
                                      "' by reference (stack escape)");
                            }
                        }
                    }
                    std::string vt = inferExpr(*s.expr, scope, file);
                    if (rt == "void") {
                        error(file, s.pos, "void function cannot return a value");
                    } else if (!rt.empty() && !coerce(vt, resolveType(rt), file, s.pos.line)) {
                        error(file, s.pos, "cannot return '" + vt +
                              "' from function returning '" + rt + "'");
                    }
                } else if (!rt.empty() && rt != "void" && rt != "any") {
                    error(file, s.pos, "non-void function must return a value of type '" + rt + "'");
                }
                return;
            }
            case Stmt::RAISE:
                if (currentFx) currentFx->hasRaise = true;
                if (s.expr) inferExpr(*s.expr, scope, file);
                return;
            case Stmt::BREAK:
                if (scope.loopDepth == 0)
                    error(file, s.pos, "'break' is only allowed inside a loop");
                return;
            case Stmt::CONTINUE:
                if (scope.loopDepth == 0)
                    error(file, s.pos, "'continue' is only allowed inside a loop");
                return;
            case Stmt::EMPTY:
            case Stmt::RAW:
                return;
            case Stmt::NATIVE_CODE:
                if (currentFx) currentFx->hasNative = true;
                return;
            case Stmt::GOTO:
            case Stmt::LABEL:
                for (const auto &st : s.body) analyzeStmt(*st, scope, file);
                return;
        }
    }

    void analyzeStmts(const std::vector<StmtPtr> &body, LocalScope &scope,
                      const std::string &file) {
        for (const auto &s : body) {
            if (s) analyzeStmt(*s, scope, file);
        }
    }

    // Conservative definite-return analysis: true when every path through a
    // statement ends in return/raise.
    bool stmtAlwaysReturns(const Stmt &s) const {
        switch (s.kind) {
            case Stmt::RETURN:
            case Stmt::RAISE:
                return true;
            case Stmt::BLOCK:
                for (const auto &st : s.body)
                    if (st && stmtAlwaysReturns(*st)) return true;
                return false;
            case Stmt::IF:
                return s.thenBranch && s.elseBranch &&
                       stmtAlwaysReturns(*s.thenBranch) &&
                       stmtAlwaysReturns(*s.elseBranch);
            default:
                return false;
        }
    }

    void analyzeFunction(const SymbolInfo &fn, const std::shared_ptr<Decl> &d,
                         const std::string &file, const std::string &className = "") {
        if (!d->body) return;   // declaration only (e.g. module stubs)
        LocalScope scope;
        scope.currentClass = className;
        scope.cls = className.empty() ? nullptr : findClass(className);
        scope.returnType = fn.ret.empty() ? canonicalType(d->ret) : fn.ret;
        scope.constMethod = hasModifier(d->modifiers, "const") ||
                            hasModifier(fn.modifiers, "const");
        scope.templateParams = fn.templateParams;
        if (scope.cls) {
            scope.templateParams.insert(scope.templateParams.end(),
                                        scope.cls->templateParams.begin(),
                                        scope.cls->templateParams.end());
        }
        // params
        for (size_t i = 0; i < d->params.size(); ++i) {
            if (d->variadic && i + 1 == d->params.size()) continue; // C++ template pack
            const auto &p = d->params[i];
            std::string pt = p.first.empty() ? "any" : canonicalType(p.first);
            if (!p.second.empty() &&
                !noteVar(scope, p.second, resolveType(pt), file, d->pos.line, false, "any"))
                error(file, d->pos, "duplicate parameter '" + p.second + "' in '" + fn.name + "'");
            if (!p.second.empty()) {
                if (SymbolInfo *pv = scope.find(p.second))
                    pv->isConst = p.first.isConst;
            }
            out.symbols.push_back(
                SymbolInfo{p.second, resolveType(pt), "param", file, d->pos.line, false, false, {}, "", false});
        }
        FunctionEffects fx;
        fx.name = fn.name;
        fx.file = file;
        fx.line = d->pos.line;
        FunctionEffects *prevFx = currentFx;
        const std::string prevFn = currentFunction;
        currentFx = &fx;
        currentFunction = fn.name;
        analyzeStmt(*d->body, scope, file);
        currentFx = prevFx;
        currentFunction = prevFn;
        out.functionEffects.push_back(std::move(fx));
        // (Guaranteed return on all paths is intentionally not required here.)
        // Individual `return` statements are type-checked in analyzeStmt.
        // (A full check needs the inferred type of each return — stored via
        //  out.diagnostics only on mismatch; keep it lightweight here.)
        (void)fn;
    }

    // ---- per-file pass ----------------------------------------------------

    void analyzeFile(const std::shared_ptr<Program> &prog) {
        const std::string file = prog->fileName;
        out.symbols.clear();  // fallback; not used — merge happens below
        for (const auto &d : prog->decls) collectDecl(d, file);

        // second pass: analyze function bodies (only Ely semantics)
        for (const auto &d : prog->decls) {
            collectBodies(d, file);
        }
    }

    void collectBodies(const std::shared_ptr<Decl> &d, const std::string &file,
                       const std::string &className = "") {
        if (!d) return;
        if (d->kind == Decl::FUNCTION) {
            bool analyzed = false;
            if (!className.empty()) {
                if (const ClassInfo *ci = findClass(className)) {
                    for (const auto &f : ci->funcs) {
                        if (f.name == d->name) { analyzeFunction(f, d, file, className); analyzed = true; break; }
                    }
                }
            }
            if (!analyzed) {
                // find our SymbolInfo by name+params
                for (const auto &g : globals) {
                    if (g.kind == "func" && g.name == d->name) {
                        analyzeFunction(g, d, file);
                        analyzed = true;
                        break;
                    }
                }
            }
            if (!analyzed) {
                SymbolInfo fallback;
                fallback.name = d->name;
                fallback.kind = "func";
                fallback.ret = canonicalType(d->ret);
                for (const auto &p : d->params) fallback.params.push_back(canonicalType(p.first));
                analyzeFunction(fallback, d, file, className);
            }
            collectBodiesInStmt(d->body, file);
        }
        const std::string innerClass = (d->kind == Decl::CLASS || d->kind == Decl::STRUCT)
            ? (className.empty() ? d->name : className + "::" + d->name)
            : className;
        for (const auto &m : d->members) collectBodies(m, file, innerClass);
        for (const auto &m : d->nested) collectBodies(m, file, className);
    }

    void collectLocalDeclsFromStmt(const StmtPtr &s, const std::string &file) {
        if (!s) return;
        if (s->kind == Stmt::DECL && s->decl) {
            collectDecl(s->decl, file);
            collectLocalDeclsFromDecl(s->decl, file);
            return;
        }
        for (const auto &b : s->body) collectLocalDeclsFromStmt(b, file);
        collectLocalDeclsFromStmt(s->thenBranch, file);
        collectLocalDeclsFromStmt(s->elseBranch, file);
        collectLocalDeclsFromStmt(s->init, file);
        collectLocalDeclsFromStmt(s->incr, file);
    }

    void collectLocalDeclsFromDecl(const std::shared_ptr<Decl> &d, const std::string &file) {
        if (!d) return;
        if (d->kind == Decl::FUNCTION && d->body)
            collectLocalDeclsFromStmt(d->body, file);
        for (const auto &m : d->members) {
            if (m && (m->kind == Decl::FUNCTION || m->kind == Decl::CLASS ||
                      m->kind == Decl::STRUCT))
                collectLocalDeclsFromDecl(m, file);
        }
        for (const auto &m : d->nested) collectLocalDeclsFromDecl(m, file);
    }

    void collectBodiesInStmt(const StmtPtr &s, const std::string &file) {
        if (!s) return;
        if (s->kind == Stmt::DECL && s->decl) {
            if (s->decl->kind == Decl::CLASS || s->decl->kind == Decl::STRUCT)
                collectBodies(s->decl, file);
            return;
        }
        for (const auto &b : s->body) collectBodiesInStmt(b, file);
        collectBodiesInStmt(s->thenBranch, file);
        collectBodiesInStmt(s->elseBranch, file);
        collectBodiesInStmt(s->init, file);
        collectBodiesInStmt(s->incr, file);
    }
};

} // namespace

// ---------------------------------------------------------------------------

AnalysisResult analyzeEly(
    const std::vector<std::shared_ptr<Program>> &elyPrograms,
    const std::vector<std::shared_ptr<Program>> &nativePrograms) {
    Analyzer A;

    // Phase 0: mark the project as having native code (one code space: a
    // name not found in Ely may legitimately live in C++).
    if (!nativePrograms.empty()) A.hasNative = true;

    // Phase 1: collect all top-level declarations from EVERY code space.
    // Native first so Ely identities can be checked against them too.
    for (const auto &p : nativePrograms) {
        if (!p) continue;
        for (const auto &d : p->decls) A.collectDecl(d, p->fileName, "", true);
    }
    for (const auto &p : elyPrograms) {
        if (!p) continue;
        for (const auto &d : p->decls) A.collectDecl(d, p->fileName);
    }
    // Local class/struct/enum declarations inside function/method bodies are
    // part of the type universe too; collect them before inheritance/checks.
    for (const auto &p : elyPrograms) {
        if (!p) continue;
        for (const auto &d : p->decls) A.collectLocalDeclsFromDecl(d, p->fileName);
    }

    // Phase 1.5: build flattened inheritance vectors (parent first).
    A.buildAllAncestry();
    A.markOverrides();
    A.validateClassContracts();
    A.validateTypes();

    // Phase 2: analyze Ely function bodies only (native bodies are not
    // semantically analyzed — one code space trusts them).
    for (const auto &p : elyPrograms) {
        if (!p) continue;
        for (const auto &d : p->decls) A.collectBodies(d, p->fileName);
    }
    A.propagateEffects();

    // Dedicated flow-sensitive UAF / double-free pass over the whole project.
    A.out.errors += checkUseAfterFree(elyPrograms, A.out.diagnostics);

    // builtin type table
    for (const auto &b : A.builtins) A.out.builtinTypes.push_back(b);
    for (const auto &t : A.typedefs) A.out.builtinTypes.push_back(t.first);
    for (const auto &c : A.classes) A.out.builtinTypes.push_back(c.first);
    std::sort(A.out.builtinTypes.begin(), A.out.builtinTypes.end());
    A.out.builtinTypes.erase(std::unique(A.out.builtinTypes.begin(), A.out.builtinTypes.end()),
                             A.out.builtinTypes.end());

    return std::move(A.out);
}

// ---------------------------------------------------------------------------

void printAnalysis(const AnalysisResult &r, std::ostream &os) {
    os << "Semantic analysis\n";

    os << "  Types (" << r.builtinTypes.size() << "):\n";
    std::string line;
    for (const auto &t : r.builtinTypes) {
        line += t + " ";
        if (line.size() > 70) { os << "    " << line << "\n"; line.clear(); }
    }
    if (!line.empty()) os << "    " << line << "\n";

    os << "  Symbols (" << r.symbols.size() << "):\n";
    for (const auto &s : r.symbols) {
        os << "    [" << s.kind;
        if (s.isStatic) os << ",static";
        if (s.duckTyped) os << ",duck";
        if (s.native) os << ",native";
        if (s.isOverride) os << ",override";
        for (const auto &m : s.modifiers)
            if (m != "var" && m != "native" && !m.empty()) os << "," << m;
        os << "] " << s.name;
        if (!s.type.empty()) os << " : " << s.type;
        if (!s.ret.empty()) os << " -> " << s.ret;
        if (!s.params.empty()) {
            os << " (";
            for (size_t i = 0; i < s.params.size(); ++i) {
                if (i) os << ", ";
                os << s.params[i];
            }
            os << ")";
        }
        os << "  @ " << s.file << ":" << s.line << "\n";
    }

    os << "  Inheritance:\n";
    for (const auto &ih : r.inheritance) {
        os << "    " << ih.name;
        if (!ih.ancestors.empty()) {
            os << " -> ";
            for (size_t i = 0; i < ih.ancestors.size(); ++i) {
                if (i) os << " -> ";
                os << ih.ancestors[i];
            }
        } else {
            os << " (no bases)";
        }
        os << "\n";
    }

    os << "  Field operators (" << r.fieldOps.size() << "):\n";
    for (const auto &fo : r.fieldOps) {
        os << "    " << fo.className << " :: " << fo.op << " -> " << fo.ret << " (";
        for (size_t i = 0; i < fo.params.size(); ++i) {
            if (i) os << ", ";
            os << fo.params[i];
        }
        os << ")\n";
    }

    os << "  Cached dict accesses: " << r.cachedAccesses << "\n";

    os << "  Function effects (" << r.functionEffects.size() << "):\n";
    for (const auto &fx : r.functionEffects) {
        os << "    " << fx.name << " [";
        bool any = false;
        auto flag = [&](bool v, const char *name) {
            if (!v) return;
            if (any) os << ",";
            os << name;
            any = true;
        };
        flag(fx.readsGlobals, "readsGlobals");
        flag(fx.writesGlobals, "writesGlobals");
        flag(fx.hasIO, "io");
        flag(fx.hasRaise, "raise");
        flag(fx.hasNative, "native");
        if (!any) os << "pure";
        os << "] calls:";
        for (const auto &c : fx.calls) os << " " << c;
        os << "\n";
    }

    os << "  Call graph (" << r.callGraph.size() << "):\n";
    for (const auto &e : r.callGraph) {
        os << "    " << e.caller << " -> " << e.callee << "\n";
    }

    os << "  Variable types (codegen cache):\n";
    for (const auto &v : r.variableTypes) {
        os << "    " << v.first << " : " << v.second << "\n";
    }

    os << "  Type conversions (" << r.conversions.size() << "):\n";
    for (const auto &c : r.conversions) {
        os << "    [" << c.how << "] " << c.from << " -> " << c.to
           << "  @ " << pos(c.file, c.line) << "\n";
    }

    os << "  Diagnostics (" << r.errors << " errors, " << r.warnings << " warnings):\n";
    for (const auto &d : r.diagnostics) {
        ::Elica::Core::printDiagnostic(d, os);
    }
}

} // namespace Elica::Semantic