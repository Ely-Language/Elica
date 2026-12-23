// SPDX-License-Identifier: MIT
#include "codegen/type_info_gen.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>

namespace Elica::Codegen {

namespace {

using Elica::Parsing::Decl;
using Elica::Parsing::DeclPtr;
using Elica::Parsing::Expr;
using Elica::Parsing::Program;
using Elica::Parsing::Stmt;
using Elica::Parsing::TypeRef;

struct FieldRec {
    std::string name;
    std::string typeText; // may contain template parameters / substitutions
    std::string ownerCpp; // C++ class that directly declares this field
};

struct TypeRecord {
    DeclPtr decl;
    std::string qualifiedName; // canonical, e.g. app::Player or Box<int>
    std::string namespaceName;
    std::string simpleName;    // Player, Box
    std::string cppName;       // C++ type spelling for sizeof/offsetof
    bool isTemplate = false;
    std::vector<std::string> templateParams;
    std::vector<FieldRec> fields;
    std::vector<std::string> baseTexts;
    std::vector<std::string> bases; // resolved qualified names
    std::string symbol;             // ely_ti_<symbol>
    bool emit = true;
};

static std::string trimCopy(std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

static std::string replaceAll(std::string s, const std::string &from, const std::string &to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

static std::string splitQualified(std::string s) {
    // `mod.Class` / spaces in qualified spelling are accepted as `::`.
    s = trimCopy(std::move(s));
    for (char &c : s) {
        if (c == '.' || c == ' ' || c == '\t') c = ':';
    }
    std::string out;
    bool prevColon = false;
    for (char c : s) {
        if (c == ':') {
            if (!prevColon) out.push_back(':');
            prevColon = true;
        } else {
            prevColon = false;
            out.push_back(c);
        }
    }
    return out;
}

static std::string compactType(std::string s) {
    s = trimCopy(std::move(s));
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isspace(c)) {
            out.push_back(s[i]);
            continue;
        }
        // Preserve a single space between identifier words (unsigned long,
        // heap point), but remove it next to type punctuation.
        size_t j = i;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
        if (out.empty() || j >= s.size()) { i = j - 1; continue; }
        char prev = out.back();
        char next = s[j];
        bool punct = prev == '<' || prev == '>' || prev == ',' || prev == ':' ||
                     prev == '*' || prev == '&' || prev == '.' ||
                     next == '<' || next == '>' || next == ',' || next == ':' ||
                     next == '*' || next == '&' || next == '.' || next == ' ' ||
                     prev == ' ';
        if (!punct && out.back() != ' ') out.push_back(' ');
        i = j - 1;
    }
    return out;
}

static std::string typeRefText(const TypeRef &t) {
    std::string s;
    for (size_t i = 0; i < t.words.size(); ++i) {
        if (i) s += ' ';
        s += t.words[i];
    }
    for (int i = 0; i < t.pointerDepth; ++i) s += '*';
    if (t.isReference) s += '&';
    return trimCopy(std::move(s));
}

static bool startsWith(const std::string &s, const std::string &p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

static std::string stripQualifiers(std::string s) {
    s = trimCopy(std::move(s));
    for (;;) {
        bool changed = false;
        for (const char *q : {"const ", "volatile ", "struct ", "class ",
                              "typename ", "enum ", "heap ", "stack ",
                              "static ", "temp "}) {
            if (startsWith(s, q)) {
                s = trimCopy(s.substr(std::string(q).size()));
                changed = true;
            }
        }
        if (!changed) break;
    }
    return s;
}

static std::string joinArgs(const std::vector<std::string> &args) {
    std::string out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) out += ",";
        out += compactType(args[i]);
    }
    return out;
}

static bool splitGenericText(const std::string &tok, std::string &base,
                             std::vector<std::string> &args) {
    size_t lt = tok.find('<');
    if (lt == std::string::npos) return false;
    size_t depth = 0, rt = std::string::npos;
    for (size_t i = lt; i < tok.size(); ++i) {
        if (tok[i] == '<') ++depth;
        else if (tok[i] == '>') {
            --depth;
            if (depth == 0) { rt = i; break; }
        }
    }
    if (rt == std::string::npos) return false;
    base = trimCopy(tok.substr(0, lt));
    std::string inner = tok.substr(lt + 1, rt - lt - 1);
    std::string cur;
    int d = 0;
    for (char c : inner) {
        if (c == '<' || c == '(') ++d;
        else if (c == '>' || c == ')') --d;
        if (c == ',' && d == 0) {
            args.push_back(trimCopy(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!trimCopy(cur).empty() || (!inner.empty() && inner.back() == ','))
        args.push_back(trimCopy(cur));
    return true;
}

// Replace template parameter identifiers in a type spelling.
static std::string substituteTypeText(const std::string &text,
                                      const std::map<std::string, std::string> &subst) {
    if (subst.empty()) return text;
    std::string out;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (std::isalpha(c) || c == '_') {
            size_t j = i;
            while (j < text.size()) {
                unsigned char d = static_cast<unsigned char>(text[j]);
                if (!std::isalnum(d) && text[j] != '_') break;
                ++j;
            }
            std::string word = text.substr(i, j - i);
            auto it = subst.find(word);
            out += (it != subst.end()) ? it->second : word;
            i = j;
        } else {
            out.push_back(text[i++]);
        }
    }
    return out;
}

class TypeInfoGenerator {
public:
    explicit TypeInfoGenerator(TypeInfoGenOptions opts) : opts_(std::move(opts)) {}

    TypeInfoOutput run(const std::vector<std::shared_ptr<Program>> &programs) {
        for (const auto &p : programs) {
            if (p) collectDecls(p->decls, "");
        }
        // Collect concrete generic references from declarations and bodies.
        for (const auto &p : programs) {
            if (p) scanDeclsForTypes(p->decls, "", 0);
        }
        // Resolve inheritance and discover nested generic instances from fields.
        resolveAllBases();
        // Emit types in deterministic name order. Base types first where possible.
        std::vector<TypeRecord *> emitRecords;
        for (auto &kv : records_) {
            if (kv.second.emit) emitRecords.push_back(&kv.second);
        }
        std::sort(emitRecords.begin(), emitRecords.end(),
                  [](const TypeRecord *a, const TypeRecord *b) {
                      return a->qualifiedName < b->qualifiedName;
                  });
        assignSymbols(emitRecords);
        emit(emitRecords);
        return std::move(out_);
    }

private:
    TypeInfoGenOptions opts_;
    std::map<std::string, TypeRecord> records_;    // concrete / non-template types
    std::map<std::string, TypeRecord> templates_;  // class/struct templates
    std::map<std::string, std::string> aliases_;   // alias -> type spelling
    std::set<std::string> processedInstances_;
    TypeInfoOutput out_;
    int instanceBudget_ = 512;

    static std::string qualify(const std::string &ns, const std::string &name) {
        std::string n = splitQualified(name);
        if (n.empty()) return {};
        if (startsWith(n, "::")) return n.substr(2);
        if (n.find("::") != std::string::npos) return n;
        if (ns.empty()) return n;
        return ns + "::" + n;
    }

    void collectDecls(const std::vector<DeclPtr> &decls, const std::string &ns) {
        for (const auto &d : decls) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                std::string n = splitQualified(d->name);
                if (startsWith(n, "::")) n = n.substr(2);
                std::string next = n.empty() ? ns : (ns.empty() ? n : ns + "::" + n);
                collectDecls(d->nested, next);
                continue;
            }
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                TypeRecord r;
                r.decl = d;
                r.namespaceName = ns;
                r.simpleName = d->name;
                r.qualifiedName = qualify(ns, d->name);
                r.cppName = r.qualifiedName;
                r.isTemplate = !d->templateParams.empty();
                r.templateParams = d->templateParams;
                r.baseTexts = d->bases;
                if (r.baseTexts.empty() && !d->baseName.empty())
                    r.baseTexts.push_back(d->baseName);
                for (const auto &m : d->members) {
                    if (!m || m->kind != Decl::VARIABLE) continue;
                    bool skip = false;
                    for (const auto &mod : m->modifiers)
                        if (mod == "static" || mod == "temp" || mod == "unwait") skip = true;
                    if (skip) continue;
                    r.fields.push_back({m->name, typeRefText(m->ret)});
                }
                const std::string childNs = ns.empty() ? d->name : ns + "::" + d->name;
                if (r.isTemplate) {
                    templates_[r.qualifiedName] = std::move(r);
                } else {
                    records_[r.qualifiedName] = std::move(r);
                }
                // Nested classes/structs are emitted as qualified C++ types
                // (Outer::Inner) with their own TypeInfo/TypeInfoOf.
                std::vector<DeclPtr> nested;
                for (const auto &m : d->members) {
                    if (m && (m->kind == Decl::CLASS || m->kind == Decl::STRUCT))
                        nested.push_back(m);
                }
                if (!nested.empty()) collectDecls(nested, childNs);
                continue;
            }
            if (d->kind == Decl::TYPEDEF) {
                std::string n = qualify(ns, d->name);
                if (!n.empty()) aliases_[n] = typeRefText(d->aliasType);
            }
        }
    }

