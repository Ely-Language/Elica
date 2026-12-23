// SPDX-License-Identifier: MIT
#include "codegen/cpp_codegen.h"
#include "codegen/type_info_gen.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <sstream>

namespace Elica::Codegen {

namespace {
using namespace Elica::Parsing;
using Elica::IR::AstIR;

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string replaceAll(std::string s, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::vector<std::string> splitTopLevel(const std::string &s, char sep = ',') {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '<' || c == '(') ++depth;
        else if (c == '>' || c == ')') --depth;
        if (c == sep && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
        } else cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

std::string escapeString(const std::string &s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

std::string nativeText(const std::string &code, const std::string &lang) {
    std::string s = code;
    const std::string marker = (lang == "c") ? "<cCode>" : "<cppCode>";
    if (s.rfind(marker, 0) == 0) s.erase(0, marker.size());
    if (!s.empty() && s.front() == '{') s.erase(0, 1);
    return s;
}

class Emitter {
public:
    Emitter(const AstIR &ir,
            const std::vector<std::shared_ptr<Program>> &ely,
            const std::vector<std::shared_ptr<Program>> &allEly,
            const std::vector<std::shared_ptr<Program>> &native,
            const CppEmitOptions &opts,
            std::string extraHeader = {},
            std::string extraSource = {})
        : ir_(ir), ely_(ely), allEly_(allEly), native_(native), opts_(opts),
          extraHeader_(std::move(extraHeader)), extraSource_(std::move(extraSource)) {}

    CppEmitResult run() {
        collect();
        header_ = buildHeader();
        source_ = buildSource();
        CppEmitResult result;
        result.files.push_back({opts_.headerName, header_});
        result.files.push_back({opts_.sourceName, source_});
        if (opts_.emitTypeInfo) {
            TypeInfoGenOptions tiOpts;
            tiOpts.typesInclude = "\"" + opts_.headerName + "\"";
            auto ti = generateTypeInfo(ely_, tiOpts);
            result.files.push_back({opts_.typeInfoHeaderName, ti.header});
            result.files.push_back({opts_.typeInfoSourceName, ti.source});
        }
        return result;
    }

private:
    const AstIR &ir_;
    const std::vector<std::shared_ptr<Program>> &ely_;
    const std::vector<std::shared_ptr<Program>> &allEly_;
    const std::vector<std::shared_ptr<Program>> &native_;
    const CppEmitOptions &opts_;
    std::string extraHeader_;
    std::string extraSource_;
    std::string header_;
    std::string source_;
    std::set<std::string> classNames_;
    std::set<std::string> enumNames_;
    std::set<std::string> namespaces_;
    std::set<std::string> elyFunctions_;
    std::set<const Decl *> virtualMethods_;
    std::map<std::string, const Decl *> classes_;
    const Decl *mainDecl_ = nullptr;
    const Decl *currentClass_ = nullptr;
    bool currentMethodStatic_ = false;
    std::set<std::string> activePackParams_;
    std::vector<std::string> methodDefs_;
    std::vector<std::string> staticDefs_;

    void collect() {
        for (const auto &p : ely_) {
            if (!p) continue;
            collectDecls(p->decls, "");
            collectNamespaces(p->decls, "");
        }
        for (const auto &p : native_) {
            if (!p) continue;
            collectNamespaces(p->decls, "");
        }
        for (const auto &p : allEly_) {
            if (!p) continue;
            collectDecls(p->decls, "");
            collectClassNames(p->decls, "");
        }
        for (const auto &p : native_) {
            if (!p) continue;
            collectClassNames(p->decls, "");
        }
        computeVirtualMethods();
    }

    void computeVirtualMethods() {
        auto sameMethod = [](const Decl &a, const Decl &b) {
            if (a.kind != Decl::FUNCTION || b.kind != Decl::FUNCTION) return false;
            if (a.name != b.name || a.params.size() != b.params.size()) return false;
            for (size_t i = 0; i < a.params.size(); ++i) {
                if (trim(a.params[i].first.toString()) != trim(b.params[i].first.toString()))
                    return false;
            }
            return true;
        };
        std::function<void(const Decl &, const Decl &)> walkBases =
            [&](const Decl &cls, const Decl &overrider) {
                for (const auto &base : cls.bases) {
                    auto it = classes_.find(base);
                    if (it == classes_.end() || !it->second) continue;
                    const Decl *bd = it->second;
                    for (const auto &bm : bd->members) {
                        if (!bm || bm->kind != Decl::FUNCTION) continue;
                        if (std::find(bm->modifiers.begin(), bm->modifiers.end(), "static") != bm->modifiers.end())
                            continue;
                        if (sameMethod(*bm, overrider)) virtualMethods_.insert(bm.get());
                    }
                    if (walkBases) walkBases(*bd, overrider);
                }
            };
        std::set<const Decl *> seen;
        for (const auto &kv : classes_) {
            const Decl *cls = kv.second;
            if (!cls || !seen.insert(cls).second) continue;
            for (const auto &m : cls->members) {
                if (!m || m->kind != Decl::FUNCTION || !m->isOverride) continue;
                walkBases(*cls, *m);
            }
        }
    }

    void collectClassNames(const std::vector<DeclPtr> &list, const std::string &ns) {
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                classNames_.insert(d->name);
                if (!ns.empty()) classNames_.insert(ns + "::" + d->name);
            } else if (d->kind == Decl::NAMESPACE) {
                collectClassNames(d->nested, ns.empty() ? d->name : ns + "::" + d->name);
            } else if (d->kind == Decl::TEMPLATE || d->kind == Decl::EXTERN_BLOCK) {
                collectClassNames(d->nested, ns);
            }
        }
    }

    void collectNamespaces(const std::vector<DeclPtr> &list, const std::string &ns) {
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                const std::string q = ns.empty() ? d->name : ns + "::" + d->name;
                namespaces_.insert(q);
                namespaces_.insert(d->name);
                collectNamespaces(d->nested, q);
            } else if (d->kind == Decl::TEMPLATE || d->kind == Decl::EXTERN_BLOCK) {
                collectNamespaces(d->nested, ns);
            }
        }
    }

    void collectLocalTypesInStmt(const StmtPtr &s) {
        if (!s) return;
        if (s->kind == Stmt::DECL && s->decl) {
            std::vector<DeclPtr> one{s->decl};
            collectDecls(one, "");
            return;
        }
        for (const auto &b : s->body) collectLocalTypesInStmt(b);
        collectLocalTypesInStmt(s->thenBranch);
        collectLocalTypesInStmt(s->elseBranch);
        collectLocalTypesInStmt(s->init);
        collectLocalTypesInStmt(s->incr);
    }

