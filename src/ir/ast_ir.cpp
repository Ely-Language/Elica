// SPDX-License-Identifier: MIT
#include "ir/ast_ir.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

namespace Elica::IR {

namespace {
using namespace Elica::Parsing;
using Elica::Semantic::AnalysisResult;

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string compactType(std::string s) {
    s = trim(std::move(s));
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isspace(c)) { out.push_back(s[i]); continue; }
        size_t j = i;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
        if (out.empty() || j >= s.size()) { i = j - 1; continue; }
        char prev = out.back();
        char next = s[j];
        bool punct = prev == '<' || prev == '>' || prev == ',' || prev == ':' ||
                     prev == '*' || prev == '&' || prev == '.' ||
                     next == '<' || next == '>' || next == ',' || next == ':' ||
                     next == '*' || next == '&' || next == '.';
        if (!punct && out.back() != ' ') out.push_back(' ');
        i = j - 1;
    }
    return out;
}

std::string joinQualified(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return a + "::" + b;
}

bool startsWith(const std::string &s, const std::string &p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

std::string genericArg(const std::string &s, const std::string &base) {
    const std::string prefix = base + "<";
    if (!startsWith(s, prefix) || s.back() != '>') return {};
    return trim(s.substr(prefix.size(), s.size() - prefix.size() - 1));
}

bool isPrimitiveName(const std::string &t) {
    static const std::set<std::string> names = {
        "void", "bool", "char", "int", "uint", "short", "ushort", "long",
        "byte", "ubyte", "more", "umore", "sizeT", "flt", "double", "float",
        "noised", "atom", "sentinel", "auto"
    };
    return names.count(t) != 0;
}

std::string sanitizeSymbol(const std::string &q) {
    std::string out;
    for (unsigned char c : q) {
        if (std::isalnum(c) || c == '_') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.empty()) out = "anon";
    return out;
}

std::string declKindName(Decl::Kind k) {
    switch (k) {
        case Decl::FUNCTION: return "function";
        case Decl::VARIABLE: return "variable";
        case Decl::CLASS: return "class";
        case Decl::STRUCT: return "struct";
        case Decl::NAMESPACE: return "namespace";
        case Decl::TYPEDEF: return "typedef";
        case Decl::ENUM: return "enum";
        case Decl::USING: return "using";
        case Decl::INCLUDE: return "include";
        case Decl::TEMPLATE: return "template";
        case Decl::EXTERN_BLOCK: return "extern_block";
        case Decl::ALIAS: return "alias";
        case Decl::OPERATOR: return "operator";
        case Decl::NATIVE_BLOCK: return "native_block";
    }
    return "decl";
}

StorageClass storageOfString(const std::string &s) {
    if (s == "stack") return StorageClass::Stack;
    if (s == "heap") return StorageClass::Heap;
    if (s == "static") return StorageClass::Static;
    if (s == "temp") return StorageClass::Temp;
    if (s.empty()) return StorageClass::Value;
    return StorageClass::Unknown;
}

std::string minimalReturnFor(const ResolvedType &t) {
    if (t.name == "void" || t.name.empty()) return "";
    if (t.name == "bool") return "false";
    if (t.name == "char") return "'\\0'";
    if (t.name == "str") return "\"\"";
    if (t.name == "any") return "es::any{}";
    if (t.repr == RuntimeRepr::Array || t.repr == RuntimeRepr::Dict) return "{}";
    if (t.repr == RuntimeRepr::PtrHandle) return "nullptr";
    if (t.repr == RuntimeRepr::GcObject) return "nullptr";
    if (t.repr == RuntimeRepr::Custom || t.repr == RuntimeRepr::Foreign) return "nullptr";
    if (t.repr == RuntimeRepr::Primitive && t.name != "void") return "0";
    return "{}";
}

struct ClassInfo {
    const Decl *decl = nullptr;
    std::string qname;
    std::string cppName;
    bool native = false;
    bool genericInstance = false;
    std::vector<std::string> templateParams;
    std::vector<std::string> bases;
    std::map<std::string, const Decl *> fields;
    std::map<std::string, std::vector<const Decl *>> methods;
};

class Builder {
public:
    explicit Builder(AstIR &ir, const AnalysisResult &sem) : ir_(ir) {
        ir_.effects = sem.functionEffects;
        fieldOps_ = sem.fieldOps;
    }

    void build(const std::vector<std::shared_ptr<Program>> &ely,
               const std::vector<std::shared_ptr<Program>> &native) {
        for (const auto &p : native) collectPrograms(p, true);
        for (const auto &p : ely) collectPrograms(p, false);
        collectGenericInstances();
        for (const auto &p : native) scanProgramTypes(p);
        for (const auto &p : ely) scanProgramTypes(p);
        for (const auto &cls : classes_) buildTypeInfoPlan(cls.second);
        for (const auto *d : allDecls_) annotateDecl(d);
        for (const auto &p : native) visitFunctions(p);
        for (const auto &p : ely) visitFunctions(p);
    }

private:
    AstIR &ir_;
    std::map<std::string, ClassInfo> classes_;
    std::map<std::string, std::vector<const Decl *>> funcsByName_;
    std::map<std::string, ResolvedType> globals_;
    std::vector<const Decl *> allDecls_;
    std::unordered_map<const Decl *, std::string> declQName_;
    std::unordered_map<const Decl *, bool> declNative_;
    std::vector<std::map<std::string, ResolvedType>> scopes_;
    std::vector<Elica::Semantic::FieldOpInfo> fieldOps_;
    std::vector<std::shared_ptr<Decl>> genericOwned_;
    ResolvedType currentRet_;
    int nextExprId_ = 1;
    int nextStmtId_ = 1;
    int nextDeclId_ = 1;

    void collectPrograms(const std::shared_ptr<Program> &p, bool native) {
        if (!p) return;
        collectDecls(p->decls, "", native);
    }

    void collectLocalTypesInStmt(const StmtPtr &s, bool native) {
        if (!s) return;
        if (s->kind == Stmt::DECL && s->decl &&
            (s->decl->kind == Decl::CLASS || s->decl->kind == Decl::STRUCT)) {
            std::vector<DeclPtr> one{s->decl};
            collectDecls(one, "", native);
            return;
        }
        for (const auto &b : s->body) collectLocalTypesInStmt(b, native);
        collectLocalTypesInStmt(s->thenBranch, native);
        collectLocalTypesInStmt(s->elseBranch, native);
        collectLocalTypesInStmt(s->init, native);
        collectLocalTypesInStmt(s->incr, native);
    }

    void collectDecls(const std::vector<DeclPtr> &list, const std::string &qual, bool native) {
        for (const auto &d : list) {
            if (!d) continue;
            const std::string q = joinQualified(qual, d->name);
            declQName_[d.get()] = q;
            declNative_[d.get()] = native;
            if (d->kind == Decl::NAMESPACE) {
                collectDecls(d->nested, q, native);
                continue;
            }
            if (d->kind == Decl::TEMPLATE || d->kind == Decl::EXTERN_BLOCK) {
                collectDecls(d->nested, qual, native);
                continue;
            }
            if (d->kind == Decl::NATIVE_BLOCK) continue;
            allDecls_.push_back(d.get());

            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                ClassInfo ci;
                ci.decl = d.get();
                ci.qname = q.empty() ? d->name : q;
                ci.cppName = ci.qname;
                ci.native = native;
                ci.templateParams = d->templateParams;
                ci.bases = d->bases;
                std::vector<DeclPtr> nestedClasses;
                for (const auto &m : d->members) {
                    if (!m) continue;
                    declQName_[m.get()] = ci.qname + "::" + m->name;
                    declNative_[m.get()] = native;
                    allDecls_.push_back(m.get());
                    if (m->kind == Decl::VARIABLE) ci.fields[m->name] = m.get();
                    else if (m->kind == Decl::FUNCTION || m->kind == Decl::OPERATOR) {
                        ci.methods[m->name].push_back(m.get());
                        if (m->body) collectLocalTypesInStmt(m->body, native);
                    } else if (m->kind == Decl::CLASS || m->kind == Decl::STRUCT) {
                        nestedClasses.push_back(m);
                    }
                }
                const std::string qname = ci.qname;
                classes_[qname] = std::move(ci);
                if (!nestedClasses.empty())
                    collectDecls(nestedClasses, qname, native);
            } else if (d->kind == Decl::FUNCTION || d->kind == Decl::OPERATOR) {
                funcsByName_[d->name].push_back(d.get());
                if (!q.empty()) funcsByName_[q].push_back(d.get());
                if (d->body) collectLocalTypesInStmt(d->body, native);
            } else if (d->kind == Decl::VARIABLE && qual.empty()) {
                globals_[d->name] = fromTypeRef(d->ret);
            }
        }
    }

    const ClassInfo *findClass(const std::string &raw) const {
        std::string name = trim(raw);
        std::string norm;
        for (size_t i = 0; i < name.size(); ++i) {
            if (name[i] == '.') {
                if (norm.empty() || norm.back() != ':') norm += "::";
            } else {
                norm += name[i];
            }
        }
        name = norm;
        if (name.rfind("::", 0) == 0) name = name.substr(2);
        auto it = classes_.find(name);
        if (it != classes_.end()) return &it->second;
        const auto pos = name.rfind("::");
        if (pos != std::string::npos) {
            it = classes_.find(name.substr(pos + 2));
            if (it != classes_.end()) return &it->second;
        }
        // Unqualified reference to a nested/local class.
        if (name.find("::") == std::string::npos) {
            for (const auto &kv : classes_) {
                const std::string &k = kv.first;
                if (k.size() > name.size() + 2 &&
                    k.compare(k.size() - name.size() - 2, name.size() + 2,
                              "::" + name) == 0)
                    return &kv.second;
            }
        }
        return nullptr;
    }

    const Decl *findField(const ClassInfo &ci, const std::string &name) const {
        auto it = ci.fields.find(name);
        if (it != ci.fields.end()) return it->second;
        for (const auto &b : ci.bases) {
            if (const ClassInfo *bc = findClass(b)) {
                if (const Decl *d = findField(*bc, name)) return d;
            }
        }
        return nullptr;
    }

    static std::vector<std::string> splitTemplateArgs(const std::string &s) {
        std::vector<std::string> out;
        std::string cur;
        int depth = 0;
        for (char c : s) {
            if (c == '<') ++depth;
            else if (c == '>') --depth;
            if (c == ',' && depth == 0) {
                out.push_back(trim(cur));
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        if (!trim(cur).empty()) out.push_back(trim(cur));
        return out;
    }

    static std::string replaceParam(std::string s, const std::string &p,
                                    const std::string &v) {
        if (p.empty()) return s;
        size_t pos = 0;
        while ((pos = s.find(p, pos)) != std::string::npos) {
            const bool leftOk = pos == 0 ||
                !(std::isalnum(static_cast<unsigned char>(s[pos - 1])) || s[pos - 1] == '_');
            const size_t end = pos + p.size();
            const bool rightOk = end >= s.size() ||
                !(std::isalnum(static_cast<unsigned char>(s[end])) || s[end] == '_');
            if (leftOk && rightOk) {
                s.replace(pos, p.size(), v);
                pos += v.size();
            } else {
                pos = end;
            }
        }
        return s;
    }

    static TypeRef substituteTypeRef(const TypeRef &t,
                                     const std::map<std::string, std::string> &map) {
        std::string s = t.toString();
        for (const auto &kv : map) s = replaceParam(s, kv.first, kv.second);
        TypeRef r;
        r.words.push_back(s);
        return r;
    }

    void ensureGenericClass(const std::string &name) {
        if (classes_.count(name)) return;
        const size_t lt = name.find('<');
        if (lt == std::string::npos || name.back() != '>') return;
        const std::string base = trim(name.substr(0, lt));
        auto orig = classes_.find(base);
        if (orig == classes_.end()) return;
        const std::string inner = name.substr(lt + 1, name.size() - lt - 2);
        const auto args = splitTemplateArgs(inner);
        for (const auto &arg : args) {
            if (std::find(orig->second.templateParams.begin(),
                          orig->second.templateParams.end(), arg) != orig->second.templateParams.end())
                return; // still a template pattern, not a concrete instance
        }
        std::map<std::string, std::string> map;
        for (size_t i = 0; i < orig->second.templateParams.size() && i < args.size(); ++i)
            map[orig->second.templateParams[i]] = args[i];
        ClassInfo ci = orig->second;
        ci.qname = name;
        ci.cppName = name;
        ci.genericInstance = true;
        ci.fields.clear();
        for (const auto &kv : orig->second.fields) {
            auto nf = std::make_shared<Decl>(*kv.second);
            nf->ret = substituteTypeRef(kv.second->ret, map);
            genericOwned_.push_back(nf);
            ci.fields[kv.first] = nf.get();
        }
        classes_[name] = std::move(ci);
    }

    void scanGenericTypeString(const std::string &raw) {
        std::string s = compactType(raw);
        if (s.rfind("const ", 0) == 0) s = trim(s.substr(6));
        while (!s.empty() && (s.back() == '*' || s.back() == '&')) {
            s.pop_back();
            s = trim(s);
        }
        const size_t lt = s.find('<');
        if (lt == std::string::npos || s.back() != '>') return;
        ensureGenericClass(s);
        const std::string inner = s.substr(lt + 1, s.size() - lt - 2);
        for (const auto &arg : splitTemplateArgs(inner)) scanGenericTypeString(arg);
    }

    void collectGenericInstances() {
        for (const Decl *d : allDecls_) {
            if (!d) continue;
            scanGenericTypeString(d->ret.toString());
            scanGenericTypeString(d->aliasType.toString());
            for (const auto &p : d->params) scanGenericTypeString(p.first.toString());
        }
    }

    void scanExprTypes(const ExprPtr &e) {
        if (!e) return;
        scanGenericTypeString(e->newType.toString());
        scanExprTypes(e->lhs);
        scanExprTypes(e->rhs);
        scanExprTypes(e->cond);
        scanExprTypes(e->thenBranch);
        scanExprTypes(e->elseBranch);
        scanExprTypes(e->target);
        scanExprTypes(e->value);
        scanExprTypes(e->callee);
        scanExprTypes(e->base);
        scanExprTypes(e->index);
        scanExprTypes(e->arraySize);
        for (const auto &p : e->parts) scanExprTypes(p);
        for (const auto &p : e->args) scanExprTypes(p);
        for (const auto &p : e->arrayItems) scanExprTypes(p);
        for (const auto &p : e->dictItems) {
            scanExprTypes(p.first);
            scanExprTypes(p.second);
        }
    }

    void scanStmtTypes(const StmtPtr &s) {
        if (!s) return;
        scanGenericTypeString(s->type.toString());
        scanExprTypes(s->expr);
        scanExprTypes(s->cond);
        scanExprTypes(s->initExpr);
        for (const auto &b : s->body) scanStmtTypes(b);
        scanStmtTypes(s->thenBranch);
        scanStmtTypes(s->elseBranch);
        scanStmtTypes(s->init);
        scanStmtTypes(s->incr);
    }

    void scanProgramTypes(const std::shared_ptr<Program> &p) {
        if (!p) return;
        std::function<void(const std::vector<DeclPtr> &)> walk =
            [&](const std::vector<DeclPtr> &list) {
                for (const auto &d : list) {
                    if (!d) continue;
                    scanGenericTypeString(d->ret.toString());
                    scanGenericTypeString(d->aliasType.toString());
                    for (const auto &pp : d->params) scanGenericTypeString(pp.first.toString());
                    scanStmtTypes(d->body);
                    walk(d->members);
                    walk(d->nested);
                }
            };
        walk(p->decls);
    }

    const Decl *findMethod(const ClassInfo &ci, const std::string &name) const {
        auto it = ci.methods.find(name);
        if (it != ci.methods.end() && !it->second.empty()) return it->second.front();
        for (const auto &b : ci.bases) {
            if (const ClassInfo *bc = findClass(b)) {
                if (const Decl *d = findMethod(*bc, name)) return d;
            }
        }
        return nullptr;
    }

    ResolvedType fromTypeRef(const TypeRef &t, StorageClass st = StorageClass::Value) const {
        if (t.empty()) return classify("void", st);
        ResolvedType r = classify(t.toString(), st);
        if (t.isConst) r.isConst = true;
        return r;
    }

    bool isStackClass(const std::string &raw) const {
        std::string base = raw;
        if (base.rfind("const ", 0) == 0) base = trim(base.substr(6));
        while (!base.empty() && (base.back() == '*' || base.back() == '&')) base.pop_back();
        const size_t lt = base.find('<');
        if (lt != std::string::npos) base = base.substr(0, lt);
        const ClassInfo *ci = findClass(base);
        if (!ci || !ci->decl) return false;
        return std::find(ci->decl->modifiers.begin(), ci->decl->modifiers.end(), "stack") !=
               ci->decl->modifiers.end();
    }

    // Heap bindings are owning GC handles: keep the class name for member
    // lookup (`findClass(t.name)`) and make the representation PtrHandle so
    // codegen emits `->` and root/safepoint analysis sees the GC root.
    ResolvedType asHeapPtr(ResolvedType t) const {
        if (t.repr != RuntimeRepr::GcObject) return t;
        ResolvedType p = t;
        p.repr = RuntimeRepr::PtrHandle;
        p.owning = true;
        p.elementName = t.name;
        p.cppType = "es::Ptr<" + t.cppType + ">";
        return p;
    }

    ResolvedType classify(std::string raw, StorageClass st = StorageClass::Value) const {
        raw = compactType(std::move(raw));
        ResolvedType out;
        out.name = raw;
        out.storage = st;
        if (raw.empty()) {
            out.name = "void";
            out.cppType = "void";
            out.repr = RuntimeRepr::Primitive;
            return out;
        }
        if (startsWith(raw, "const ")) {
            out.isConst = true;
            raw = trim(raw.substr(6));
            out.name = raw;
        }
        int pointers = 0;
        while (!raw.empty() && (raw.back() == '*' || raw.back() == '&')) {
            if (raw.back() == '*') ++pointers;
            raw.pop_back();
            raw = trim(raw);
        }
        std::string base = raw;
        out.name = raw;
        if (pointers > 0) {
            ResolvedType inner = classify(base, st);
            out.repr = (inner.repr == RuntimeRepr::GcObject) ? RuntimeRepr::GcObject : RuntimeRepr::Opaque;
            out.cppType = inner.cppType + std::string(static_cast<size_t>(pointers), '*');
            out.name = base + std::string(static_cast<size_t>(pointers), '*');
            out.typeInfoSymbol = inner.typeInfoSymbol;
            out.typeInfoOf = inner.typeInfoOf;
            return out;
        }
        std::string arr = genericArg(base, "arr");
        if (!arr.empty()) {
            ResolvedType e = classify(arr);
            out.repr = RuntimeRepr::Array;
            out.elementName = e.name;
            out.cppType = "es::arr<" + e.cppType + ">";
            return out;
        }
        std::string dict = genericArg(base, "dict");
        if (!dict.empty()) {
            ResolvedType e = classify(dict);
            out.repr = RuntimeRepr::Dict;
            out.elementName = e.name;
            out.cppType = "es::dict<" + e.cppType + ">";
            return out;
        }
        std::string ptr = genericArg(base, "Ptr");
        if (!ptr.empty()) {
            ResolvedType e = classify(ptr);
            out.repr = RuntimeRepr::PtrHandle;
            out.owning = true;
            out.elementName = e.name;
            out.cppType = "es::Ptr<" + e.cppType + ">";
            out.typeInfoSymbol = e.typeInfoSymbol;
            out.typeInfoOf = e.typeInfoOf;
            return out;
        }
        if (base == "any") {
            out.repr = RuntimeRepr::Any;
            out.owning = true;
            out.cppType = "es::any";
            return out;
        }
        if (base == "str") {
            out.repr = RuntimeRepr::Str;
            out.cppType = "es::str";
            return out;
        }
        if (base == "ForeignObject") {
            out.repr = RuntimeRepr::Foreign;
            out.cppType = "es::ForeignObject";
            return out;
        }
        if (isPrimitiveName(base)) {
            out.repr = RuntimeRepr::Primitive;
            out.cppType = base;
            return out;
        }
        if (const ClassInfo *ci = findClass(base)) {
            out.repr = RuntimeRepr::GcObject;
            out.cppType = ci->cppName;
            out.typeInfoSymbol = "ely_ti_" + sanitizeSymbol(ci->qname);
            out.typeInfoOf = "es::TypeInfoOf<::" + ci->cppName + ">";
            return out;
        }
        if (base.find('<') != std::string::npos && base.back() == '>') {
            const std::string gbase = trim(base.substr(0, base.find('<')));
            if (findClass(gbase)) {
                out.repr = RuntimeRepr::GcObject;
                out.cppType = base;
                out.typeInfoSymbol = "ely_ti_" + sanitizeSymbol(base);
                out.typeInfoOf = "es::TypeInfoOf<::" + base + ">";
                const std::string arg = genericArg(base, gbase);
                if (!arg.empty()) out.elementName = arg;
                return out;
            }
        }
        if (base == "error") {
            out.repr = RuntimeRepr::Custom;
            out.cppType = "es::error";
            return out;
        }
        out.repr = RuntimeRepr::Opaque;
        out.cppType = base;
        return out;
    }

    void annotateDecl(const Decl *d) {
        if (!d) return;
        DeclIR di;
        di.id = nextDeclId_++;
        di.node = d;
        di.kind = declKindName(d->kind);
        di.name = d->name;
        di.qualifiedName = declQName_.count(d) ? declQName_[d] : d->name;
        di.native = declNative_.count(d) ? declNative_[d] : false;
        di.isCtor = d->isCtor;
        di.isDtor = d->isDtor;
        di.isOperator = d->isOperator;
        di.isAbstract = std::find(d->modifiers.begin(), d->modifiers.end(), "abstract") != d->modifiers.end();
        di.isSealed = std::find(d->modifiers.begin(), d->modifiers.end(), "sealed") != d->modifiers.end();
        if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT)
            di.type = classify(di.qualifiedName);
        else if (d->kind == Decl::TYPEDEF || d->kind == Decl::ALIAS)
            di.type = fromTypeRef(d->aliasType);
        else
            di.type = fromTypeRef(d->ret);
        for (const auto &p : d->params) {
            di.params.push_back(fromTypeRef(p.first));
            di.paramNames.push_back(p.second);
        }
        di.bases = d->bases;
        di.templateParams = d->templateParams;
        if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
            const auto ci = classes_.find(d->name.empty() ? d->name : declQName_[d]);
            if (ci != classes_.end()) {
                for (const auto &kv : ci->second.fields)
                    di.fields.push_back(makeField(*kv.second));
            }
        }
        for (const auto &fx : ir_.effects) {
            if (fx.name != d->name && fx.name != di.qualifiedName) continue;
            di.hasIO = fx.hasIO;
            di.hasRaise = fx.hasRaise;
            di.hasNative = fx.hasNative;
            di.readsGlobals = fx.readsGlobals;
            di.writesGlobals = fx.writesGlobals;
            di.calls = fx.calls;
            break;
        }
        ir_.declByNode[d] = ir_.decls.size();
        ir_.decls.push_back(std::move(di));
    }

    FieldIR makeField(const Decl &m) const {
        FieldIR f;
        f.name = m.name;
        f.cppName = m.name;
        f.type = fromTypeRef(m.ret);
        if (std::find(m.modifiers.begin(), m.modifiers.end(), "heap") != m.modifiers.end() &&
            f.type.repr == RuntimeRepr::GcObject && !isStackClass(f.type.name))
            f.type = asHeapPtr(f.type);
        f.isStatic = std::find(m.modifiers.begin(), m.modifiers.end(), "static") != m.modifiers.end();
        f.isTemp = std::find(m.modifiers.begin(), m.modifiers.end(), "temp") != m.modifiers.end();
        f.hasInitializer = static_cast<bool>(m.initExpr);
        switch (f.type.repr) {
            case RuntimeRepr::Primitive:
            case RuntimeRepr::Str:
            case RuntimeRepr::Any: f.typeInfoKind = "Primitive"; break;
            case RuntimeRepr::GcObject:
            case RuntimeRepr::PtrHandle: f.typeInfoKind = "GCObject"; break;
            case RuntimeRepr::Array: f.typeInfoKind = "Array"; break;
            case RuntimeRepr::Dict: f.typeInfoKind = "Dict"; break;
            case RuntimeRepr::Custom:
            case RuntimeRepr::Foreign: f.typeInfoKind = "Custom"; break;
            case RuntimeRepr::Opaque: f.typeInfoKind = "Custom"; break;
        }
        if (!f.type.elementName.empty()) f.pointeeName = f.type.elementName;
        else if (f.type.repr == RuntimeRepr::GcObject) f.pointeeName = f.type.name;
        return f;
    }

    void buildTypeInfoPlan(const ClassInfo &ci) {
        TypeInfoPlan plan;
        plan.qualifiedName = ci.qname;
        plan.cppName = ci.cppName;
        plan.symbol = "ely_ti_" + sanitizeSymbol(ci.qname);
        plan.typeInfoOf = "es::TypeInfoOf<::" + ci.cppName + ">";
        plan.isGcObject = true;
        plan.native = ci.native;
        plan.genericInstance = ci.genericInstance;
        plan.bases = ci.bases;
        for (const auto &kv : ci.fields) {
            if (kv.second->modifiers.end() !=
                std::find(kv.second->modifiers.begin(), kv.second->modifiers.end(), "static"))
                continue;
            plan.fields.push_back(makeField(*kv.second));
        }
        ir_.typePlans.push_back(std::move(plan));
    }

    void pushScope() { scopes_.emplace_back(); }
    void popScope() { if (!scopes_.empty()) scopes_.pop_back(); }

    ResolvedType lookupScoped(const std::string &name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) return f->second;
        }
        auto g = globals_.find(name);
        if (g != globals_.end()) return g->second;
        auto f = funcsByName_.find(name);
        if (f != funcsByName_.end() && !f->second.empty()) return fromTypeRef(f->second.front()->ret);
        if (const ClassInfo *ci = findClass(name)) return classify(ci->qname);
        return classify("any");
    }

    std::string memberName(const Expr &e) const {
        if (!e.members.empty()) return e.members.back();
        return e.text;
    }

    bool isLocalName(const std::string &name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
            if (it->count(name)) return true;
        return false;
    }

    const Decl *chooseFunction(const std::string &name,
                               const std::vector<ResolvedType> &args) const {
        auto it = funcsByName_.find(name);
        if (it == funcsByName_.end()) return nullptr;
        const Decl *best = nullptr;
        int bestScore = -1;
        for (const Decl *d : it->second) {
            if (!d) continue;
            const size_t fixed = d->variadic && !d->params.empty() ? d->params.size() - 1 : d->params.size();
            size_t required = 0;
            for (size_t i = 0; i < fixed; ++i) {
                if (i >= d->defaultArgs.size() || !d->defaultArgs[i]) ++required;
            }
            if (args.size() < required || (!d->variadic && args.size() > d->params.size())) continue;
            int score = 0;
            for (size_t i = 0; i < args.size(); ++i) {
                const size_t pi = (d->variadic && i >= fixed) ? d->params.size() - 1 : i;
                if (pi >= d->params.size()) break;
                ResolvedType pt = fromTypeRef(d->params[pi].first);
                if (pt.name == args[i].name) score += 8;
                else if (pt.repr == RuntimeRepr::Any) score += 3;
                else if (pt.repr == RuntimeRepr::Primitive && args[i].repr == RuntimeRepr::Primitive) score += 2;
                else if (pt.repr == RuntimeRepr::GcObject && args[i].repr == RuntimeRepr::GcObject) score += 1;
                else if (pt.repr == RuntimeRepr::PtrHandle && args[i].repr == RuntimeRepr::PtrHandle) score += 1;
            }
            if (score > bestScore) { bestScore = score; best = d; }
        }
        return best;
    }

    const Decl *chooseMethod(const ClassInfo &ci, const std::string &name,
                             const std::vector<ResolvedType> &args) const {
        auto it = ci.methods.find(name);
        if (it == ci.methods.end()) {
            for (const auto &b : ci.bases) {
                if (const ClassInfo *bc = findClass(b)) {
                    if (const Decl *m = chooseMethod(*bc, name, args)) return m;
                }
            }
            return nullptr;
        }
        const Decl *best = nullptr;
        int bestScore = -1;
        for (const Decl *d : it->second) {
            const size_t fixed = d->variadic && !d->params.empty() ? d->params.size() - 1 : d->params.size();
            size_t required = 0;
            for (size_t i = 0; i < fixed; ++i)
                if (i >= d->defaultArgs.size() || !d->defaultArgs[i]) ++required;
            if (args.size() < required || (!d->variadic && args.size() > d->params.size())) continue;
            int score = 0;
            for (size_t i = 0; i < args.size(); ++i) {
                const size_t pi = (d->variadic && i >= fixed) ? d->params.size() - 1 : i;
                if (pi >= d->params.size()) break;
                ResolvedType pt = fromTypeRef(d->params[pi].first);
                if (pt.name == args[i].name) score += 8;
                else if (pt.repr == RuntimeRepr::Any) score += 3;
                else if (pt.repr == RuntimeRepr::Primitive && args[i].repr == RuntimeRepr::Primitive) score += 2;
            }
            if (score > bestScore) { bestScore = score; best = d; }
        }
        return best;
    }

    std::vector<std::string> rootLocals() const {
        std::set<std::string> seen;
        std::vector<std::string> out;
        for (const auto &scope : scopes_) {
            for (const auto &kv : scope) {
                const ResolvedType &t = kv.second;
                if (t.repr == RuntimeRepr::GcObject || t.repr == RuntimeRepr::PtrHandle ||
                    t.repr == RuntimeRepr::Any || t.repr == RuntimeRepr::Array ||
                    t.repr == RuntimeRepr::Dict) {
                    if (seen.insert(kv.first).second) out.push_back(kv.first);
                }
            }
        }
        return out;
    }

    void annotateConversion(const ExprPtr &e, const ResolvedType &target) {
        if (!e) return;
        auto it = ir_.exprByNode.find(e.get());
        if (it == ir_.exprByNode.end()) return;
        ExprIR &er = ir_.exprs[it->second];
        if (target.name.empty() || er.type.name == target.name) return;
        er.castTo = target.name;
        if (target.repr == RuntimeRepr::Any) er.castKind = "any-wrap";
        else if (er.type.repr == RuntimeRepr::Any) er.castKind = "any-unwrap";
        else if (target.repr == RuntimeRepr::Primitive && er.type.repr == RuntimeRepr::Primitive)
            er.castKind = "numeric";
        else if (target.repr == RuntimeRepr::GcObject && er.type.repr == RuntimeRepr::GcObject)
            er.castKind = "upcast";
        else er.castKind = "implicit";
    }

    ResolvedType visitExpr(const ExprPtr &e) {
        if (!e) return classify("any");
        auto cached = ir_.exprByNode.find(e.get());
        if (cached != ir_.exprByNode.end()) return ir_.exprs[cached->second].type;

        ExprIR out;
        out.id = nextExprId_++;
        out.node = e.get();
        ResolvedType t = classify("any");

        switch (e->kind) {
            case Expr::INT_LIT: t = classify("int"); break;
            case Expr::FLT_LIT: t = classify("flt"); break;
            case Expr::STR_LIT: t = classify("str"); break;
            case Expr::CHAR_LIT: t = classify("char"); break;
            case Expr::BOOL_LIT: t = classify("bool"); break;
            case Expr::NULLPTR: t = classify("any"); break;
            case Expr::INTERP_STR:
                for (const auto &p : e->parts) visitExpr(p);
                t = classify("str");
                break;
            case Expr::IDENT:
                t = lookupScoped(e->text);
                out.lvalue = true;
                out.isLocal = isLocalName(e->text);
                out.isGlobal = !out.isLocal && globals_.count(e->text);
                out.isMember = false;
                if (const ClassInfo *ci = findClass(t.name)) out.resolvedField = ci->qname;
                break;
            case Expr::THIS:
                t = classify(currentClass_);
                out.lvalue = true;
                break;
            case Expr::BINARY: {
                ResolvedType l = visitExpr(e->lhs);
                ResolvedType r = visitExpr(e->rhs);
                const std::string op = e->op.empty() ? e->text : e->op;
                if (op == "==" || op == "!=" || op == "<" || op == ">" ||
                    op == "<=" || op == ">=" || op == "&&" || op == "||") {
                    t = classify("bool");
                } else if (!op.empty() && op.back() == '=' && op != "==" && op != "!=" &&
                           op != "<=" && op != ">=") {
                    t = l;
                } else if (l.repr == RuntimeRepr::Str || r.repr == RuntimeRepr::Str) {
                    t = classify("str");
                } else if (l.repr == RuntimeRepr::Primitive) {
                    t = l;
                } else {
                    t = l.repr == RuntimeRepr::Opaque ? r : l;
                }
                out.cppOperator = op;
                for (const auto &fo : fieldOps_) {
                    if (fo.op == op && (fo.className == l.name || fo.className == r.name)) {
                        out.resolvedFieldOp = fo.className + "::" + op;
                        t = classify(fo.ret);
                        break;
                    }
                }
                break;
            }
            case Expr::UNARY: {
                ResolvedType r = visitExpr(e->lhs);
                const std::string op = e->op.empty() ? e->text : e->op;
                if (op == "!") t = classify("bool");
                else if (op == "&") { t = r; t.cppType += "*"; t.name += "*"; t.repr = RuntimeRepr::Opaque; }
                else if (op == "*") { t = r; t.repr = RuntimeRepr::Opaque; }
                else t = r;
                break;
            }
            case Expr::ASSIGN: {
                ResolvedType l = visitExpr(e->target);
                ResolvedType r = visitExpr(e->value);
                t = l;
                out.lvalue = true;
                if (e->target && (e->target->kind == Expr::MEMBER ||
                                  e->target->kind == Expr::IDENT) &&
                    (l.repr == RuntimeRepr::GcObject || l.repr == RuntimeRepr::Array ||
                     l.repr == RuntimeRepr::Dict || l.repr == RuntimeRepr::PtrHandle))
                    out.writeBarrier = true;
                if (l.name != r.name) {
                    out.castTo = l.name;
                    if (l.repr == RuntimeRepr::Any) out.castKind = "any-wrap";
                    else if (r.repr == RuntimeRepr::Any) out.castKind = "any-unwrap";
                    else if (l.repr == RuntimeRepr::Primitive && r.repr == RuntimeRepr::Primitive)
                        out.castKind = "numeric";
                    else out.castKind = "implicit";
                }
                break;
            }
            case Expr::TERNARY: {
                visitExpr(e->cond);
                ResolvedType a = visitExpr(e->thenBranch);
                ResolvedType b = visitExpr(e->elseBranch);
                t = a.repr == RuntimeRepr::Opaque ? b : a;
                break;
            }
            case Expr::CALL: {
                std::vector<ResolvedType> argTypes;
                for (const auto &a : e->args) argTypes.push_back(visitExpr(a));
                out.callArgs = argTypes;
                std::string callee;
                const Decl *chosen = nullptr;
                if (e->callee && e->callee->kind == Expr::IDENT) {
                    callee = e->callee->text;
                    chosen = chooseFunction(callee, argTypes);
                    if (chosen) {
                        t = fromTypeRef(chosen->ret);
                        out.resolvedCall = declQName_.count(chosen) ? declQName_[chosen] : callee;
                        out.callKind = CallKind::Normal;
                    } else if (const ClassInfo *ci = findClass(callee)) {
                        t = classify(ci->qname);
                        out.resolvedCall = ci->qname;
                        out.callKind = CallKind::Normal;
                    }
                } else if (e->callee && e->callee->kind == Expr::MEMBER) {
                    ResolvedType base = visitExpr(e->callee->base);
                    const std::string m = memberName(*e->callee);
                    callee = m;
                    out.isMember = true;
                    if (const ClassInfo *ci = findClass(base.name)) {
                        if (const Decl *md = chooseMethod(*ci, m, argTypes)) {
                            chosen = md;
                            t = fromTypeRef(md->ret);
                            out.resolvedCall = ci->qname + "::" + m;
                            out.resolvedField = ci->qname + "::" + m;
                            out.callKind = CallKind::Normal;
                        }
                    }
                } else {
                    visitExpr(e->callee);
                }
                if (callee == "except") {
                    t = classify("error");
                    out.callKind = CallKind::Except;
                } else if (callee == "freeze") {
                    t = classify("any");
                    out.callKind = CallKind::Freeze;
                } else if (callee == "cook") {
                    t = classify("any");
                    out.callKind = CallKind::Cook;
                } else if (callee == "send") {
                    t = classify("any");
                    out.callKind = CallKind::Send;
                } else if (callee == "call") {
                    t = classify("any");
                    out.callKind = CallKind::Call;
                } else if (out.resolvedCall.empty()) {
                    auto f = funcsByName_.find(callee);
                    if (f != funcsByName_.end() && !f->second.empty()) {
                        chosen = f->second.front();
                        if (!chosen->ret.empty()) t = fromTypeRef(chosen->ret);
                        out.resolvedCall = callee;
                        const bool chosenNative = declNative_.count(chosen) && declNative_.at(chosen);
                        out.callKind = chosenNative ? CallKind::Native : CallKind::Normal;
                    } else {
                        t = classify("any");
                        out.callKind = CallKind::Native;
                        out.nativeOpaque = true;
                    }
                }
                out.callReturn = t;
                if (chosen) {
                    for (const auto &p : chosen->params)
                        out.callParams.push_back(fromTypeRef(p.first));
                    out.callVariadic = chosen->variadic;
                    out.callVariadicFixed = chosen->variadic && !chosen->params.empty()
                        ? static_cast<int>(chosen->params.size() - 1) : 0;
                    for (size_t i = 0; i < e->args.size(); ++i) {
                        if (chosen->variadic && i >= static_cast<size_t>(out.callVariadicFixed)) continue;
                        if (i < chosen->params.size())
                            annotateConversion(e->args[i], fromTypeRef(chosen->params[i].first));
                    }
                }
                break;
            }
            case Expr::INDEX: {
                ResolvedType b = visitExpr(e->base);
                visitExpr(e->index);
                out.lvalue = true;
                if (b.repr == RuntimeRepr::Array || b.repr == RuntimeRepr::Dict)
                    t = classify(b.elementName);
                else
                    t = classify("any");
                break;
            }
            case Expr::MEMBER: {
                ResolvedType b = visitExpr(e->base);
                const std::string m = memberName(*e);
                out.isMember = true;
                if (const ClassInfo *ci = findClass(b.name)) {
                    if (const Decl *fd = findField(*ci, m)) {
                        t = fromTypeRef(fd->ret);
                        if (std::find(fd->modifiers.begin(), fd->modifiers.end(), "heap") !=
                                fd->modifiers.end() &&
                            t.repr == RuntimeRepr::GcObject && !isStackClass(t.name))
                            t = asHeapPtr(t);
                        out.lvalue = true;
                        out.isField = true;
                        out.resolvedField = ci->qname + "::" + m;
                    } else if (const Decl *md = findMethod(*ci, m)) {
                        t = fromTypeRef(md->ret);
                        out.resolvedField = ci->qname + "::" + m;
                    }
                } else if (b.repr == RuntimeRepr::Dict) {
                    if (m == "length") t = classify("sizeT");
                    else t = b.elementName.empty() ? classify("any") : classify(b.elementName);
                } else if (b.repr == RuntimeRepr::Array && m == "length") {
                    t = classify("sizeT");
                } else {
                    t = classify("any");
                }
                break;
            }
            case Expr::INC_DEC:
                t = visitExpr(e->lhs);
                out.lvalue = true;
                break;
            case Expr::NEW_EXPR: {
                ResolvedType target = fromTypeRef(e->newType);
                for (const auto &a : e->args) visitExpr(a);
                visitExpr(e->arraySize);
                out.isNew = true;
                if (isStackClass(e->newType.toString())) {
                    // Stack classes are materialized as values (`Path(args)`);
                    // their IR type must not look like an owning heap pointer.
                    t = target;
                    t.storage = StorageClass::Stack;
                    out.callReturn = target;
                    break;
                }
                t = target;
                t.repr = RuntimeRepr::PtrHandle;
                t.cppType = "es::Ptr<" + target.cppType + ">";
                t.owning = true;
                t.storage = StorageClass::Heap;
                out.callKind = CallKind::Make;
                out.resolvedCall = "es::make<" + target.cppType + ">";
                out.callReturn = target;
                break;
            }
            case Expr::SIZEOF:
                visitExpr(e->lhs);
                t = classify("sizeT");
                break;
            case Expr::ARRAY_LIT: {
                ResolvedType first = classify("any");
                bool got = false;
                for (const auto &p : e->arrayItems) {
                    ResolvedType x = visitExpr(p);
                    if (!got) { first = x; got = true; }
                }
                t = classify("arr<" + first.name + ">");
                break;
            }
            case Expr::DICT_LIT: {
                ResolvedType first = classify("any");
                bool got = false;
                for (const auto &kv : e->dictItems) {
                    visitExpr(kv.first);
                    ResolvedType v = visitExpr(kv.second);
                    if (!got) { first = v; got = true; }
                }
                t = classify("dict<" + first.name + ">");
                break;
            }
            case Expr::NATIVE:
            case Expr::RAW:
            case Expr::LAMBDA:
                t = classify("any");
                out.nativeOpaque = true;
                break;
        }

        out.type = t;
        out.isCached = e->isCached;
        out.isInitList = e->isInitList;
        out.isSafeNav = e->isSafeNav;
        out.isConst = t.isConst;
        out.requiresRoot = !out.lvalue && !out.isNew &&
            (t.repr == RuntimeRepr::GcObject || t.repr == RuntimeRepr::PtrHandle ||
             t.repr == RuntimeRepr::Any || t.repr == RuntimeRepr::Array ||
             t.repr == RuntimeRepr::Dict);
        if (const ClassInfo *ci = findClass(t.name)) out.type.native = ci->native;
        ir_.exprByNode[e.get()] = ir_.exprs.size();
        ir_.exprs.push_back(std::move(out));
        return t;
    }

    std::string errorNameFrom(const ExprPtr &e) const {
        if (!e) return {};
        if (e->kind == Expr::IDENT) return e->text;
        if (e->kind == Expr::MEMBER) {
            std::string s;
            for (const auto &m : e->members) {
                if (!s.empty()) s += "::";
                s += m;
            }
            if (!s.empty()) return s;
        }
        return e->text.empty() ? std::string("<error>") : e->text;
    }

    void visitStmt(const StmtPtr &s, int loopDepth) {
        if (!s) return;
        StmtIR out;
        out.id = nextStmtId_++;
        out.node = s.get();
        out.loopDepth = loopDepth;
        out.currentFunctionReturn = currentRet_.name;

        switch (s->kind) {
            case Stmt::BLOCK:
                pushScope();
                for (const auto &b : s->body) visitStmt(b, loopDepth);
                popScope();
                break;
            case Stmt::VAR_DECL: {
                ResolvedType initType = s->initExpr ? visitExpr(s->initExpr) : classify("any");
                ResolvedType t = (s->type.empty()) ? initType
                    : fromTypeRef(s->type, storageOfString(s->storage));
                if (!s->type.empty() && s->initExpr) annotateConversion(s->initExpr, t);
                const bool heapBinding = s->storage == "heap" ||
                    (s->initExpr && s->initExpr->kind == Expr::NEW_EXPR);
                if (heapBinding && t.repr == RuntimeRepr::GcObject && !isStackClass(t.name))
                    t = asHeapPtr(t);
                if (!s->name.empty()) scopes_.back()[s->name] = t;
                out.declaredType = t.name;
                out.storage = s->storage;
                break;
            }
            case Stmt::IF:
                visitExpr(s->cond);
                visitStmt(s->thenBranch, loopDepth);
                visitStmt(s->elseBranch, loopDepth);
                break;
            case Stmt::WHILE:
                visitExpr(s->cond);
                out.safepoint = true;
                out.rootLocals = rootLocals();
                visitStmt(!s->body.empty() ? s->body[0] : s->thenBranch, loopDepth + 1);
                break;
            case Stmt::DO:
                out.safepoint = true;
                out.rootLocals = rootLocals();
                visitStmt(!s->body.empty() ? s->body[0] : s->thenBranch, loopDepth + 1);
                visitExpr(s->cond);
                break;
            case Stmt::FOR:
                pushScope();
                visitStmt(s->init, loopDepth);
                visitExpr(s->cond);
                visitStmt(s->incr, loopDepth);
                out.safepoint = true;
                out.rootLocals = rootLocals();
                visitStmt(!s->body.empty() ? s->body[0] : s->thenBranch, loopDepth + 1);
                popScope();
                break;
            case Stmt::FOR_IN:
                pushScope();
                if (!s->name.empty()) {
                    ResolvedType lt = s->type.empty() ? classify("any") : fromTypeRef(s->type);
                    scopes_.back()[s->name] = lt;
                    out.declaredType = lt.name;
                }
                visitExpr(s->expr);
                out.safepoint = true;
                out.rootLocals = rootLocals();
                visitStmt(!s->body.empty() ? s->body[0] : s->thenBranch, loopDepth + 1);
                popScope();
                break;
            case Stmt::RETURN:
                out.isReturn = true;
                visitExpr(s->expr);
                annotateConversion(s->expr, currentRet_);
                break;
            case Stmt::BREAK:
                out.isBreak = true;
                break;
            case Stmt::CONTINUE:
                out.isContinue = true;
                break;
            case Stmt::RAISE:
                out.isRaise = true;
                out.raiseError = errorNameFrom(s->expr);
                out.minimalReturn = minimalReturnFor(currentRet_);
                visitExpr(s->expr);
                break;
            case Stmt::NATIVE_CODE:
                out.nativeOpaque = true;
                out.nativeLang = s->nativeLang;
                break;
            case Stmt::EXPR_STMT:
                visitExpr(s->expr);
                break;
            default:
                break;
        }
        ir_.stmtByNode[s.get()] = ir_.stmts.size();
        ir_.stmts.push_back(std::move(out));
    }

    void visitFunctions(const std::shared_ptr<Program> &p) {
        if (!p) return;
        std::function<void(const std::vector<DeclPtr> &)> walk =
            [&](const std::vector<DeclPtr> &list) {
                for (const auto &d : list) {
                    if (!d) continue;
                    if (d->kind == Decl::FUNCTION || d->kind == Decl::OPERATOR) {
                        if (!d->body) continue;
                        const std::string savedClass = currentClass_;
                        currentClass_ = declQName_[d.get()];
                        const auto pos = currentClass_.rfind("::");
                        if (pos != std::string::npos) currentClass_ = currentClass_.substr(0, pos);
                        currentRet_ = fromTypeRef(d->ret);
                        pushScope();
                        for (size_t pi = 0; pi < d->params.size(); ++pi) {
                            if (d->variadic && pi + 1 == d->params.size()) continue; // C++ pack
                            const auto &param = d->params[pi];
                            scopes_.back()[param.second] = fromTypeRef(param.first);
                        }
                        visitStmt(d->body, 0);
                        auto dit = ir_.declByNode.find(d.get());
                        auto sit = ir_.stmtByNode.find(d->body.get());
                        if (dit != ir_.declByNode.end() && sit != ir_.stmtByNode.end())
                            ir_.decls[dit->second].bodyStmtId = ir_.stmts[sit->second].id;
                        popScope();
                        currentClass_ = savedClass;
                    } else if (d->kind == Decl::NAMESPACE || d->kind == Decl::TEMPLATE ||
                               d->kind == Decl::EXTERN_BLOCK) {
                        walk(d->nested);
                    } else if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                        walk(d->members);
                    }
                }
            };
        walk(p->decls);
    }

    std::string currentClass_;
};

} // namespace