    const TypeRecord *findTemplate(const std::string &name, const std::string &ns) const {
        std::string n = splitQualified(name);
        if (n.empty()) return nullptr;
        if (startsWith(n, "::")) n = n.substr(2);
        auto it = templates_.find(n);
        if (it != templates_.end()) return &it->second;
        if (n.find("::") == std::string::npos && !ns.empty()) {
            it = templates_.find(ns + "::" + n);
            if (it != templates_.end()) return &it->second;
        }
        if (n.find('<') == std::string::npos) {
            const TypeRecord *found = nullptr;
            for (const auto &kv : templates_) {
                size_t p = kv.first.rfind("::");
                std::string simple = p == std::string::npos ? kv.first : kv.first.substr(p + 2);
                if (simple == n) {
                    if (found) return nullptr;
                    found = &kv.second;
                }
            }
            return found;
        }
        return nullptr;
    }

    const TypeRecord *findRecord(const std::string &name, const std::string &ns) const {
        std::string n = compactType(name);
        if (n.empty()) return nullptr;
        n = splitQualified(n);
        if (startsWith(n, "::")) n = n.substr(2);
        auto it = records_.find(n);
        if (it != records_.end()) return &it->second;
        if (!ns.empty() && n.find("::") == std::string::npos) {
            it = records_.find(ns + "::" + n);
            if (it != records_.end()) return &it->second;
        }
        std::string base;
        std::vector<std::string> args;
        if (splitGenericText(n, base, args)) {
            const TypeRecord *tpl = findTemplate(base, ns);
            if (tpl) {
                std::string key = tpl->qualifiedName + "<" + joinArgs(args) + ">";
                it = records_.find(key);
                if (it != records_.end()) return &it->second;
            }
        }
        if (n.find('<') == std::string::npos) {
            const TypeRecord *found = nullptr;
            for (const auto &kv : records_) {
                size_t p = kv.first.rfind("::");
                std::string simple = p == std::string::npos ? kv.first : kv.first.substr(p + 2);
                if (simple == n) {
                    if (found) return nullptr;
                    found = &kv.second;
                }
            }
            return found;
        }
        return nullptr;
    }