    void collectDecls(const std::vector<DeclPtr> &list, const std::string &ns) {
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                classNames_.insert(d->name);
                classNames_.insert(ns.empty() ? d->name : ns + "::" + d->name);
                classes_[d->name] = d.get();
                classes_[ns.empty() ? d->name : ns + "::" + d->name] = d.get();
                const std::string q = ns.empty() ? d->name : ns + "::" + d->name;
                for (const auto &m : d->members) {
                    if (!m) continue;
                    if (m->kind == Decl::CLASS || m->kind == Decl::STRUCT ||
                        m->kind == Decl::ENUM) {
                        std::vector<DeclPtr> one{m};
                        collectDecls(one, q);
                    } else if ((m->kind == Decl::FUNCTION || m->kind == Decl::OPERATOR) &&
                               m->body) {
                        collectLocalTypesInStmt(m->body);
                    }
                }
            } else if (d->kind == Decl::ENUM) {
                enumNames_.insert(d->name);
                if (!ns.empty()) enumNames_.insert(ns + "::" + d->name);
            } else if (d->kind == Decl::NAMESPACE) {
                collectDecls(d->nested, ns.empty() ? d->name : ns + "::" + d->name);
            } else if (d->kind == Decl::FUNCTION || d->kind == Decl::OPERATOR) {
                elyFunctions_.insert(d->name);
                if (d->kind == Decl::FUNCTION && d->name == "main" && ns.empty())
                    mainDecl_ = d.get();
                if (d->body) collectLocalTypesInStmt(d->body);
            } else if (d->kind == Decl::TEMPLATE || d->kind == Decl::EXTERN_BLOCK) {
                collectDecls(d->nested, ns);
            }
        }
    }

    std::string normalizeTypeName(std::string s) const {
        s = trim(std::move(s));
        if (!s.empty() && s.front() == '.') s.erase(0, 1);
        s = replaceAll(s, ".", "::");
        std::string out;
        for (char c : s) if (!std::isspace(static_cast<unsigned char>(c))) out.push_back(c);
        if (out.rfind("::", 0) == 0) out.erase(0, 2);
        return out;
    }

    bool isClassType(std::string s) const {
        s = normalizeTypeName(s);
        while (!s.empty() && (s.back() == '*' || s.back() == '&')) s.pop_back();
        const size_t lt = s.find('<');
        if (lt != std::string::npos) s = s.substr(0, lt);
        if (s.rfind("const ", 0) == 0) s = trim(s.substr(6));
        if (classNames_.count(s)) return true;
        const auto pos = s.rfind("::");
        return pos != std::string::npos && classNames_.count(s.substr(pos + 2));
    }

    std::string mapType(const std::string &raw) {
        std::string s = trim(raw);
        if (s.empty()) return "void";
        if (s.rfind("const ", 0) == 0)
            return "const " + mapType(trim(s.substr(6)));
        while (!s.empty() && (s.back() == '*' || s.back() == '&')) {
            char suffix = s.back();
            s.pop_back();
            return mapType(s) + suffix;
        }
        const size_t lt = s.find('<');
        if (lt != std::string::npos && s.back() == '>') {
            const std::string base = normalizeTypeName(s.substr(0, lt));
            const std::string inner = s.substr(lt + 1, s.size() - lt - 2);
            std::vector<std::string> args = splitTopLevel(inner);
            std::string mappedArgs;
            for (size_t i = 0; i < args.size(); ++i) {
                if (i) mappedArgs += ", ";
                mappedArgs += mapType(args[i]);
            }
            if (base == "arr") return "es::arr<" + mappedArgs + ">";
            if (base == "dict") return "es::dict<" + mappedArgs + ">";
            if (base == "Ptr" && !isClassType(base)) return "es::Ptr<" + mappedArgs + ">";
            return base + "<" + mappedArgs + ">";
        }
        std::string b = normalizeTypeName(s);
        if (b == "str" || b == "any" || b == "bool" || b == "char" ||
            b == "int" || b == "uint" || b == "short" || b == "ushort" ||
            b == "long" || b == "byte" || b == "ubyte" || b == "more" ||
            b == "umore" || b == "sizeT" || b == "flt" || b == "double" ||
            b == "float" || b == "noised" || b == "void" || b == "error" ||
            b == "atom" || b == "sentinel")
            return b;
        if (b == "ForeignObject") return "es::ForeignObject";
        if (b == "arr" || b == "dict" || b == "Ptr") return b;
        return b;
    }

    std::string typeOf(const TypeRef &t) {
        if (t.empty()) return "void";
        return mapType(t.toString());
    }

    std::string exprTypeName(const Expr &e) const {
        if (const auto *x = ir_.expression(&e)) return x->type.name;
        return {};
    }

    std::string exprCastTypeName(const Expr &e) const {
        if (const auto *x = ir_.expression(&e))
            return x->castTo.empty() ? x->type.name : x->castTo;
        return {};
    }

    std::string cppTypeOfExpr(const Expr &e) {
        std::string n = exprTypeName(e);
        return n.empty() ? "auto" : mapType(n);
    }

    std::string fieldType(const Decl &d) {
        std::string t = typeOf(d.ret);
        if (std::find(d.modifiers.begin(), d.modifiers.end(), "const") != d.modifiers.end() &&
            t.rfind("const ", 0) != 0)
            t = "const " + t;
        if (std::find(d.modifiers.begin(), d.modifiers.end(), "heap") != d.modifiers.end()) {
            if (isClassType(d.ret.toString()) && !isStackClassType(d.ret.toString()))
                return "::es::Ptr<" + t + ">";
            if (!t.empty() && t.back() != '*') t += "*";
        }
        return t;
    }

    const Decl *classDeclForType(std::string raw) const {
        raw = normalizeTypeName(raw);
        if (raw.rfind("const ", 0) == 0) raw = trim(raw.substr(6));
        while (!raw.empty() && (raw.back() == '*' || raw.back() == '&')) raw.pop_back();
        const size_t lt = raw.find('<');
        if (lt != std::string::npos) raw = raw.substr(0, lt);
        auto it = classes_.find(raw);
        if (it != classes_.end()) return it->second;
        const size_t pos = raw.rfind("::");
        if (pos != std::string::npos) {
            it = classes_.find(raw.substr(pos + 2));
            if (it != classes_.end()) return it->second;
        }
        return nullptr;
    }

    bool isStackClassType(std::string raw) const {
        const Decl *cd = classDeclForType(raw);
        return cd && std::find(cd->modifiers.begin(), cd->modifiers.end(), "stack") != cd->modifiers.end();
    }

    // A GC-managed binding/reference: explicit `heap` storage, or a binding
    // initialized with `new` for a non-stack class.  Such bindings must hold
    // es::Ptr<T> so the GC root set and the object's TypeInfo stay alive;
    // copying `*es::make<T>()` into a plain T value loses the GC root.
    bool isHeapPtrVar(const Stmt &s) const {
        if (s.type.empty()) return false;
        const std::string raw = s.type.toString();
        if (!isClassType(raw) || isStackClassType(raw)) return false;
        if (s.storage == "heap") return true;
        return s.initExpr && s.initExpr->kind == Expr::NEW_EXPR;
    }

    std::string funcName(const std::string &name) const {
        if (name == "main") return "ely_main";
        return name;
    }

    std::string callName(const std::string &name) const {
        if (name == "main") return "ely_main";
        if (elyFunctions_.count(name)) return "ely::" + name;
        return name;
    }

    std::string prefixModifiers(const Decl &d, bool method) {
        std::string out;
        // Top-level functions keep their Ely names and external symbol names;
        // `static` is meaningful only for class/struct methods here.
        if (method && std::find(d.modifiers.begin(), d.modifiers.end(), "static") != d.modifiers.end())
            out += "static ";
        const bool hasVirtual = std::find(d.modifiers.begin(), d.modifiers.end(), "virtual") != d.modifiers.end();
        if (hasVirtual || (method && virtualMethods_.count(&d))) out += "virtual ";
        return out;
    }

    std::string suffixModifiers(const Decl &d, bool method) {
        std::string out;
        if (method && std::find(d.modifiers.begin(), d.modifiers.end(), "const") != d.modifiers.end())
            out += " const";
        if (method) {
            const bool explicitOverride =
                std::find(d.modifiers.begin(), d.modifiers.end(), "override") != d.modifiers.end();
            if (d.isOverride || explicitOverride) out += " override";
        }
        for (const auto &m : d.modifiers) {
            if (m == "sealed" || m == "final") out += " final";
        }
        return out;
    }

    std::string defaultValueForType(const TypeRef &t) {
        const std::string ty = mapType(t.toString());
        if (ty == "bool") return "false";
        if (ty == "char") return "'\\0'";
        if (ty == "str" || ty.find("ystr") != std::string::npos) return "\"\"";
        if (ty == "int" || ty == "uint" || ty == "short" || ty == "ushort" ||
            ty == "long" || ty == "byte" || ty == "ubyte" || ty == "more" ||
            ty == "umore" || ty == "sizeT" || ty == "flt" || ty == "double" ||
            ty == "float" || ty == "noised")
            return "0";
        if (ty == "any") return "{}";
        return "{}";
    }

    std::string templateHeader(const Decl &d) const {
        if (d.templateParams.empty()) return {};
        std::string out = "template <";
        for (size_t i = 0; i < d.templateParams.size(); ++i) {
            if (i) out += ", ";
            std::string p = d.templateParams[i];
            if (p.size() > 3 && p.compare(p.size() - 3, 3, "...") == 0)
                out += "typename... " + p.substr(0, p.size() - 3);
            else
                out += "typename " + p;
        }
        out += ">\n";
        return out;
    }

    std::string params(const Decl &d, bool withDefaults = true) {
        std::string out;
        for (size_t i = 0; i < d.params.size(); ++i) {
            if (i) out += ", ";
            if (d.variadic && i + 1 == d.params.size()) {
                // Go-style variadic parameter over a C++ template type pack:
                // `void f(args ...Args)` -> `Args... args` (not arr<any>).
                std::string elem = d.params[i].first.toString();
                if (!elem.empty() && elem.compare(elem.size() > 3 ? elem.size() - 3 : 0,
                                                  elem.size() >= 3 ? 3 : 0, "...") == 0)
                    elem = elem.substr(0, elem.size() - 3);
                out += elem + "...";
                if (!d.params[i].second.empty()) out += " " + d.params[i].second;
                else out += " __arg" + std::to_string(i);
                continue;
            }
            std::string ptype = mapType(d.params[i].first.toString());
            if (i < d.paramsHeap.size() && d.paramsHeap[i] &&
                isClassType(d.params[i].first.toString()) &&
                !isStackClassType(d.params[i].first.toString()))
                ptype = "::es::Ptr<" + ptype + ">";
            out += ptype;
            if (!d.params[i].second.empty()) out += " " + d.params[i].second;
            else out += " __arg" + std::to_string(i);
            if (withDefaults && i < d.defaultArgs.size() && d.defaultArgs[i]) {
                std::string def = emitExpr(*d.defaultArgs[i]);
                if (def.empty() || def.front() == '.' || def.find(".__") != std::string::npos)
                    def = defaultValueForType(d.params[i].first);
                out += " = " + def;
            }
        }
        return out;
    }

    std::string signature(const Decl &d, bool method, bool nameOnly = false,
                          bool withDefaults = true) {
        if (d.kind == Decl::FUNCTION) {
            std::string ret = d.isCtor || d.isDtor ? "" : typeOf(d.ret) + " ";
            std::string name;
            if (d.isCtor || d.isDtor) name = d.name;
            else name = funcName(d.name);
            if (d.isOperator) name = "operator" + d.operatorString;
            if (nameOnly) return name;
            return prefixModifiers(d, method) + ret + name + "(" + params(d, withDefaults) + ")" +
                   suffixModifiers(d, method);
        }
        if (d.kind == Decl::OPERATOR) {
            return prefixModifiers(d, method) + typeOf(d.ret) + " operator" + d.operatorString +
                   "(" + params(d, withDefaults) + ")" + suffixModifiers(d, method);
        }
        return {};
    }

    std::string ctorInitializerList(const Decl &cls, const Decl &ctor, const Stmt &body) {
        std::string out;
        // Base constructors first: pass derived constructor parameters or
        // overridden/unwait field initializers for the base's ctor params.
        for (const auto &baseName : cls.bases) {
            auto bit = classes_.find(baseName);
            if (bit == classes_.end() || !bit->second) continue;
            const Decl *bd = bit->second;
            const Decl *bctor = nullptr;
            for (const auto &bm : bd->members) {
                if (bm && bm->kind == Decl::FUNCTION && bm->isCtor) { bctor = bm.get(); break; }
            }
            if (!bctor) continue;
            std::string baseArgs;
            for (size_t pi = 0; pi < bctor->params.size(); ++pi) {
                const std::string pname = bctor->params[pi].second;
                std::string val;
                for (const auto &own : cls.members) {
                    if (!own || own->kind != Decl::VARIABLE || own->name != pname) continue;
                    const bool wait = std::find(own->modifiers.begin(), own->modifiers.end(), "wait") != own->modifiers.end();
                    if (wait) continue;
                    if (own->initExpr) val = emitExpr(*own->initExpr);
                    break;
                }
                if (val.empty()) {
                    bool ctorParam = false;
                    for (const auto &cp : ctor.params) if (cp.second == pname) ctorParam = true;
                    if (ctorParam) val = pname;
                    else if (pi < bctor->defaultArgs.size() && bctor->defaultArgs[pi])
                        val = emitExpr(*bctor->defaultArgs[pi]);
                }
                if (val.empty()) val = defaultValueForType(bctor->params[pi].first);
                if (!baseArgs.empty()) baseArgs += ", ";
                baseArgs += val;
            }
            if (!baseArgs.empty() || bctor->params.empty()) {
                if (!out.empty()) out += ", ";
                out += baseName + "(" + baseArgs + ")";
            }
        }
        auto add = [&](const std::string &field, const Expr &val) {
            bool own = false;
            for (const auto &m : cls.members) {
                if (!m || m->kind != Decl::VARIABLE || m->name != field) continue;
                if (std::find(m->modifiers.begin(), m->modifiers.end(), "static") != m->modifiers.end())
                    continue;
                // `unwait` overrides an inherited wait field; it is not a
                // new C++ member, so it cannot appear in the member-init list.
                if (std::find(m->modifiers.begin(), m->modifiers.end(), "unwait") != m->modifiers.end())
                    continue;
                own = true;
                break;
            }
            if (!own) return;
            if (!out.empty()) out += ", ";
            out += field + "(" + emitExpr(val) + ")";
        };
        for (const auto &s : body.body) {
            if (!s || s->kind != Stmt::EXPR_STMT || !s->expr) continue;
            const Expr &e = *s->expr;
            if (e.kind != Expr::ASSIGN) continue;
            const std::string &op = e.op.empty() ? e.text : e.op;
            if (op != "=" && op != "named") continue;
            if (!e.target || e.target->kind != Expr::MEMBER) continue;
            if (!e.target->base || e.target->base->kind != Expr::THIS) continue;
            if (e.target->members.size() != 1 || !e.value) continue;
            add(e.target->members[0], *e.value);
        }
        return out;
    }

    std::string memberAccess(const Decl &d) const {
        for (const auto &m : d.modifiers)
            if (m == "public" || m == "protected" || m == "private") return m;
        return {};
    }

    std::string methodHeaderSignature(const Decl &d) {
        std::string sig = signature(d, true);
        if (d.isCtor && sig.rfind("explicit ", 0) != 0)
            sig = "explicit " + sig;
        return sig;
    }

    std::string methodDefinitionSignature(const Decl &d, const std::string &qclass) {
        std::string name;
        if (d.isDtor) name = qclass + "::~" + d.name;
        else if (d.isCtor) name = qclass + "::" + d.name;
        else if (d.kind == Decl::OPERATOR) name = qclass + "::operator" + d.operatorString;
        else name = qclass + "::" + d.name;
        std::string ret = (d.isCtor || d.isDtor) ? "" : typeOf(d.ret) + " ";
        std::string suffix;
        if (std::find(d.modifiers.begin(), d.modifiers.end(), "const") != d.modifiers.end())
            suffix = " const";
        return ret + name + "(" + params(d, false) + ")" + suffix;
    }

    std::string emitExpr(const Expr &e) {
        switch (e.kind) {
            case Expr::INT_LIT:
            case Expr::FLT_LIT:
            case Expr::BOOL_LIT:
                return e.text;
            case Expr::IDENT: {
                // Leading `.` is Ely's root-scope marker (`.str`,
                // `.__elystd.io.print`); separators are C++ scope `::`.
                if (!e.text.empty() && e.text[0] == '.') {
                    std::string path = e.text.substr(1);
                    std::string out = "::";
                    for (char ch : path) {
                        if (ch == '.') out += "::";
                        else out += ch;
                    }
                    return out;
                }
                if (activePackParams_.count(e.text)) return e.text + "...";
                return e.text;
            }
            case Expr::CHAR_LIT:
                return e.text == "\\0" ? "'\\0'" : "'" + e.text + "'";
            case Expr::STR_LIT:
                return "\"" + escapeString(e.text) + "\"";
            case Expr::THIS:
                if (currentMethodStatic_ && currentClass_) return currentClass_->name;
                return "this";
            case Expr::NULLPTR:
                return "nullptr";
            case Expr::INTERP_STR: {
                std::string s = "str()";
                for (const auto &p : e.parts) {
                    if (!p) continue;
                    if (p->kind == Expr::STR_LIT) s += " + str(\"" + escapeString(p->text) + "\")";
                    else s += " + str(" + emitExpr(*p) + ")";
                }
                return s;
            }
            case Expr::BINARY: {
                const std::string op = e.op.empty() ? e.text : e.op;
                std::string l = emitExpr(*e.lhs);
                std::string r = emitExpr(*e.rhs);
                // Heap bindings are stored as es::Ptr<T> but are used as T
                // values in the language (members use `->`, operators unwrap).
                auto unwrapPtr = [&](const Expr *x, std::string &out) {
                    if (!x) return;
                    const auto *xi = ir_.expression(x);
                    if (xi && xi->type.repr == Elica::IR::RuntimeRepr::PtrHandle)
                        out = "(*" + out + ")";
                };
                unwrapPtr(e.lhs.get(), l);
                unwrapPtr(e.rhs.get(), r);
                return "(" + l + " " + op + " " + r + ")";
            }
            case Expr::UNARY: {
                const std::string op = e.op.empty() ? e.text : e.op;
                if (op == "sizeof")
                    return e.newType.empty() ? "sizeof(" + emitExpr(*e.lhs) + ")"
                                             : "sizeof(" + typeOf(e.newType) + ")";
                if (op == "delete")
                    return e.newBrackets ? "delete[] " + emitExpr(*e.lhs)
                                         : "delete " + emitExpr(*e.lhs);
                std::string operand = emitExpr(*e.lhs);
                if (e.lhs) {
                    const auto *xi = ir_.expression(e.lhs.get());
                    if (xi && xi->type.repr == Elica::IR::RuntimeRepr::PtrHandle &&
                        (op == "!" || op == "-" || op == "+" || op == "~"))
                        operand = "(*" + operand + ")";
                }
                return op + operand;
            }
            case Expr::ASSIGN: {
                const std::string op = e.op.empty() ? e.text : e.op;
                if (op == "named") return emitExpr(*e.target) + " = " + emitExpr(*e.value);
                return emitExpr(*e.target) + " " + op + " " + emitExpr(*e.value);
            }
            case Expr::TERNARY:
                return "(" + emitExpr(*e.cond) + " ? " + emitExpr(*e.thenBranch) +
                       " : " + emitExpr(*e.elseBranch) + ")";
            case Expr::CALL: {
                std::string callee;
                bool templateStaticHandled = false;
                if (e.callee && e.callee->kind == Expr::MEMBER && e.callee->base &&
                    e.callee->base->kind == Expr::IDENT && !e.callee->members.empty()) {
                    const std::string mfull = e.callee->members.front();
                    const size_t lt = mfull.find('<');
                    if (lt != std::string::npos && mfull.back() == '>') {
                        const std::string mbase = mfull.substr(0, lt);
                        const std::string targs = mfull.substr(lt + 1, mfull.size() - lt - 2);
                        auto it = classes_.find(e.callee->base->text);
                        if (it != classes_.end() && it->second && !it->second->templateParams.empty() &&
                            splitTopLevel(targs).size() == it->second->templateParams.size()) {
                            callee = emitExpr(*e.callee->base) + "<" + targs + ">::" + mbase;
                            templateStaticHandled = true;
                        }
                    }
                }
                if (!templateStaticHandled) {
                    if (e.callee && e.callee->kind == Expr::MEMBER &&
                        e.callee->base && !e.callee->members.empty()) {
                        const auto *bi = ir_.expression(e.callee->base.get());
                        if (bi && bi->type.repr == Elica::IR::RuntimeRepr::Dict) {
                            callee = emitExpr(*e.callee->base);
                            for (const auto &m : e.callee->members)
                                callee += "." + m;
                        }
                    }
                    if (!callee.empty()) {
                        // Dict runtime methods (`d.length()`, `d.has(...)`).
                    } else if (e.callee && e.callee->kind == Expr::IDENT) {
                        if (e.callee->text == "except") callee = "::except";
                        else callee = callName(e.callee->text);
                    } else {
                        callee = emitExpr(*e.callee);
                    }
                }
                std::string args;
                for (size_t i = 0; i < e.args.size(); ++i) {
                    if (i) args += ", ";
                    args += emitExpr(*e.args[i]);
                }
                return callee + "(" + args + ")";
            }
            case Expr::INDEX: {
                std::string b = emitExpr(*e.base);
                if (const auto *bi = ir_.expression(e.base.get())) {
                    if (bi->type.repr == Elica::IR::RuntimeRepr::PtrHandle)
                        b = "(*" + b + ")";
                }
                return b + "[" + emitExpr(*e.index) + "]";
            }
            case Expr::MEMBER: {
                if (e.base && !e.members.empty()) {
                    const auto *bi = ir_.expression(e.base.get());
                    if (bi && bi->type.repr == Elica::IR::RuntimeRepr::Dict) {
                        const std::string b = emitExpr(*e.base);
                        const std::string key = e.members.front();
                        const std::string keyLit = "::str(\"" + escapeString(key) + "\")";
                        if (e.isCached)
                            return "__ELY_DICT_GET_FIELD(&(" + b + "), (" + keyLit + ").getAtom())";
                        return b + "[" + keyLit + "]";
                    }
                }
                std::string base;
                const std::string op = e.op.empty() ? e.text : e.op;
                std::string sep = e.isArrow ? "->" : (op == "::" ? "::" : ".");
                if (e.base && e.base->kind == Expr::THIS && currentMethodStatic_ && currentClass_) {
                    base = currentClass_->name;
                    sep = "::";
                } else {
                    base = emitExpr(*e.base);
                }
                if (e.base && e.base->kind == Expr::THIS && !currentMethodStatic_) sep = "->";
                else if (e.base && e.base->kind == Expr::IDENT &&
                         (e.base->text == "std" || e.base->text == "es" ||
                          e.base->text == "__elystd" ||
                          (!e.base->text.empty() && e.base->text[0] == '.') ||
                          classNames_.count(e.base->text) ||
                          enumNames_.count(e.base->text) ||
                          namespaces_.count(e.base->text)))
                    sep = "::";
                else if (e.base) {
                    if (const auto *x = ir_.expression(e.base.get())) {
                        if (x->type.repr == Elica::IR::RuntimeRepr::PtrHandle) sep = "->";
                    }
                }
                if (!e.isArrow && base.rfind("::", 0) == 0) sep = "::";
                auto isScopeExpr = [&](const Expr *x, auto &&self) -> bool {
                    if (!x) return false;
                    if (x->kind == Expr::IDENT)
                        return classNames_.count(x->text) || enumNames_.count(x->text) ||
                               namespaces_.count(x->text);
                    if (x->kind == Expr::MEMBER && x->base) return self(x->base.get(), self);
                    return false;
                };
                if (!e.isArrow && e.base && isScopeExpr(e.base.get(), isScopeExpr))
                    sep = "::";
                for (const auto &m : e.members) base += sep + m;
                return base;
            }
            case Expr::INC_DEC: {
                const std::string op = e.op.empty() ? e.text : e.op;
                return e.isPrefix ? op + emitExpr(*e.lhs) : emitExpr(*e.lhs) + op;
            }
            case Expr::NEW_EXPR: {
                const std::string target = typeOf(e.newType);
                std::string args;
                for (size_t i = 0; i < e.args.size(); ++i) {
                    if (i) args += ", ";
                    args += emitExpr(*e.args[i]);
                }
                if (e.newBrackets) {
                    const std::string size = e.arraySize ? emitExpr(*e.arraySize) : "";
                    return "new " + target + "[" + size + "]";
                }
                std::string baseName = target;
                const size_t lt = baseName.find('<');
                if (lt != std::string::npos) baseName = baseName.substr(0, lt);
                const Decl *cd = nullptr;
                auto cit = classes_.find(baseName);
                if (cit != classes_.end()) cd = cit->second;
                const bool stackClass = cd &&
                    std::find(cd->modifiers.begin(), cd->modifiers.end(), "stack") != cd->modifiers.end();
                if (stackClass) return target + "(" + args + ")";
                if (isClassType(target) && !target.empty())
                    return "::es::make<" + target + ">(::es::TypeInfoOf<" + target +
                           ">::get()" + (args.empty() ? "" : ", " + args) + ")";
                return "new " + target + "(" + args + ")";
            }
            case Expr::SIZEOF:
                if (!e.newType.empty()) return "sizeof(" + typeOf(e.newType) + ")";
                return "sizeof(" + emitExpr(*e.lhs) + ")";
            case Expr::ARRAY_LIT: {
                std::string t = mapType(exprCastTypeName(e));
                if (t == "auto" || t.empty()) t = "es::arr<int>";
                std::string s = t + "{";
                for (size_t i = 0; i < e.arrayItems.size(); ++i) {
                    if (i) s += ", ";
                    s += emitExpr(*e.arrayItems[i]);
                }
                return s + "}";
            }
            case Expr::DICT_LIT: {
                std::string t = mapType(exprCastTypeName(e));
                if (t == "auto" || t.empty()) t = "es::dict<int>";
                if (e.dictItems.empty()) return t + "{}";
                std::string s = t + "::finished({";
                for (size_t i = 0; i < e.dictItems.size(); ++i) {
                    if (i) s += ", ";
                    s += "{" + emitExpr(*e.dictItems[i].first) + ", " +
                         emitExpr(*e.dictItems[i].second) + "}";
                }
                return s + "})";
            }
            case Expr::LAMBDA: {
                std::string params;
                for (size_t i = 0; i < e.lambdaParams.size(); ++i) {
                    if (i) params += ", ";
                    const auto &p = e.lambdaParams[i];
                    params += p.first.empty() ? "auto" : typeOf(p.first);
                    params += " " + p.second;
                }
                std::string out = "[&](" + params + ")";
                if (e.lambdaExprBody && e.lambdaExpr) {
                    out += " { return " + emitExpr(*e.lambdaExpr) + "; }";
                } else if (e.lambdaBody) {
                    out += " " + emitStmt(*e.lambdaBody, 0);
                } else {
                    out += " {}";
                }
                return out;
            }
            case Expr::NATIVE:
            case Expr::RAW:
                return "0";
        }
        return "0";
    }

    std::string nativeBlock(const Decl &d) {
        return nativeText(d.nativeCode, d.nativeLang);
    }

    std::string emitStmt(const Stmt &s, int indent) {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        auto body = [&](const StmtPtr &b) {
            return b ? emitStmt(*b, indent + 1) : "";
        };
        switch (s.kind) {
            case Stmt::BLOCK: {
                std::string out = "{\n";
                for (const auto &b : s.body) out += emitStmt(*b, indent + 1);
                out += pad + "}";
                return out;
            }
            case Stmt::VAR_DECL: {
                const bool heapPtr = isHeapPtrVar(s);
                const std::string elemType = s.type.empty() ? "auto" : typeOf(s.type);
                std::string type = heapPtr ? ("::es::Ptr<" + elemType + ">") :
                                   (s.type.empty() ? "auto" : elemType);
                std::string init;
                if (s.initExpr) {
                    init = emitExpr(*s.initExpr);
                    if (heapPtr) {
                        if (s.initExpr->kind != Expr::NEW_EXPR) {
                            const auto *ix = ir_.expression(s.initExpr.get());
                            if (!ix || ix->type.repr != Elica::IR::RuntimeRepr::PtrHandle) {
                                init = "::es::make<" + elemType + ">(::es::TypeInfoOf<" +
                                       elemType + ">::get(), " + init + ")";
                            }
                        }
                    } else if (type != "auto" && s.initExpr->kind == Expr::NEW_EXPR &&
                        isClassType(s.type.toString()) && init.rfind("::es::make<", 0) == 0)
                        init = "*" + init;
                }
                std::string out = pad + type + " " + s.name;
                if (s.initExpr) out += " = " + init;
                return out + ";\n";
            }
            case Stmt::EXPR_STMT:
                return pad + emitExpr(*s.expr) + ";\n";
            case Stmt::IF: {
                std::string out = pad + "if (" + emitExpr(*s.cond) + ") " +
                                  emitStmt(*s.thenBranch, indent) + "\n";
                if (s.elseBranch) out += pad + "else " + emitStmt(*s.elseBranch, indent) + "\n";
                return out;
            }
            case Stmt::WHILE: {
                std::string out = pad + "while (" + emitExpr(*s.cond) + ") {\n";
                out += pad + "    ::es::getGC().safePoint();\n";
                if (!s.body.empty()) out += emitStmt(*s.body[0], indent + 1);
                out += pad + "}\n";
                return out;
            }
            case Stmt::DO: {
                std::string out = pad + "do {\n";
                out += pad + "    ::es::getGC().safePoint();\n";
                if (!s.body.empty()) out += emitStmt(*s.body[0], indent + 1);
                out += pad + "} while (" + emitExpr(*s.cond) + ");\n";
                return out;
            }
            case Stmt::FOR: {
                std::string init = s.init ? emitStmt(*s.init, 0) : ";\n";
                init = trim(init);
                if (!init.empty() && init.back() == ';') init.pop_back();
                std::string incr = s.incr ? trim(emitStmt(*s.incr, 0)) : "";
                if (!incr.empty() && incr.back() == ';') incr.pop_back();
                std::string out = pad + "for (" + init + "; " +
                    (s.cond ? emitExpr(*s.cond) : "") + "; " +
                    incr + ") {\n";
                out += pad + "    ::es::getGC().safePoint();\n";
                if (!s.body.empty()) out += emitStmt(*s.body[0], indent + 1);
                out += pad + "}\n";
                return out;
            }
            case Stmt::FOR_IN: {
                std::string out = pad + "for (auto& " +
                    (s.name.empty() ? std::string("__item") : s.name) +
                    " : " + emitExpr(*s.expr) + ") {\n";
                out += pad + "    ::es::getGC().safePoint();\n";
                if (!s.body.empty()) out += emitStmt(*s.body[0], indent + 1);
                out += pad + "}\n";
                return out;
            }
            case Stmt::RETURN:
                return pad + "return" + (s.expr ? " " + emitExpr(*s.expr) : "") + ";\n";
            case Stmt::BREAK:
                return pad + "break;\n";
            case Stmt::CONTINUE:
                return pad + "continue;\n";
            case Stmt::RAISE: {
                std::string err = "UnknownError";
                if (s.expr) {
                    if (s.expr->kind == Expr::IDENT) err = s.expr->text;
                    else err = emitExpr(*s.expr);
                }
                std::string minimal;
                if (const auto *st = ir_.statement(&s)) minimal = st->minimalReturn;
                return pad + "doraise(" + err + ", " + minimal + ");\n";
            }
            case Stmt::NATIVE_CODE:
                return pad + nativeText(s.nativeCode, s.nativeLang) + "\n";
            case Stmt::EMPTY:
                return pad + ";\n";
            case Stmt::DECL: {
                if (!s.decl) return "";
                if (s.decl->kind == Decl::CLASS || s.decl->kind == Decl::STRUCT)
                    return pad + classDecl(*s.decl, "", true);
                if (s.decl->kind == Decl::ENUM)
                    return enumDecl(*s.decl, indent);
                return "";
            }
            case Stmt::RAW:
                return pad + s.raw + "\n";
            default:
                return pad + ";\n";
        }
    }

    std::string enumDecl(const Decl &d, int indent = 0) {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        std::string out = pad + "enum class " + d.name + " {\n";
        for (size_t i = 0; i < d.enumItems.size(); ++i) {
            out += pad + "    " + d.enumItems[i];
            if (i < d.enumValues.size() && d.enumValues[i]) {
                out += " = " + emitExpr(*d.enumValues[i]);
            }
            if (i + 1 < d.enumItems.size()) out += ",";
            out += "\n";
        }
        out += pad + "};\n";
        return out;
    }

    std::string classDecl(const Decl &d, const std::string &ns = "", bool local = false) {
        const std::string qclass = ns.empty() ? d.name : (ns + "::" + d.name);
        const bool isTemplate = !d.templateParams.empty();
        std::string out = templateHeader(d);
        out += (d.kind == Decl::STRUCT ? "struct " : "class ") + d.name;
        if (!d.bases.empty() || !d.baseName.empty()) {
            out += " : ";
            std::vector<std::string> bs = d.bases;
            if (bs.empty() && !d.baseName.empty()) bs.push_back(d.baseName);
            for (size_t i = 0; i < bs.size(); ++i) {
                if (i) out += ", ";
                std::string access = (i < d.baseAccesses.size())
                    ? d.baseAccesses[i]
                    : (d.kind == Decl::STRUCT ? "public" : "private");
                if (access != "public" && access != "protected" && access != "private")
                    access = d.kind == Decl::STRUCT ? "public" : "private";
                out += access + " " + normalizeTypeName(bs[i]);
            }
        }
        bool hasCtor = false;
        for (const auto &m : d.members) if (m && m->kind == Decl::FUNCTION && m->isCtor) hasCtor = true;
        out += " {\n";
        std::string currentAccess = "public";
        if (d.kind == Decl::CLASS) out += "public:\n";
        for (const auto &m : d.members) {
            if (!m) continue;
            const std::string access = memberAccess(*m);
            if (!access.empty() && access != currentAccess) {
                out += "    " + access + ":\n";
                currentAccess = access;
            }
            if (m->kind == Decl::CLASS || m->kind == Decl::STRUCT) {
                out += classDecl(*m, qclass, local);
            } else if (m->kind == Decl::ENUM) {
                out += enumDecl(*m, 1);
            } else if (m->kind == Decl::VARIABLE) {
                if (std::find(m->modifiers.begin(), m->modifiers.end(), "temp") != m->modifiers.end())
                    continue;
                // An `unwait` field reuses the inherited base field; emitting
                // a second member would create C++ name shadowing and duplicate
                // TypeInfo field descriptors.
                if (std::find(m->modifiers.begin(), m->modifiers.end(), "unwait") != m->modifiers.end())
                    continue;
                std::string ft = fieldType(*m);
                const bool isStatic = std::find(m->modifiers.begin(), m->modifiers.end(), "static") != m->modifiers.end();
                const bool isConst = std::find(m->modifiers.begin(), m->modifiers.end(), "const") != m->modifiers.end() ||
                                     m->ret.isConst || ft.rfind("const ", 0) == 0;
                std::string line = "    ";
                if (isStatic) {
                    if (isTemplate) line += "inline static ";
                    else line += "static ";
                }
                if (isConst && ft.rfind("const ", 0) != 0)
                    line += "const ";
                line += ft + " " + m->name;
                if (!isStatic && m->initExpr && (!hasCtor || isConst))
                    line += " = " + emitExpr(*m->initExpr);
                out += line + ";\n";
                if (isStatic && !isTemplate) {
                    std::string def;
                    if (isConst && ft.rfind("const ", 0) != 0) def += "const ";
                    def += ft + " " + qclass + "::" + m->name;
                    if (m->initExpr) def += " = " + emitExpr(*m->initExpr);
                    staticDefs_.push_back(def + ";");
                }
            } else if (m->kind == Decl::FUNCTION || m->kind == Decl::OPERATOR) {
                std::string sig = methodHeaderSignature(*m);
                if (sig.empty()) continue;
                if (!m->templateParams.empty())
                    out += "    " + templateHeader(*m);
                std::string line = "    " + sig;
                const bool isAbstract = std::find(m->modifiers.begin(), m->modifiers.end(), "abstract") != m->modifiers.end();
                if (isAbstract) {
                    if (line.find("virtual ") == std::string::npos)
                        line = "    virtual " + sig;
                    out += line + " = 0;\n";
                } else if (m->body && (isTemplate || !m->templateParams.empty() || local)) {
                    const Decl *savedClass = currentClass_;
                    const bool savedStatic = currentMethodStatic_;
                    auto savedPacks = activePackParams_;
                    currentClass_ = &d;
                    currentMethodStatic_ = std::find(m->modifiers.begin(), m->modifiers.end(), "static") != m->modifiers.end();
                    if (m->variadic && !m->params.empty() && !m->params.back().second.empty())
                        activePackParams_.insert(m->params.back().second);
                    out += line + " " + emitStmt(*m->body, 1) + "\n";
                    activePackParams_ = savedPacks;
                    currentClass_ = savedClass;
                    currentMethodStatic_ = savedStatic;
                } else if (m->body) {
                    out += line + ";\n";
                    const std::string defSig = templateHeader(*m) + methodDefinitionSignature(*m, qclass);
                    const Decl *savedClass = currentClass_;
                    const bool savedStatic = currentMethodStatic_;
                    auto savedPacks = activePackParams_;
                    currentClass_ = &d;
                    currentMethodStatic_ = std::find(m->modifiers.begin(), m->modifiers.end(), "static") != m->modifiers.end();
                    if (m->variadic && !m->params.empty() && !m->params.back().second.empty())
                        activePackParams_.insert(m->params.back().second);
                    std::string init;
                    if (m->isCtor) init = ctorInitializerList(d, *m, *m->body);
                    std::string body = emitStmt(*m->body, 0);
                    activePackParams_ = savedPacks;
                    currentClass_ = savedClass;
                    currentMethodStatic_ = savedStatic;
                    methodDefs_.push_back(defSig +
                        (init.empty() ? std::string() : " : " + init) + " " + body);
                } else {
                    out += line + ";\n";
                }
            }
        }
        out += "};\n";
        return out;
    }

    std::string functionPrototype(const Decl &d) {
        if (d.name == "__ely_init") return {};
        std::string out = templateHeader(d);
        std::string sig = signature(d, false);
        if (sig.empty()) return {};
        return out + sig + ";\n";
    }

    std::string functionDefinition(const Decl &d) {
        if (!d.body || d.name == "__ely_init") return {};
        std::string out = templateHeader(d);
        std::string sig = signature(d, false, false, false);
        auto savedPacks = activePackParams_;
        if (d.variadic && !d.params.empty() && !d.params.back().second.empty())
            activePackParams_.insert(d.params.back().second);
        if (sig.empty()) return {};
        std::string body = emitStmt(*d.body, 0);
        if (d.name == "main" && typeOf(d.ret) != "void") {
            const size_t close = body.rfind('}');
            if (close != std::string::npos)
                body.insert(close, "    return 0;\n");
        }
        activePackParams_ = savedPacks;
        out += sig + " " + body + "\n";
        return out;
    }

    std::string nativeBlocks(const std::vector<DeclPtr> &list, const std::string &ns,
                             bool insideNamespace) {
        std::string out;
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::NATIVE_BLOCK) {
                if (insideNamespace) out += "namespace " + ns + " {\n" + nativeBlock(*d) + "\n}\n";
                else out += nativeBlock(*d) + "\n";
            } else if (d->kind == Decl::NAMESPACE) {
                const std::string q = ns.empty() ? d->name : ns + "::" + d->name;
                out += nativeBlocks(d->nested, q, true);
            }
        }
        return out;
    }

    std::string prototypes(const std::vector<DeclPtr> &list, const std::string &ns) {
        std::string out;
        std::string wrapped;
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                out += prototypes(d->nested, ns.empty() ? d->name : ns + "::" + d->name);
            } else if (d->kind == Decl::FUNCTION || d->kind == Decl::OPERATOR) {
                wrapped += functionPrototype(*d);
            }
        }
        if (wrapped.empty()) return out;
        if (!ns.empty()) return out + namespaceOpen(ns) + wrapped + namespaceClose(ns);
        // Free Ely functions keep their exact names inside our `ely` namespace;
        // this avoids collisions with C/C++ stdlib globals such as abs(double).
        std::string freePart, elyPart;
        for (const auto &d : list) {
            if (!d || (d->kind != Decl::FUNCTION && d->kind != Decl::OPERATOR)) continue;
            std::string p = functionPrototype(*d);
            if (d->name == "main") freePart += p;
            else elyPart += p;
        }
        if (!elyPart.empty()) out += namespaceOpen("ely") + elyPart + namespaceClose("ely");
        return out + freePart;
    }

    std::string classDecls(const std::vector<DeclPtr> &list, const std::string &ns) {
        std::string out;
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                out += namespaceOpen(d->name);
                out += classDecls(d->nested, ns.empty() ? d->name : ns + "::" + d->name);
                out += namespaceClose(d->name);
            } else if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                out += classDecl(*d, ns);
            } else if (d->kind == Decl::ENUM) {
                out += enumDecl(*d, 0);
            }
        }
        return out;
    }

    std::string namespaceOpen(const std::string &ns) const {
        std::string out;
        std::string cur;
        for (size_t i = 0; i < ns.size(); ++i) {
            if (ns[i] == ':' && i + 1 < ns.size() && ns[i + 1] == ':') {
                out += "namespace " + cur + " {\n"; cur.clear(); ++i;
            } else cur.push_back(ns[i]);
        }
        if (!cur.empty()) out += "namespace " + cur + " {\n";
        return out;
    }

    std::string namespaceClose(const std::string &ns) const {
        std::string out;
        for (size_t i = 0; i + 1 < ns.size(); ++i)
            if (ns[i] == ':' && ns[i + 1] == ':') { out += "}\n"; ++i; }
        if (!ns.empty()) out += "}\n";
        return out;
    }

    std::string definitions(const std::vector<DeclPtr> &list, const std::string &ns,
                            bool sourceMode) {
        std::string out;
        std::string freeBody, elyBody;
        std::string nsBody;
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                out += definitions(d->nested, ns.empty() ? d->name : ns + "::" + d->name, sourceMode);
            } else if (d->kind == Decl::FUNCTION || d->kind == Decl::OPERATOR) {
                std::string def;
                if (sourceMode) {
                    if (d->templateParams.empty() && d->body)
                        def = functionDefinition(*d);
                } else if (!d->templateParams.empty() && d->body) {
                    def = functionDefinition(*d);
                }
                if (def.empty()) continue;
                if (ns.empty()) {
                    if (d->name == "main") freeBody += def;
                    else elyBody += def;
                } else nsBody += def;
            } else if (d->kind == Decl::VARIABLE) {
                std::string t = fieldType(*d);
                std::string line;
                if (sourceMode) {
                    line = t + " " + d->name;
                    if (d->initExpr) line += " = " + emitExpr(*d->initExpr);
                    line += ";\n";
                } else {
                    line = "extern " + t + " " + d->name + ";\n";
                }
                if (ns.empty()) freeBody += line; else nsBody += line;
            } else if (d->kind == Decl::TYPEDEF || d->kind == Decl::ALIAS) {
                if (!sourceMode) {
                    std::string line = "using " + d->name + " = " + typeOf(d->aliasType) + ";\n";
                    if (ns.empty()) freeBody += line; else nsBody += line;
                }
            }
        }
        if (!ns.empty()) {
            if (nsBody.empty()) return out;
            return out + namespaceOpen(ns) + nsBody + namespaceClose(ns);
        }
        if (!elyBody.empty()) out += namespaceOpen("ely") + elyBody + namespaceClose("ely");
        out += freeBody;
        return out;
    }
    std::string buildHeader() {
        std::ostringstream os;
        os << "#pragma once\n";
        os << "#include " << opts_.runtimeInclude << "\n";
        os << "#include <gc/make.h>\n";
        for (const auto &inc : opts_.extraIncludes) os << "#include " << inc << "\n";
        for (const auto &inc : opts_.usingIncludes) os << "#include \"" << inc << "\"\n";
        std::string rawAll;
        for (const auto &p : allEly_)
            if (p) rawAll += nativeBlocks(p->decls, "", false);
        for (const auto &p : native_) {
            if (!p) continue;
            const std::string &fn = p->fileName;
            if (fn.size() < 4 || (fn.rfind(".hpp") != fn.size() - 4 && fn.rfind(".h") != fn.size() - 2))
                continue;
            // If any top-level cppCode/include already pulls this header in,
            // do not include it again here: native headers are not required to
            // have include guards.
            const std::string base = std::filesystem::path(fn).filename().string();
            if (!base.empty() && rawAll.find(base) != std::string::npos) continue;
            os << "#include \"" << replaceAll(fn, "\\", "/") << "\"\n";
        }
        os << "\n";
        for (const auto &p : ely_) {
            if (!p) continue;
            os << nativeBlocks(p->decls, "", false);
        }
        os << "\n";
        // forward class declarations
        std::function<void(const std::vector<DeclPtr> &, const std::string &)> fwd =
            [&](const std::vector<DeclPtr> &list, const std::string &ns) {
                for (const auto &d : list) {
                    if (!d) continue;
                    if (d->kind == Decl::NAMESPACE) fwd(d->nested, ns.empty() ? d->name : ns + "::" + d->name);
                    else if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                        if (!ns.empty()) os << namespaceOpen(ns);
                        if (!d->templateParams.empty()) os << templateHeader(*d);
                        os << (d->kind == Decl::STRUCT ? "struct " : "class ")
                           << d->name << ";\n";
                        if (!ns.empty()) os << namespaceClose(ns);
                    }
                }
            };
        for (const auto &p : allEly_) if (p) fwd(p->decls, "");
        os << "\n";
        for (const auto &p : allEly_) if (p) os << prototypes(p->decls, "");
        os << "\n";
        for (const auto &p : ely_) if (p) os << classDecls(p->decls, "");
        os << "\n";
        if (!extraHeader_.empty()) os << extraHeader_ << "\n";
        for (const auto &p : ely_) if (p) os << definitions(p->decls, "", false);
        os << "\n";
        return os.str();
    }

    bool currentHasMain() const {
        std::function<bool(const std::vector<DeclPtr> &)> has =
            [&](const std::vector<DeclPtr> &list) -> bool {
                for (const auto &d : list) {
                    if (!d) continue;
                    if (d->kind == Decl::FUNCTION && d->name == "main") return true;
                    if (d->kind == Decl::NAMESPACE || d->kind == Decl::TEMPLATE ||
                        d->kind == Decl::EXTERN_BLOCK) {
                        if (has(d->nested)) return true;
                    }
                }
                return false;
            };
        for (const auto &p : ely_) if (p && has(p->decls)) return true;
        return false;
    }

    std::string buildSource() {
        std::ostringstream os;
        os << "#include \"" << opts_.headerName << "\"\n";
        for (const auto &inc : opts_.sourceIncludes)
            os << "#include \"" << inc << "\"\n";
        for (const auto &call : opts_.registrationCalls)
            os << "void " << call << "();\n";
        if (!extraSource_.empty()) os << "\n" << extraSource_ << "\n";
        for (const auto &p : ely_) if (p) os << definitions(p->decls, "", true);
        for (const auto &def : staticDefs_) os << def << "\n";
        for (const auto &def : methodDefs_) os << def << "\n";
        os << "\n";
        if (!mainDecl_ || !currentHasMain()) return os.str();
        os << "\nstatic void __ely_init() {}\n\n";
        os << "int main(int argc, char** argv) {\n";
        os << "    (void)argc; (void)argv;\n";
        os << "    ::es::initMachine();\n";
        for (const auto &call : opts_.registrationCalls)
            os << "    ::" << call << "();\n";
        os << "    __ely_init();\n";
        {
            std::string ret = typeOf(mainDecl_->ret);
            if (ret == "void") os << "    ::ely_main();\n    return 0;\n";
            else os << "    return static_cast<int>(::ely_main());\n";
        }
        os << "}\n";
        return os.str();
    }
};

} // namespace