const ExprIR *AstIR::expression(const Elica::Parsing::Expr *e) const {
    auto it = exprByNode.find(e);
    return it == exprByNode.end() ? nullptr : &exprs[it->second];
}

const StmtIR *AstIR::statement(const Elica::Parsing::Stmt *s) const {
    auto it = stmtByNode.find(s);
    return it == stmtByNode.end() ? nullptr : &stmts[it->second];
}

const DeclIR *AstIR::declaration(const Elica::Parsing::Decl *d) const {
    auto it = declByNode.find(d);
    return it == declByNode.end() ? nullptr : &decls[it->second];
}

AstIR buildAstIR(
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &elyPrograms,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &nativePrograms,
    const Elica::Semantic::AnalysisResult &semantic) {
    AstIR ir;
    Builder b(ir, semantic);
    b.build(elyPrograms, nativePrograms);
    return ir;
}

void printAstIR(const AstIR &ir, std::ostream &os) {
    os << "AST IR\n";
    os << "  Expressions: " << ir.exprs.size()
       << ", Statements: " << ir.stmts.size()
       << ", Declarations: " << ir.decls.size()
       << ", TypeInfo plans: " << ir.typePlans.size() << "\n";
    size_t lvalues = 0, barriers = 0, roots = 0, safepoints = 0, raises = 0;
    for (const auto &e : ir.exprs) {
        if (e.lvalue) ++lvalues;
        if (e.writeBarrier) ++barriers;
        if (e.requiresRoot) ++roots;
    }
    for (const auto &s : ir.stmts) {
        if (s.safepoint) ++safepoints;
        if (s.isRaise) ++raises;
    }
    os << "  Annotated: lvalues=" << lvalues << ", barriers=" << barriers
       << ", roots=" << roots << ", safepoints=" << safepoints
       << ", raises=" << raises << "\n";
    for (const auto &p : ir.typePlans) {
        os << "  TypeInfo " << p.symbol << " (" << p.qualifiedName << "): "
           << p.fields.size() << " fields\n";
        for (const auto &f : p.fields)
            os << "    " << f.name << " : " << f.type.name
               << " [" << f.typeInfoKind << "]\n";
    }
    for (const auto &d : ir.decls) {
        if (d.kind == "function" || d.kind == "class" || d.kind == "struct") {
            os << "  " << d.kind << " " << d.qualifiedName
               << " -> " << d.type.name;
            if (!d.params.empty()) {
                os << " (";
                for (size_t i = 0; i < d.params.size(); ++i) {
                    if (i) os << ", ";
                    os << d.params[i].name;
                }
                os << ")";
            }
            os << "\n";
        }
    }
}

} // namespace Elica::IR