    std::string resolveAlias(std::string text, const std::string &ns,
                             std::set<std::string> &seen) const {
        std::string clean = stripQualifiers(compactType(text));
        if (clean.empty() || clean.find('*') != std::string::npos ||
            clean.find('&') != std::string::npos)
            return text;
        std::string key = qualify(ns, clean);
        auto it = aliases_.find(key);
        if (it == aliases_.end()) {
            if (clean.find("::") != std::string::npos ||
                clean.find('<') != std::string::npos)
                return text;
            // unique simple-name alias lookup
            const std::string *target = nullptr;
            std::string foundKey;
            for (const auto &kv : aliases_) {
                size_t p = kv.first.rfind("::");
                std::string simple = p == std::string::npos ? kv.first : kv.first.substr(p + 2);
                if (simple == clean) {
                    if (target) return text;
                    target = &kv.second;
                    foundKey = kv.first;
                }
            }
            if (!target) return text;
            if (!seen.insert(foundKey).second) return text;
            return resolveAlias(*target, ns, seen);
        }
        if (!seen.insert(key).second) return text;
        return resolveAlias(it->second, ns, seen);
    }

    const TypeRecord *findRecordOrInstantiate(const std::string &text,
                                              const std::string &ns,
                                              int depth = 0) {
        std::string clean = stripQualifiers(compactType(text));
        while (!clean.empty() && (clean.back() == '*' || clean.back() == '&')) clean.pop_back();
        std::string base;
        std::vector<std::string> args;
        if (!splitGenericText(clean, base, args)) {
            return findRecord(clean, ns);
        }
        const TypeRecord *tpl = findTemplate(base, ns);
        if (!tpl) return findRecord(clean, ns);
        if (tpl->templateParams.size() != args.size()) return nullptr;
        return instantiate(*tpl, args, depth);
    }