namespace {
std::string stripIncludeLines(const std::string &text) {
    std::istringstream in(text);
    std::ostringstream out;
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim(line);
        if (t.rfind("#pragma once", 0) == 0) continue;
        if (t.rfind("#include", 0) == 0) continue;
        out << line << "\n";
    }
    return out.str();
}

void collectUsingModules(const std::vector<DeclPtr> &list, std::vector<std::string> &out) {
    for (const auto &d : list) {
        if (!d) continue;
        if (d->kind == Decl::USING && !d->modulePath.empty()) {
            out.push_back(d->modulePath);
        } else if (d->kind == Decl::NAMESPACE || d->kind == Decl::TEMPLATE ||
                   d->kind == Decl::EXTERN_BLOCK) {
            collectUsingModules(d->nested, out);
        }
    }
}

std::string sanitizeFileSuffix(std::string s) {
    for (char &c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') c = '_';
    if (s.empty()) s = "unit";
    return s;
}
} // namespace

CppEmitResult emitCpp(
    const Elica::IR::AstIR &ir,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &elyPrograms,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &nativePrograms,
    const CppEmitOptions &options) {
    CppEmitResult result;
    std::vector<std::shared_ptr<Elica::Parsing::Program>> programs;
    for (const auto &p : elyPrograms) if (p) programs.push_back(p);
    if (programs.empty()) return result;

    struct Package {
        std::shared_ptr<Elica::Parsing::Program> prog;
        std::string header;
        std::string source;
        std::string regFn;
    };
    std::vector<Package> pkgs;
    std::set<std::string> usedNames;
    for (const auto &p : programs) {
        std::string stem = std::filesystem::path(p->fileName).stem().string();
        if (stem.empty()) stem = "unit";
        std::string unique = stem;
        int n = 2;
        while (usedNames.count(unique)) unique = stem + "_" + std::to_string(n++);
        usedNames.insert(unique);
        Package pk;
        pk.prog = p;
        pk.header = unique + ".hpp";
        pk.source = unique + ".cpp";
        pk.regFn = "ely_registerTypeInfos_" + sanitizeFileSuffix(unique);
        pkgs.push_back(std::move(pk));
    }

    std::map<std::string, std::string> headerByStem;
    for (const auto &pk : pkgs)
        headerByStem[std::filesystem::path(pk.prog->fileName).stem().string()] = pk.header;

    for (const auto &pk : pkgs) {
        CppEmitOptions pkgOpts = options;
        pkgOpts.headerName = pk.header;
        pkgOpts.sourceName = pk.source;
        pkgOpts.emitTypeInfo = false; // TypeInfo is merged into this package below.
        // Generated source includes only its own package header. Cross-file
        // declarations come from allEly_ prototypes; registering functions
        // are declared in the source itself. Including every other header
        // here duplicates guardless native headers pulled by raw cppCode.
        pkgOpts.sourceIncludes.clear();
        for (const auto &other : pkgs)
            pkgOpts.registrationCalls.push_back(other.regFn);
        std::vector<std::string> usingPaths;
        collectUsingModules(pk.prog->decls, usingPaths);
        for (std::string m : usingPaths) {
            m = trim(m);
            if (m.rfind("namespace ", 0) == 0) continue;
            if (m.size() >= 2 && ((m.front() == '"' && m.back() == '"') ||
                                  (m.front() == '\'' && m.back() == '\'')))
                m = m.substr(1, m.size() - 2);
            const std::string stem = std::filesystem::path(m).stem().string();
            auto it = headerByStem.find(m);
            if (it == headerByStem.end()) it = headerByStem.find(stem);
            if (it != headerByStem.end()) {
                if (it->second != pk.header &&
                    std::find(pkgOpts.usingIncludes.begin(), pkgOpts.usingIncludes.end(),
                              it->second) == pkgOpts.usingIncludes.end())
                    pkgOpts.usingIncludes.push_back(it->second);
            } else {
                // Package names (`using libely;`) may not match the source
                // file stem (`stdlib.elyc`). Include every generated module
                // header so the using target's declarations are visible.
                for (const auto &other : pkgs) {
                    if (other.header == pk.header) continue;
                    if (std::find(pkgOpts.usingIncludes.begin(), pkgOpts.usingIncludes.end(),
                                  other.header) == pkgOpts.usingIncludes.end())
                        pkgOpts.usingIncludes.push_back(other.header);
                }
            }
        }

        std::string extraHeader;
        std::string extraSource;
        if (options.emitTypeInfo) {
            TypeInfoGenOptions tiOpts;
            tiOpts.typesInclude = "";
            tiOpts.useHelperAccessors = true;
            auto ti = generateTypeInfo({pk.prog}, tiOpts);
            extraHeader = stripIncludeLines(
                replaceAll(ti.header, "ely_registerAllTypeInfos", pk.regFn));
            extraSource = stripIncludeLines(
                replaceAll(ti.source, "ely_registerAllTypeInfos", pk.regFn));
        }
        std::vector<std::shared_ptr<Program>> single{pk.prog};
        Emitter emitter(ir, single, programs, nativePrograms, pkgOpts,
                        extraHeader, extraSource);
        auto generated = emitter.run();
        for (auto &f : generated.files) {
            if (f.name == pk.header || f.name == pk.source) {
                result.files.push_back({f.name, std::move(f.content)});
            }
        }
        for (const auto &d : generated.diagnostics) result.diagnostics.push_back(d);
    }
    return result;
}

} // namespace Elica::Codegen