    TypeRecord *instantiate(const TypeRecord &tpl, const std::vector<std::string> &args,
                            int depth) {
        if (depth > 12 || instanceBudget_ <= 0) return nullptr;
        std::string key = tpl.qualifiedName + "<" + joinArgs(args) + ">";
        auto existing = records_.find(key);
        if (existing != records_.end()) return &existing->second;
        --instanceBudget_;
        TypeRecord inst;
        inst.decl = tpl.decl;
        inst.namespaceName = tpl.namespaceName;
        inst.simpleName = tpl.simpleName + "<" + joinArgs(args) + ">";
        inst.qualifiedName = key;
        inst.cppName = tpl.cppName + "<" + joinArgs(args) + ">";
        inst.isTemplate = false;
        inst.templateParams = {};
        inst.baseTexts = tpl.baseTexts;
        inst.emit = true;
        std::map<std::string, std::string> subst;
        for (size_t i = 0; i < tpl.templateParams.size() && i < args.size(); ++i)
            subst[tpl.templateParams[i]] = compactType(args[i]);
        for (auto &f : tpl.fields)
            inst.fields.push_back({f.name, substituteTypeText(f.typeText, subst)});
        for (auto &b : inst.baseTexts) b = substituteTypeText(b, subst);
        auto inserted = records_.emplace(key, std::move(inst));
        TypeRecord *rec = &inserted.first->second;
        // Discover instances nested in type arguments and substituted fields.
        for (const auto &a : args) discoverTypes(a, tpl.namespaceName, depth + 1);
        for (const auto &f : rec->fields) discoverTypes(f.typeText, tpl.namespaceName, depth + 1);
        for (const auto &b : rec->baseTexts) discoverTypes(b, tpl.namespaceName, depth + 1);
        return rec;
    }

    void discoverTypes(const std::string &text, const std::string &ns, int depth = 0) {
        if (depth > 12 || instanceBudget_ <= 0) return;
        std::string clean = stripQualifiers(compactType(text));
        while (!clean.empty() && (clean.back() == '*' || clean.back() == '&')) clean.pop_back();
        std::string base;
        std::vector<std::string> args;
        if (!splitGenericText(clean, base, args)) return;
        const TypeRecord *tpl = findTemplate(base, ns);
        if (tpl && tpl->templateParams.size() == args.size()) {
            TypeRecord *inst = instantiate(*tpl, args, depth);
            if (inst && processedInstances_.insert(inst->qualifiedName).second) {
                // fields of the instance were already substituted; discover nested types
                for (const auto &f : inst->fields) discoverTypes(f.typeText, inst->namespaceName, depth + 1);
            }
        }
        for (const auto &a : args) discoverTypes(a, ns, depth + 1);
    }

    static bool isPrimitiveName(const std::string &base) {
        static const std::set<std::string> prim = {
            "byte", "ubyte", "short", "ushort", "int", "uint", "more", "umore",
            "long", "signed", "unsigned", "float", "double", "flt", "noised",
            "bool", "char", "str", "atom", "sentinel", "null", "undefined",
            "error", "sizeT", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64"
        };
        return prim.count(base) != 0;
    }

    struct FieldMap {
        std::string kind;       // ::es::TypeKind::...
        const TypeRecord *pointee = nullptr;
        bool warnAny = false;
        bool warnUnknown = false;
    };

    FieldMap mapFieldType(const std::string &raw, const std::string &ns,
                          int depth = 0) {
        std::string clean = stripQualifiers(compactType(raw));
        if (clean.empty()) return {"::es::TypeKind::Primitive", nullptr, false, false};
        while (!clean.empty() && (clean.back() == '*' || clean.back() == '&')) {
            clean.pop_back();
            return {"::es::TypeKind::Custom", nullptr, false, false}; // raw FFI pointer/ref
        }
        if (clean.find('*') != std::string::npos || clean.find('&') != std::string::npos)
            return {"::es::TypeKind::Custom", nullptr, false, false};
        std::set<std::string> seen;
        std::string resolved = resolveAlias(raw, ns, seen);
        std::string rclean = stripQualifiers(compactType(resolved));
        if (rclean != clean && !rclean.empty() && rclean != raw)
            clean = rclean;

        std::string base;
        std::vector<std::string> args;
        if (splitGenericText(clean, base, args)) {
            base = trimCopy(base);
            if (base == "arr") {
                const TypeRecord *pointee = nullptr;
                if (!args.empty()) pointee = findRecordOrInstantiate(args[0], ns, depth + 1);
                return {"::es::TypeKind::Array", pointee, false, false};
            }
            if (base == "dict") {
                const TypeRecord *pointee = nullptr;
                if (!args.empty()) pointee = findRecordOrInstantiate(args[0], ns, depth + 1);
                return {"::es::TypeKind::Dict", pointee, false, false};
            }
            if (base == "Ptr" || base == "ptr") {
                // Ptr<T> is an owning GC handle; its first member is the raw
                // GC pointer at the field offset.  pointee is T's TypeInfo when
                // T is a user type (ForeignObject/primitive => nullptr).
                const TypeRecord *pointee = nullptr;
                if (!args.empty())
                    pointee = findRecordOrInstantiate(args[0], ns, depth + 1);
                return {"::es::TypeKind::GCObject", pointee, false, false};
            }
            const TypeRecord *rec = findRecordOrInstantiate(clean, ns, depth + 1);
            if (rec) return {"::es::TypeKind::GCObject", rec, false, false};
            if (isPrimitiveName(base)) return {"::es::TypeKind::Primitive", nullptr, false, false};
            return {"::es::TypeKind::Custom", nullptr, false, true};
        }

        base = trimCopy(clean);
        if (base == "any") {
            // `any` is an owning 8-byte tagged value passed by value.  GC
            // tracing skips it (the GC root rule sees refCount > 0 for a
            // GCPtr payload); keeping the field Primitive also preserves its
            // 8-byte size for fieldSize/Frozen raw-copy handling.
            return {"::es::TypeKind::Primitive", nullptr, false, false};
        }
        if (base == "ForeignObject")
            return {"::es::TypeKind::Custom", nullptr, false, false};
        if (base == "Ptr" || base == "ptr") {
            // Bare Ptr without template argument: still a GC handle pointer.
            return {"::es::TypeKind::GCObject", nullptr, false, false};
        }
        if (isPrimitiveName(base))
            return {"::es::TypeKind::Primitive", nullptr, false, false};
        if (const TypeRecord *rec = findRecordOrInstantiate(base, ns, depth + 1))
            return {"::es::TypeKind::GCObject", rec, false, false};
        return {"::es::TypeKind::Custom", nullptr, false, true};
    }

    void resolveBase(TypeRecord &r) {
        for (const auto &raw : r.baseTexts) {
            const TypeRecord *b = findRecordOrInstantiate(raw, r.namespaceName);
            if (b) r.bases.push_back(b->qualifiedName);
        }
    }

    void resolveAllBases() {
        // Instances may discover bases while fields are mapped; iterate until stable.
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            size_t before = records_.size();
            for (auto &kv : records_) {
                if (!kv.second.bases.empty() || kv.second.baseTexts.empty()) continue;
                resolveBase(kv.second);
                if (!kv.second.bases.empty()) changed = true;
            }
            for (auto &kv : templates_) {
                (void)kv;
            }
            if (!changed && records_.size() == before) break;
        }
    }

    void collectFields(const TypeRecord &r, std::vector<FieldRec> &out,
                       std::set<std::string> &visiting, const std::string &childNs) {
        if (!visiting.insert(r.qualifiedName).second) return;
        for (const auto &b : r.bases) {
            auto it = records_.find(b);
            if (it != records_.end()) collectFields(it->second, out, visiting, r.namespaceName);
        }
        for (const auto &f : r.fields) {
            FieldRec copy = f;
            copy.ownerCpp = r.cppName;
            out.push_back(std::move(copy));
        }
        (void)childNs;
        visiting.erase(r.qualifiedName);
    }

    std::string typeInfoIncludeLine() const {
        const std::string &inc = opts_.typeInfoInclude;
        if (inc.empty()) return "#include <meta/type_info.h>";
        if (inc.front() == '<' || inc.front() == '"') return "#include " + inc;
        return "#include \"" + inc + "\"";
    }

    std::string typesIncludeLine() const {
        if (opts_.typesInclude.empty()) return {};
        const std::string &inc = opts_.typesInclude;
        if (inc.front() == '<' || inc.front() == '"') return "#include " + inc + "\n";
        return "#include \"" + inc + "\"\n";
    }

    static std::string sanitizeSymbol(const std::string &qname) {
        std::string s;
        for (unsigned char c : qname) {
            if (std::isalnum(c) || c == '_') s.push_back(static_cast<char>(c));
            else s.push_back('_');
        }
        while (!s.empty() && s.back() == '_') s.pop_back();
        if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0]))) s = "_" + s;
        return s;
    }

    void assignSymbols(const std::vector<TypeRecord *> &recs) {
        std::set<std::string> used;
        for (TypeRecord *r : recs) {
            std::string base = sanitizeSymbol(r->qualifiedName);
            std::string s = base;
            int n = 2;
            while (used.count(s)) s = base + "_" + std::to_string(n++);
            used.insert(s);
            r->symbol = s;
        }
    }

    void emit(const std::vector<TypeRecord *> &recs) {
        std::ostringstream src;
        src << "#include <cstddef>\n";
        src << typeInfoIncludeLine() << "\n";
        src << "#include <meta/type_info_registry.h>\n";
        src << typesIncludeLine();
        src << "\n";

        // Forward declarations: required for cyclic fields and external linkage.
        for (TypeRecord *r : recs)
            src << "extern const ::es::TypeInfo ely_ti_" << r->symbol << ";\n";
        src << "\n";

        for (TypeRecord *r : recs) {
            std::vector<FieldRec> fields;
            std::set<std::string> visiting;
            collectFields(*r, fields, visiting, r->namespaceName);

            std::vector<std::string> descriptors;
            for (const auto &f : fields) {
                FieldMap fm = mapFieldType(f.typeText, r->namespaceName);
                if (fm.warnAny)
                    out_.warnings.push_back("field '" + r->qualifiedName + "." + f.name +
                        "': TypeKind has no Any; emitted GCObject/nullptr placeholder");
                if (fm.warnUnknown)
                    out_.warnings.push_back("field '" + r->qualifiedName + "." + f.name +
                        "': unknown type '" + f.typeText + "' mapped to Custom");
                std::string pointee = "nullptr";
                if (fm.pointee) pointee = "&ely_ti_" + fm.pointee->symbol;
                std::string line;
                if (opts_.useHelperAccessors) {
                    std::string owner = f.ownerCpp.empty() ? r->cppName : f.ownerCpp;
                    if (owner.rfind("::", 0) == 0) owner = owner.substr(2);
                    line = "    { offsetof(" + owner + ", " + f.name +
                           "), sizeof(static_cast<" + owner + "*>(nullptr)->" + f.name +
                           "), " + fm.kind + ", " + pointee + " },";
                } else {
                    line = "    { offsetof(" + r->cppName + ", " + f.name +
                           "), sizeof(((" + r->cppName + "*)nullptr)->" + f.name +
                           "), " + fm.kind + ", " + pointee + " },";
                }
                descriptors.push_back(line);
            }

            if (!descriptors.empty()) {
                src << "static const ::es::FieldDescriptor ely_fields_" << r->symbol
                    << "[] = {\n";
                for (const auto &line : descriptors) src << line << "\n";
                src << "};\n";
            }
            src << "const ::es::TypeInfo ely_ti_" << r->symbol << " = {\n"
                << "    \"" << r->qualifiedName << "\",\n"
                << "    ::es::TypeKind::GCObject,\n"
                << "    sizeof(" << r->cppName << "),\n"
                << "    alignof(" << r->cppName << "),\n"
                << "    " << (descriptors.empty() ? "nullptr" : ("ely_fields_" + r->symbol)) << ",\n"
                << "    " << descriptors.size() << "\n"
                << "};\n\n";

            GeneratedTypeInfo g;
            g.qualifiedName = r->qualifiedName;
            g.symbol = "ely_ti_" + r->symbol;
            g.cppTypeName = r->cppName;
            g.kind = "GCObject";
            g.fieldCount = descriptors.size();
            out_.types.push_back(std::move(g));
        }

        src << "void ely_registerAllTypeInfos() {\n";
        for (TypeRecord *r : recs)
            src << "    ::es::registerTypeInfo(&ely_ti_" << r->symbol << ");\n";
        src << "}\n";

        out_.source = src.str();

        std::ostringstream hdr;
        hdr << "#pragma once\n";
        hdr << typeInfoIncludeLine() << "\n";
        hdr << "#include <gc/make.h>\n";
        hdr << typesIncludeLine();
        for (TypeRecord *r : recs)
            hdr << "extern const ::es::TypeInfo ely_ti_" << r->symbol << ";\n";
        hdr << "void ely_registerAllTypeInfos();\n";
        hdr << "\n";
        // es::make<T>() / Ptr<T> resolve TypeInfo through this trait.
        hdr << "namespace es {\n";
        for (TypeRecord *r : recs) {
            hdr << "template <>\n"
                << "struct TypeInfoOf<::" << r->cppName << "> {\n"
                << "    static const TypeInfo* get() { return &::ely_ti_" << r->symbol << "; }\n"
                << "};\n";
        }
        hdr << "} // namespace es\n";
        out_.header = hdr.str();
    }

    // ---- AST type-reference discovery -------------------------------------

    void discoverTypeRef(const TypeRef &t, const std::string &ns) {
        discoverTypes(typeRefText(t), ns);
    }

    void scanExpr(const std::shared_ptr<Expr> &e, const std::string &ns) {
        if (!e) return;
        switch (e->kind) {
            case Expr::NEW_EXPR:
                discoverTypeRef(e->newType, ns);
                discoverExpr(e->arraySize, ns);
                for (const auto &a : e->args) discoverExpr(a, ns);
                return;
            case Expr::BINARY:
                discoverExpr(e->lhs, ns); discoverExpr(e->rhs, ns); return;
            case Expr::UNARY:
                discoverExpr(e->lhs, ns); return;
            case Expr::ASSIGN:
                discoverExpr(e->target, ns); discoverExpr(e->value, ns); return;
            case Expr::TERNARY:
                discoverExpr(e->cond, ns); discoverExpr(e->thenBranch, ns);
                discoverExpr(e->elseBranch, ns); return;
            case Expr::CALL:
                discoverExpr(e->callee, ns);
                for (const auto &a : e->args) discoverExpr(a, ns);
                return;
            case Expr::INDEX:
                discoverExpr(e->base, ns); discoverExpr(e->index, ns); return;
            case Expr::MEMBER:
                discoverExpr(e->base, ns); return;
            case Expr::INC_DEC:
                discoverExpr(e->lhs, ns); return;
            case Expr::SIZEOF:
                discoverTypeRef(e->newType, ns); discoverExpr(e->lhs, ns); return;
            case Expr::INTERP_STR: case Expr::ARRAY_LIT:
                for (const auto &p : e->parts) discoverExpr(p, ns);
                for (const auto &p : e->arrayItems) discoverExpr(p, ns);
                return;
            case Expr::DICT_LIT:
                for (const auto &kv : e->dictItems) {
                    discoverExpr(kv.first, ns); discoverExpr(kv.second, ns);
                }
                return;
            default: return;
        }
    }

    void discoverExpr(const std::shared_ptr<Expr> &e, const std::string &ns) {
        scanExpr(e, ns);
    }

    void scanStmt(const std::shared_ptr<Stmt> &s, const std::string &ns) {
        if (!s) return;
        discoverTypeRef(s->type, ns);
        discoverExpr(s->expr, ns);
        discoverExpr(s->cond, ns);
        discoverExpr(s->initExpr, ns);
        scanStmt(s->thenBranch, ns);
        scanStmt(s->elseBranch, ns);
        scanStmt(s->init, ns);
        scanStmt(s->incr, ns);
        for (const auto &b : s->body) scanStmt(b, ns);
    }

    void scanDeclsForTypes(const std::vector<DeclPtr> &decls, const std::string &ns,
                           int depth) {
        if (depth > 24) return;
        for (const auto &d : decls) {
            if (!d) continue;
            if (d->kind == Decl::NAMESPACE) {
                std::string n = splitQualified(d->name);
                if (startsWith(n, "::")) n = n.substr(2);
                std::string next = n.empty() ? ns : (ns.empty() ? n : ns + "::" + n);
                scanDeclsForTypes(d->nested, next, depth + 1);
                continue;
            }
            discoverTypeRef(d->aliasType, ns);
            discoverTypeRef(d->ret, ns);
            for (const auto &p : d->params) discoverTypeRef(p.first, ns);
            for (const auto &b : d->bases) discoverTypes(b, ns);
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                // A class template declaration is not concrete: its `T` fields
                // must not be turned into TypeInfo instances like `Box<T>`.
                if (!d->templateParams.empty()) continue;
                for (const auto &m : d->members) {
                    if (!m) continue;
                    discoverTypeRef(m->ret, ns);
                    for (const auto &p : m->params) discoverTypeRef(p.first, ns);
                    if (m->kind == Decl::FUNCTION) scanStmt(m->body, ns);
                }
            } else {
                scanStmt(d->body, ns);
            }
            scanDeclsForTypes(d->nested, ns, depth + 1);
        }
    }
};

} // namespace

TypeInfoOutput generateTypeInfo(
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &elyPrograms,
    const TypeInfoGenOptions &options) {
    TypeInfoGenerator gen(options);
    auto result = gen.run(elyPrograms);
    return result;
}

} // namespace Elica::Codegen
