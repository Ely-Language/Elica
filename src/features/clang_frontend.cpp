// SPDX-License-Identifier: MIT
#include "features/clang_frontend.h"
#include "core/utils.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#undef ERROR
#undef WARN
#endif

#ifdef ELICA_WITH_CLANG
#include <clang/AST/ASTContext.h>
#include <clang/AST/Decl.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/Type.h>
#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Tooling/Tooling.h>
#include <clang/Tooling/CompilationDatabase.h>
#include <clang/CodeGen/CodeGenAction.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#ifdef ELICA_WITH_LLD
#include <lld/Common/Driver.h>
#include <lld/Common/CommonLinkerContext.h>
#endif
#endif

#ifdef ELICA_WITH_LLD
LLD_HAS_DRIVER(mingw)
LLD_HAS_DRIVER(elf)
#endif

namespace Elica::Features {

namespace {
std::string trimCopy(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}
} // namespace

#ifdef ELICA_WITH_CLANG

namespace {

using namespace clang;
using ElyDecl = Elica::Parsing::Decl;
using Elica::Parsing::DeclPtr;
using Elica::Parsing::Program;
using Elica::Parsing::TypeRef;

class CollectingDiagConsumer : public DiagnosticConsumer {
public:
    CollectingDiagConsumer(std::vector<Elica::Core::Diagnostic> &out,
                           std::string displayName)
        : out_(out), displayName_(std::move(displayName)) {}

    void HandleDiagnostic(DiagnosticsEngine::Level level,
                          const Diagnostic &info) override {
        if (level < DiagnosticsEngine::Note) return;
        llvm::SmallString<256> text;
        info.FormatDiagnostic(text);
        auto diagLevel = (level >= DiagnosticsEngine::Error)
            ? Elica::Core::Diagnostic::ERROR
            : (level >= DiagnosticsEngine::Warning ? Elica::Core::Diagnostic::WARN
                                                    : Elica::Core::Diagnostic::INFO);
        auto cleanPath = [](std::string p) {
            std::error_code ec;
            if (p.empty()) return p;
            auto rel = std::filesystem::relative(p, std::filesystem::current_path(), ec);
            return ec || rel.empty() ? p : rel.string();
        };
        Elica::Core::Diagnostic d(diagLevel, cleanPath(displayName_), 0,
                                  std::string(text.str()));
        const SourceManager &sm = info.getSourceManager();
        SourceLocation loc = info.getLocation();
        if (loc.isValid()) {
            PresumedLoc ploc = sm.getPresumedLoc(loc);
            if (ploc.isValid()) {
                d.position.line = ploc.getLine();
                d.position.column = ploc.getColumn() ? ploc.getColumn() : 1;
                if (sm.getFileID(loc) != sm.getMainFileID())
                    d.path = cleanPath(ploc.getFilename());
            }
        }
        diagLevel_ = diagLevel;
        out_.push_back(std::move(d));
    }

private:
    std::vector<Elica::Core::Diagnostic> &out_;
    std::string displayName_;
    Elica::Core::Diagnostic::Level diagLevel_ = Elica::Core::Diagnostic::ERROR;
};

std::string normalizeTypeString(std::string s) {
    // Clang prints `int *`, Elica's canonical type spelling uses `int*`.
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == ' ' && i + 1 < s.size() &&
            (s[i + 1] == '*' || s[i + 1] == '&')) {
            continue;
        }
        if (s[i] == ' ' && !out.empty() &&
            (out.back() == '<' || out.back() == ',' || out.back() == ':')) {
            continue;
        }
        if (s[i] == '>' && !out.empty() && out.back() == ' ') out.pop_back();
        if (s[i] == ':' && !out.empty() && out.back() == ' ') out.pop_back();
        out.push_back(s[i]);
    }
    return trimCopy(std::move(out));
}

TypeRef makeTypeRef(QualType qt, ASTContext &ctx) {
    PrintingPolicy policy(ctx.getLangOpts());
    policy.SuppressTagKeyword = true;
    policy.FullyQualifiedName = true;
    std::string text = normalizeTypeString(qt.getAsString(policy));
    TypeRef tr;
    if (text.rfind("const ", 0) == 0) {
        tr.isConst = true;
        text = text.substr(6);
    }
    tr.words.push_back(text);
    return tr;
}

class AstExtractor {
public:
    AstExtractor(ASTContext &ctx, Program &program, const std::string &displayName)
        : ctx_(ctx), sm_(ctx.getSourceManager()), prog_(program), displayName_(displayName) {}

    void run() {
        if (TranslationUnitDecl *tu = ctx_.getTranslationUnitDecl())
            collectContext(tu, prog_.decls);
    }

private:
    ASTContext &ctx_;
    SourceManager &sm_;
    Program &prog_;
    const std::string &displayName_;

    bool inMainFile(const Decl *d) const {
        if (!d || d->isImplicit()) return false;
        SourceLocation loc = sm_.getExpansionLoc(d->getLocation());
        if (loc.isInvalid()) return false;
        return sm_.getFileID(loc) == sm_.getMainFileID();
    }

    void fillLocation(Elica::Parsing::Origin &origin, Elica::Core::Position &pos,
                      SourceLocation loc) {
        origin.file = displayName_;
        PresumedLoc ploc = sm_.getPresumedLoc(loc);
        if (ploc.isValid()) {
            origin.line = ploc.getLine();
            origin.col = ploc.getColumn();
            pos.line = ploc.getLine();
            pos.column = ploc.getColumn();
        }
    }

    std::vector<std::string> templateParams(const TemplateParameterList *list) {
        std::vector<std::string> out;
        if (!list) return out;
        for (unsigned i = 0; i < list->size(); ++i) {
            const NamedDecl *p = list->getParam(i);
            std::string n = p->getNameAsString();
            if (n.empty()) n = "T";
            out.push_back(n);
        }
        return out;
    }

    void fillFunction(const FunctionDecl *fd, ElyDecl &d,
                      const std::vector<std::string> &tparams = {}) {
        d.kind = ElyDecl::FUNCTION;
        d.name = fd->getNameAsString();
        d.isOperator = false;
        d.isCtor = isa<CXXConstructorDecl>(fd);
        d.isDtor = isa<CXXDestructorDecl>(fd);
        if (d.name.rfind("operator", 0) == 0 && !d.isCtor && !d.isDtor) {
            d.kind = ElyDecl::OPERATOR;
            d.isOperator = true;
            d.operatorString = trimCopy(d.name.substr(8));
        }
        d.ret = fd->getReturnType().isNull()
            ? TypeRef{}
            : makeTypeRef(fd->getReturnType(), ctx_);
        d.templateParams = tparams;
        for (const ParmVarDecl *p : fd->parameters()) {
            d.params.emplace_back(makeTypeRef(p->getType(), ctx_), p->getNameAsString());
            if (p->hasDefaultArg())
                d.defaultArgs.push_back(Elica::Parsing::Expr::make(
                    Elica::Parsing::Expr::INT_LIT, "0", Elica::Core::Position{}));
            else
                d.defaultArgs.push_back(nullptr);
        }
        if (const auto *md = dyn_cast<CXXMethodDecl>(fd)) {
            if (md->isStatic()) d.modifiers.push_back("static");
            if (md->isConst()) d.modifiers.push_back("const");
            if (md->isVirtual()) d.modifiers.push_back("virtual");
            if (md->isPureVirtual()) d.modifiers.push_back("abstract");
            if (md->size_overridden_methods() > 0) d.modifiers.push_back("override");
        }
        fillLocation(d.origin, d.pos, fd->getLocation());
    }

    DeclPtr makeFunction(const FunctionDecl *fd,
                         const std::vector<std::string> &tparams = {}) {
        if (!inMainFile(fd)) return nullptr;
        auto d = std::make_shared<ElyDecl>();
        fillFunction(fd, *d, tparams);
        d->body = nullptr; // native bodies are not re-analyzed by Elica
        return d;
    }

    DeclPtr makeField(const FieldDecl *fd) {
        if (!inMainFile(fd) || fd->getName().empty()) return nullptr;
        auto d = std::make_shared<ElyDecl>();
        d->kind = ElyDecl::VARIABLE;
        d->name = fd->getNameAsString();
        d->ret = makeTypeRef(fd->getType(), ctx_);
        if (d->ret.isConst) d->modifiers.push_back("const");
        fillLocation(d->origin, d->pos, fd->getLocation());
        return d;
    }

    DeclPtr makeStaticMemberVar(const VarDecl *vd) {
        if (!inMainFile(vd) || vd->isImplicit()) return nullptr;
        auto d = std::make_shared<ElyDecl>();
        d->kind = ElyDecl::VARIABLE;
        d->name = vd->getNameAsString();
        d->ret = makeTypeRef(vd->getType(), ctx_);
        if (d->ret.isConst) d->modifiers.push_back("const");
        if (vd->isStaticDataMember()) d->modifiers.push_back("static");
        fillLocation(d->origin, d->pos, vd->getLocation());
        return d;
    }

    DeclPtr makeTypedef(const TypedefNameDecl *td) {
        if (!inMainFile(td) || td->isImplicit()) return nullptr;
        auto d = std::make_shared<ElyDecl>();
        d->kind = ElyDecl::TYPEDEF;
        d->name = td->getNameAsString();
        d->aliasType = makeTypeRef(td->getUnderlyingType(), ctx_);
        fillLocation(d->origin, d->pos, td->getLocation());
        return d;
    }

    DeclPtr makeRecord(const RecordDecl *rd,
                       const std::vector<std::string> &tparams = {}) {
        if (!rd || rd->isImplicit() || rd->getName().empty() ||
            !rd->isCompleteDefinition() || !inMainFile(rd))
            return nullptr;
        auto d = std::make_shared<ElyDecl>();
        d->kind = rd->isStruct() ? ElyDecl::STRUCT : ElyDecl::CLASS;
        d->isStruct = rd->isStruct();
        d->name = rd->getNameAsString();
        d->templateParams = tparams;
        fillLocation(d->origin, d->pos, rd->getLocation());

        if (const auto *cxx = dyn_cast<CXXRecordDecl>(rd)) {
            for (const CXXBaseSpecifier &base : cxx->bases()) {
                std::string b = normalizeTypeString(base.getType().getAsString());
                if (!b.empty()) d->bases.push_back(b);
            }
            for (const Decl *child : cxx->decls()) {
                if (child->isImplicit()) continue;
                if (const auto *field = dyn_cast<FieldDecl>(child)) {
                    if (auto m = makeField(field)) d->members.push_back(std::move(m));
                } else if (const auto *method = dyn_cast<CXXMethodDecl>(child)) {
                    if (auto m = makeFunction(method)) d->members.push_back(std::move(m));
                } else if (const auto *var = dyn_cast<VarDecl>(child)) {
                    if (auto m = makeStaticMemberVar(var)) d->members.push_back(std::move(m));
                }
            }
        } else {
            for (const Decl *child : rd->decls()) {
                if (const auto *field = dyn_cast<FieldDecl>(child)) {
                    if (auto m = makeField(field)) d->members.push_back(std::move(m));
                }
            }
        }
        return d;
    }

    DeclPtr makeClassTemplate(const ClassTemplateDecl *ctd) {
        if (!ctd || !inMainFile(ctd)) return nullptr;
        return makeRecord(ctd->getTemplatedDecl(), templateParams(ctd->getTemplateParameters()));
    }

    DeclPtr makeFunctionTemplate(const FunctionTemplateDecl *ftd) {
        if (!ftd || !inMainFile(ftd)) return nullptr;
        return makeFunction(ftd->getTemplatedDecl(), templateParams(ftd->getTemplateParameters()));
    }

    void collectContext(DeclContext *dc, std::vector<DeclPtr> &out) {
        for (const Decl *child : dc->decls()) {
            if (!child || child->isImplicit()) continue;
            if (const auto *ns = dyn_cast<NamespaceDecl>(child)) {
                if (ns->isAnonymousNamespace()) {
                    collectContext(const_cast<NamespaceDecl *>(ns), out);
                    continue;
                }
                if (!inMainFile(ns)) continue;
                auto d = std::make_shared<ElyDecl>();
                d->kind = ElyDecl::NAMESPACE;
                d->name = ns->getNameAsString();
                fillLocation(d->origin, d->pos, ns->getLocation());
                collectContext(const_cast<NamespaceDecl *>(ns), d->nested);
                out.push_back(std::move(d));
            } else if (const auto *ls = dyn_cast<LinkageSpecDecl>(child)) {
                collectContext(const_cast<LinkageSpecDecl *>(ls), out);
            } else if (const auto *ctd = dyn_cast<ClassTemplateDecl>(child)) {
                if (auto d = makeClassTemplate(ctd)) out.push_back(std::move(d));
            } else if (const auto *rd = dyn_cast<CXXRecordDecl>(child)) {
                if (rd->getDescribedClassTemplate()) continue;
                if (auto d = makeRecord(rd)) out.push_back(std::move(d));
            } else if (const auto *rd = dyn_cast<RecordDecl>(child)) {
                if (auto d = makeRecord(rd)) out.push_back(std::move(d));
            } else if (const auto *ftd = dyn_cast<FunctionTemplateDecl>(child)) {
                if (auto d = makeFunctionTemplate(ftd)) out.push_back(std::move(d));
            } else if (const auto *fd = dyn_cast<FunctionDecl>(child)) {
                if (auto d = makeFunction(fd)) out.push_back(std::move(d));
            } else if (const auto *vd = dyn_cast<VarDecl>(child)) {
                if (inMainFile(vd)) {
                    auto d = std::make_shared<ElyDecl>();
                    d->kind = ElyDecl::VARIABLE;
                    d->name = vd->getNameAsString();
                    d->ret = makeTypeRef(vd->getType(), ctx_);
                    if (d->ret.isConst) d->modifiers.push_back("const");
                    if (vd->isStaticDataMember()) d->modifiers.push_back("static");
                    fillLocation(d->origin, d->pos, vd->getLocation());
                    out.push_back(std::move(d));
                }
            } else if (const auto *td = dyn_cast<TypedefNameDecl>(child)) {
                if (auto d = makeTypedef(td)) out.push_back(std::move(d));
            } else if (const auto *ed = dyn_cast<EnumDecl>(child)) {
                // Elica has no native enum kind yet; expose it as an integer
                // typedef so its name remains usable in signatures.
                if (ed->isCompleteDefinition() && inMainFile(ed) &&
                    !ed->getName().empty()) {
                    auto d = std::make_shared<ElyDecl>();
                    d->kind = ElyDecl::TYPEDEF;
                    d->name = ed->getNameAsString();
                    d->aliasType.words.push_back("int");
                    fillLocation(d->origin, d->pos, ed->getLocation());
                    out.push_back(std::move(d));
                }
            }
        }
    }
};

} // namespace

ClangNativeResult parseNativeSourceDirect(
    const std::string &source,
    const std::string &displayName,
    const std::string &virtualFileName,
    bool isC,
    const ClangNativeOptions &options);

ClangNativeResult parseNativeFileDirect(
    const std::filesystem::path &file,
    const std::string &displayName,
    const ClangNativeOptions &options) {
    ClangNativeResult result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec) || ec) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, file, 0,
            "native file not found: " + file.string()));
        return result;
    }

    std::ifstream in(file, std::ios::binary);
    if (!in) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, file, 0,
            "cannot read native file: " + file.string()));
        return result;
    }
    std::string code((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

    return parseNativeSourceDirect(
        code, displayName, file.generic_string(),
        file.extension() == ".c", options);
}

ClangNativeResult parseNativeSourceDirect(
    const std::string &code,
    const std::string &displayName,
    const std::string &virtualFileName,
    bool isC,
    const ClangNativeOptions &options) {
    ClangNativeResult result;
    std::vector<std::string> args;
    args.push_back("-fsyntax-only");
    args.push_back("-fno-color-diagnostics");
    args.push_back("-fno-caret-diagnostics");
    args.push_back("-Wno-everything");
    args.push_back("-ferror-limit=20");
    if (!options.target.empty()) {
        args.push_back("-target");
        args.push_back(options.target);
    }
    if (options.noStdInc) args.push_back("-nostdinc");
    if (options.noStdIncXX) args.push_back("-nostdinc++");
    args.push_back(isC ? "-x" : "-x");
    args.push_back(isC ? "c" : "c++");
    args.push_back(isC ? ("-std=" + options.cStandard)
                       : ("-std=" + options.cppStandard));

    std::filesystem::path resource = options.resourceDir;
    if (resource.empty())
        resource = Elica::Core::getCompilerRoot() / "runtime" / "SSDK" /
                   "resource" / "clang" / "22";
    if (!resource.empty())
        args.push_back("-resource-dir=" + resource.generic_string());

    std::filesystem::path virtualPath(virtualFileName);
    if (!virtualPath.parent_path().empty()) {
        args.push_back("-I");
        args.push_back(virtualPath.parent_path().generic_string());
    }
    for (const auto &inc : options.includeDirs) {
        if (inc.empty()) continue;
        args.push_back("-I");
        args.push_back(inc.generic_string());
    }
    for (const auto &inc : options.systemIncludeDirs) {
        if (inc.empty()) continue;
        args.push_back("-isystem");
        args.push_back(inc.generic_string());
    }

    std::unique_ptr<ASTUnit> ast;
    {
        CollectingDiagConsumer consumer(result.diagnostics, displayName);
        ast = tooling::buildASTFromCodeWithArgs(
            code, args, virtualFileName, "elica-native",
            std::make_shared<PCHContainerOperations>(),
            tooling::getClangStripDependencyFileAdjuster(),
            {}, &consumer);
    }
    if (!ast) {
        bool hasError = false;
        for (const auto &d : result.diagnostics)
            if (d.level == Elica::Core::Diagnostic::ERROR) hasError = true;
        if (!hasError) {
            result.diagnostics.push_back(Elica::Core::Diagnostic(
                Elica::Core::Diagnostic::ERROR, displayName, 0,
                "Clang failed to build AST for native source"));
        }
        return result;
    }

    auto program = std::make_shared<Program>();
    program->fileName = displayName;
    AstExtractor extractor(ast->getASTContext(), *program, displayName);
    extractor.run();
    result.programs.push_back(std::move(program));
    return result;
}

ClangCompileResult compileCppDirect(
    const std::filesystem::path &source,
    const std::filesystem::path &objectFile,
    const ClangCompileOptions &options) {
    ClangCompileResult result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec) || ec) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, source, 0,
            "source file not found: " + source.string()));
        return result;
    }
    static bool targetsInitialized = false;
    if (!targetsInitialized) {
        llvm::InitializeAllTargetInfos();
        llvm::InitializeAllTargets();
        llvm::InitializeAllTargetMCs();
        llvm::InitializeAllAsmParsers();
        llvm::InitializeAllAsmPrinters();
        targetsInitialized = true;
    }

    std::vector<std::string> args;
    args.push_back("-std=" + options.cppStandard);
    args.push_back("-target");
    args.push_back(options.target.empty() ? "x86_64-w64-windows-gnu" : options.target);
    args.push_back("-c");
    if (!options.optimization.empty()) args.push_back(options.optimization);
    if (options.ndebug) args.push_back("-DNDEBUG");
    if (options.noDebugInfo) args.push_back("-g0");
    if (options.noUnwindTables) {
        args.push_back("-fno-asynchronous-unwind-tables");
        args.push_back("-fno-unwind-tables");
    }
    if (options.noExceptions) {
        args.push_back("-fno-exceptions");
        args.push_back("-DESL_NO_EXCEPTIONS=1");
    }
    if (options.largeCodeModel) args.push_back("-mcmodel=large");
    if (options.pic) args.push_back("-fPIC");
    if (options.libraryEntry) args.push_back("-Dmain=ely_lib_entry");
    if (options.noStdInc) args.push_back("-nostdinc");
    if (options.noStdIncXX) args.push_back("-nostdinc++");
    // Ely has no access control; preserve C++ access modifiers for interop
    // visibility while letting generated TypeInfo/member code reach fields.
    args.push_back("-fno-access-control");
    args.push_back("-fno-color-diagnostics");
    args.push_back("-fno-caret-diagnostics");
    args.push_back("-Wno-everything");
    args.push_back("-ferror-limit=20");
    std::filesystem::path resource = options.resourceDir;
    if (resource.empty())
        resource = Elica::Core::getCompilerRoot() / "runtime" / "SSDK" /
                   "resource" / "clang" / "22";
    if (!resource.empty()) {
        args.push_back("-resource-dir=" + resource.generic_string());
        if (!options.noStdInc) {
            args.push_back("-isystem");
            args.push_back((resource / "include").generic_string());
        }
    }
    const std::filesystem::path srcDir = source.parent_path();
    if (!srcDir.empty()) {
        args.push_back("-I");
        args.push_back(srcDir.generic_string());
    }
    for (const auto &inc : options.includeDirs) {
        if (inc.empty()) continue;
        args.push_back("-I");
        args.push_back(inc.generic_string());
    }
    for (const auto &inc : options.systemIncludeDirs) {
        if (inc.empty()) continue;
        const std::string g = inc.generic_string();
        // GCC-16 intrinsic headers conflict with Clang's builtin_ia32_*
        // declarations.  Clang's own resource include supplies builtins.
        if (g.find("/lib/gcc/") != std::string::npos) continue;
        args.push_back("-isystem");
        args.push_back(g);
    }

    const std::string src = source.generic_string();
    tooling::FixedCompilationDatabase db(".", args);
    tooling::ClangTool tool(db, {src});
    CollectingDiagConsumer consumer(result.diagnostics, src);
    tool.setDiagnosticConsumer(&consumer);
    int rc = tool.run(tooling::newFrontendActionFactory<EmitObjAction>().get());

    std::filesystem::path produced = source;
    produced.replace_extension(".o");
    if (rc == 0 && std::filesystem::is_regular_file(produced, ec) && !ec) {
        if (!objectFile.empty() && produced != objectFile) {
            std::filesystem::create_directories(objectFile.parent_path(), ec);
            std::filesystem::copy_file(produced, objectFile,
                std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                result.diagnostics.push_back(Elica::Core::Diagnostic(
                    Elica::Core::Diagnostic::ERROR, objectFile, 0,
                    "cannot write object file: " + ec.message()));
                return result;
            }
            std::filesystem::remove(produced, ec);
            result.objectFile = objectFile;
        } else {
            result.objectFile = produced;
        }
        result.ok = true;
    } else if (result.diagnostics.empty()) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, source, 0,
            "Clang failed to compile C++ source (rc=" + std::to_string(rc) + ")"));
    }
    return result;
}

namespace {

using json = nlohmann::json;

json typeRefToJson(const TypeRef &t) {
    return json{{"words", t.words}, {"pointerDepth", t.pointerDepth},
                {"isReference", t.isReference}, {"isConst", t.isConst},
                {"isElyFunc", t.isElyFunc}};
}

TypeRef typeRefFromJson(const json &j) {
    TypeRef t;
    if (j.contains("words"))
        for (const auto &w : j["words"]) t.words.push_back(w.get<std::string>());
    t.pointerDepth = j.value("pointerDepth", 0);
    t.isReference = j.value("isReference", false);
    t.isConst = j.value("isConst", false);
    t.isElyFunc = j.value("isElyFunc", false);
    return t;
}

json declToJson(const ElyDecl &d) {
    json j;
    j["kind"] = static_cast<int>(d.kind);
    j["name"] = d.name;
    j["origin"] = {{"file", d.origin.file}, {"line", d.origin.line}, {"col", d.origin.col}};
    j["pos"] = {{"line", d.pos.line}, {"column", d.pos.column}};
    j["ret"] = typeRefToJson(d.ret);
    j["aliasType"] = typeRefToJson(d.aliasType);
    j["modifiers"] = d.modifiers;
    j["isCtor"] = d.isCtor;
    j["isDtor"] = d.isDtor;
    j["isOperator"] = d.isOperator;
    j["operatorString"] = d.operatorString;
    j["isStruct"] = d.isStruct;
    j["isOverride"] = d.isOverride;
    j["isElyFuncStyle"] = d.isElyFuncStyle;
    j["bases"] = d.bases;
    j["templateParams"] = d.templateParams;
    j["nativeLang"] = d.nativeLang;
    j["nativeCode"] = d.nativeCode;
    json params = json::array();
    for (const auto &p : d.params)
        params.push_back(json::array({typeRefToJson(p.first), p.second}));
    j["params"] = std::move(params);
    json defaults = json::array();
    for (const auto &a : d.defaultArgs) defaults.push_back(a != nullptr);
    j["defaultArgs"] = std::move(defaults);
    json members = json::array();
    for (const auto &m : d.members) if (m) members.push_back(declToJson(*m));
    j["members"] = std::move(members);
    json nested = json::array();
    for (const auto &m : d.nested) if (m) nested.push_back(declToJson(*m));
    j["nested"] = std::move(nested);
    return j;
}

DeclPtr declFromJson(const json &j) {
    auto d = std::make_shared<ElyDecl>();
    d->kind = static_cast<ElyDecl::Kind>(j.value("kind", 0));
    d->name = j.value("name", std::string());
    if (j.contains("origin")) {
        d->origin.file = j["origin"].value("file", std::string());
        d->origin.line = j["origin"].value("line", 0u);
        d->origin.col = j["origin"].value("col", 0u);
    }
    if (j.contains("pos")) {
        d->pos.line = j["pos"].value("line", 0u);
        d->pos.column = j["pos"].value("column", 0u);
    }
    d->ret = typeRefFromJson(j.value("ret", json::object()));
    d->aliasType = typeRefFromJson(j.value("aliasType", json::object()));
    if (j.contains("modifiers")) d->modifiers = j["modifiers"].get<std::vector<std::string>>();
    d->isCtor = j.value("isCtor", false);
    d->isDtor = j.value("isDtor", false);
    d->isOperator = j.value("isOperator", false);
    d->operatorString = j.value("operatorString", std::string());
    d->isStruct = j.value("isStruct", false);
    d->isOverride = j.value("isOverride", false);
    d->isElyFuncStyle = j.value("isElyFuncStyle", false);
    if (j.contains("bases")) d->bases = j["bases"].get<std::vector<std::string>>();
    if (j.contains("templateParams"))
        d->templateParams = j["templateParams"].get<std::vector<std::string>>();
    d->nativeLang = j.value("nativeLang", std::string());
    d->nativeCode = j.value("nativeCode", std::string());
    if (j.contains("params")) {
        for (const auto &p : j["params"])
            d->params.emplace_back(typeRefFromJson(p.at(0)), p.at(1).get<std::string>());
    }
    if (j.contains("defaultArgs")) {
        for (const auto &a : j["defaultArgs"]) {
            if (a.get<bool>())
                d->defaultArgs.push_back(Elica::Parsing::Expr::make(
                    Elica::Parsing::Expr::INT_LIT, "0", Elica::Core::Position{}));
            else
                d->defaultArgs.push_back(nullptr);
        }
    }
    if (j.contains("members"))
        for (const auto &m : j["members"]) d->members.push_back(declFromJson(m));
    if (j.contains("nested"))
        for (const auto &m : j["nested"]) d->nested.push_back(declFromJson(m));
    return d;
}

json programToJson(const Program &p) {
    json decls = json::array();
    for (const auto &d : p.decls) if (d) decls.push_back(declToJson(*d));
    return json{{"fileName", p.fileName}, {"decls", std::move(decls)}};
}

std::shared_ptr<Program> programFromJson(const json &j) {
    auto p = std::make_shared<Program>();
    p->fileName = j.value("fileName", std::string());
    if (j.contains("decls"))
        for (const auto &d : j["decls"]) p->decls.push_back(declFromJson(d));
    return p;
}

json diagnosticsToJson(const std::vector<Elica::Core::Diagnostic> &ds) {
    json arr = json::array();
    for (const auto &d : ds) {
        arr.push_back(json{{"level", static_cast<int>(d.level)},
                           {"path", d.path.string()},
                           {"line", d.position.line},
                           {"column", d.position.column},
                           {"message", d.message}});
    }
    return arr;
}

std::vector<Elica::Core::Diagnostic> diagnosticsFromJson(const json &arr) {
    std::vector<Elica::Core::Diagnostic> out;
    if (!arr.is_array()) return out;
    for (const auto &j : arr) {
        Elica::Core::Diagnostic d(
            static_cast<Elica::Core::Diagnostic::Level>(j.value("level", 2)),
            j.value("path", std::string()), j.value("line", 0u),
            j.value("message", std::string()), j.value("column", 1u));
        out.push_back(std::move(d));
    }
    return out;
}

json optionsToJson(const ClangNativeOptions &o) {
    json j;
    j["cppStandard"] = o.cppStandard;
    j["cStandard"] = o.cStandard;
    j["target"] = o.target;
    j["resourceDir"] = o.resourceDir.generic_string();
    j["workDir"] = o.workDir.generic_string();
    json inc = json::array(), sys = json::array();
    for (const auto &p : o.includeDirs) inc.push_back(p.generic_string());
    for (const auto &p : o.systemIncludeDirs) sys.push_back(p.generic_string());
    j["includeDirs"] = std::move(inc);
    j["systemIncludeDirs"] = std::move(sys);
    j["noStdInc"] = o.noStdInc;
    j["noStdIncXX"] = o.noStdIncXX;
    return j;
}

ClangNativeOptions optionsFromJson(const json &j) {
    ClangNativeOptions o;
    o.cppStandard = j.value("cppStandard", std::string("c++20"));
    o.cStandard = j.value("cStandard", std::string("c17"));
    o.target = j.value("target", std::string());
    o.resourceDir = j.value("resourceDir", std::string());
    o.workDir = j.value("workDir", std::string());
    if (j.contains("includeDirs"))
        for (const auto &p : j["includeDirs"]) o.includeDirs.push_back(p.get<std::string>());
    if (j.contains("systemIncludeDirs"))
        for (const auto &p : j["systemIncludeDirs"])
            o.systemIncludeDirs.push_back(p.get<std::string>());
    o.noStdInc = j.value("noStdInc", false);
    o.noStdIncXX = j.value("noStdIncXX", false);
    return o;
}

json compileOptionsToJson(const ClangCompileOptions &o) {
    json j;
    j["cppStandard"] = o.cppStandard;
    j["target"] = o.target;
    j["resourceDir"] = o.resourceDir.generic_string();
    j["workDir"] = o.workDir.generic_string();
    json inc = json::array(), sys = json::array();
    for (const auto &p : o.includeDirs) inc.push_back(p.generic_string());
    for (const auto &p : o.systemIncludeDirs) sys.push_back(p.generic_string());
    j["includeDirs"] = std::move(inc);
    j["systemIncludeDirs"] = std::move(sys);
    j["noStdInc"] = o.noStdInc;
    j["noStdIncXX"] = o.noStdIncXX;
    j["optimization"] = o.optimization;
    j["ndebug"] = o.ndebug;
    j["noDebugInfo"] = o.noDebugInfo;
    j["noUnwindTables"] = o.noUnwindTables;
    j["noExceptions"] = o.noExceptions;
    j["largeCodeModel"] = o.largeCodeModel;
    j["pic"] = o.pic;
    j["libraryEntry"] = o.libraryEntry;
    return j;
}

ClangCompileOptions compileOptionsFromJson(const json &j) {
    ClangCompileOptions o;
    o.cppStandard = j.value("cppStandard", std::string("c++20"));
    o.target = j.value("target", std::string("x86_64-w64-windows-gnu"));
    o.resourceDir = j.value("resourceDir", std::string());
    o.workDir = j.value("workDir", std::string());
    if (j.contains("includeDirs"))
        for (const auto &p : j["includeDirs"]) o.includeDirs.push_back(p.get<std::string>());
    if (j.contains("systemIncludeDirs"))
        for (const auto &p : j["systemIncludeDirs"])
            o.systemIncludeDirs.push_back(p.get<std::string>());
    o.noStdInc = j.value("noStdInc", false);
    o.noStdIncXX = j.value("noStdIncXX", false);
    o.optimization = j.value("optimization", std::string("-O0"));
    o.ndebug = j.value("ndebug", false);
    o.noDebugInfo = j.value("noDebugInfo", false);
    o.noUnwindTables = j.value("noUnwindTables", false);
    o.noExceptions = j.value("noExceptions", false);
    o.largeCodeModel = j.value("largeCodeModel", false);
    o.pic = j.value("pic", false);
    o.libraryEntry = j.value("libraryEntry", false);
    return o;
}

bool spawnCompileWorker(const json &request, json &response,
                        const std::string &displayName, std::string &failure) {
    namespace fs = std::filesystem;
    static std::atomic<unsigned long long> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path tmp = request.value("options", json::object()).value("workDir", std::string());
    if (tmp.empty()) tmp = fs::temp_directory_path();
    std::error_code dirEc;
    if (!fs::exists(tmp, dirEc)) fs::create_directories(tmp, dirEc);
    if (dirEc || !fs::is_directory(tmp, dirEc)) {
        failure = "cannot create Clang worker directory: " + tmp.string();
        return false;
    }
    const fs::path req = tmp / ("elica_clang_req_" + std::to_string(stamp) + "_" +
                                std::to_string(seq.fetch_add(1)) + ".json");
    const fs::path resp = tmp / ("elica_clang_resp_" + std::to_string(stamp) + "_" +
                                 std::to_string(seq.fetch_add(1)) + ".json");
    {
        std::ofstream f(req, std::ios::binary);
        if (!f) {
            failure = "cannot create Clang worker request file";
            return false;
        }
        f << request.dump();
    }
    const fs::path exe = Elica::Core::getExecutablePath();
    int exitCode = -1;
    bool timedOut = false;
#ifdef _WIN32
    std::wstring wExe = exe.wstring(), wReq = req.wstring(), wResp = resp.wstring();
    std::wstring cmd = L"\"" + wExe + L"\" --clang-worker \"" + wReq + L"\" \"" + wResp + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    si.hStdOutput = hNul;
    si.hStdError = hNul;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(wExe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (ok) {
        const DWORD wait = WaitForSingleObject(pi.hProcess, 120000);
        if (wait == WAIT_TIMEOUT) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 1);
        }
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        exitCode = static_cast<int>(code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
#else
    const std::string cmd = "\"" + exe.string() + "\" --clang-worker \"" +
                            req.string() + "\" \"" + resp.string() + "\"";
    exitCode = std::system(cmd.c_str());
#endif
    std::error_code ec;
    bool failed = timedOut || exitCode != 0 || !fs::is_regular_file(resp, ec);
    if (!failed) {
        std::ifstream f(resp, std::ios::binary);
        try { f >> response; } catch (...) { failed = true; }
    }
    if (failed && failure.empty())
        failure = timedOut ? "Clang worker timed out (120s)"
                           : ("Clang worker failed (exit code " + std::to_string(exitCode) + ")");
    fs::remove(req, ec);
    fs::remove(resp, ec);
    return !failed;
}

bool spawnWorker(const json &request, ClangNativeResult &out, const std::string &displayName) {
    namespace fs = std::filesystem;
    static std::atomic<unsigned long long> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path tmp(request.value("options", json::object()).value("workDir", std::string()));
    if (tmp.empty()) tmp = fs::temp_directory_path();
    std::error_code dirEc;
    if (!fs::exists(tmp, dirEc)) fs::create_directories(tmp, dirEc);
    if (dirEc || !fs::is_directory(tmp, dirEc)) {
        out.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, displayName, 0,
            "cannot create Clang worker directory: " + tmp.string()));
        return false;
    }
    const fs::path req = tmp / ("elica_clang_req_" + std::to_string(stamp) + "_" +
                                std::to_string(seq.fetch_add(1)) + ".json");
    const fs::path resp = tmp / ("elica_clang_resp_" + std::to_string(stamp) + "_" +
                                 std::to_string(seq.fetch_add(1)) + ".json");
    {
        std::ofstream f(req, std::ios::binary);
        if (!f) {
            out.diagnostics.push_back(Elica::Core::Diagnostic(
                Elica::Core::Diagnostic::ERROR, displayName, 0,
                "cannot create Clang worker request file"));
            return false;
        }
        f << request.dump();
    }
    const fs::path exe = Elica::Core::getExecutablePath();
    int exitCode = -1;
    bool timedOut = false;
#ifdef _WIN32
    std::wstring wExe = exe.wstring();
    std::wstring wReq = req.wstring();
    std::wstring wResp = resp.wstring();
    std::wstring cmd = L"\"" + wExe + L"\" --clang-worker \"" + wReq + L"\" \"" + wResp + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    si.hStdOutput = hNul;
    si.hStdError = hNul;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(wExe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (ok) {
        const DWORD wait = WaitForSingleObject(pi.hProcess, 120000);
        if (wait == WAIT_TIMEOUT) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 1);
        }
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        exitCode = static_cast<int>(code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
#else
    const std::string cmd = "\"" + exe.string() + "\" --clang-worker \"" +
                            req.string() + "\" \"" + resp.string() + "\"";
    const int rc = std::system(cmd.c_str());
    exitCode = rc;
#endif
    std::error_code ec;
    bool failed = timedOut || exitCode != 0 || !fs::is_regular_file(resp, ec);
    if (!failed) {
        std::ifstream f(resp, std::ios::binary);
        json response;
        f >> response;
        if (response.contains("programs")) {
            for (const auto &pj : response["programs"])
                out.programs.push_back(programFromJson(pj));
        }
        if (response.contains("diagnostics"))
            out.diagnostics = diagnosticsFromJson(response["diagnostics"]);
    }
    if (failed) {
        std::string msg = timedOut
            ? "Clang worker timed out (120s)"
            : ("Clang worker failed (exit code " + std::to_string(exitCode) + ")");
        out.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, displayName, 0, msg));
    }
    fs::remove(req, ec);
    fs::remove(resp, ec);
    return !failed;
}

} // namespace

ClangNativeResult parseNativeFileWithClang(
    const std::filesystem::path &file,
    const std::string &displayName,
    const ClangNativeOptions &options) {
    ClangNativeResult result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec) || ec) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, file, 0,
            "native file not found: " + file.string()));
        return result;
    }
    json req{
        {"kind", "file"},
        {"file", file.generic_string()},
        {"displayName", displayName},
        {"options", optionsToJson(options)}
    };
    spawnWorker(req, result, displayName);
    return result;
}

ClangNativeResult parseNativeSourceWithClang(
    const std::string &source,
    const std::string &displayName,
    const std::string &virtualFileName,
    bool isC,
    const ClangNativeOptions &options) {
    ClangNativeResult result;
    json req{
        {"kind", "source"},
        {"source", source},
        {"displayName", displayName},
        {"virtualFileName", virtualFileName},
        {"isC", isC},
        {"options", optionsToJson(options)}
    };
    spawnWorker(req, result, displayName);
    return result;
}

int runClangWorker(const std::string &requestPath, const std::string &responsePath) {
    json response;
    try {
        std::ifstream in(requestPath, std::ios::binary);
        json req;
        in >> req;
        const std::string kind = req.value("kind", std::string());
        if (kind == "compile") {
            const ClangCompileOptions copts =
                compileOptionsFromJson(req.value("options", json::object()));
            auto cr = compileCppDirect(req.value("source", std::string()),
                                       req.value("object", std::string()), copts);
            // Keep diagnostics in the same channel as parsed Ely errors.
            response["ok"] = cr.ok;
            response["object"] = cr.objectFile.generic_string();
            response["diagnostics"] = diagnosticsToJson(cr.diagnostics);
        } else {
            const ClangNativeOptions opts = optionsFromJson(req.value("options", json::object()));
            const std::string displayName = req.value("displayName", std::string());
            ClangNativeResult result;
            if (kind == "file") {
                result = parseNativeFileDirect(req.value("file", std::string()), displayName, opts);
            } else {
                result = parseNativeSourceDirect(
                    req.value("source", std::string()), displayName,
                    req.value("virtualFileName", displayName),
                    req.value("isC", false), opts);
            }
            json programs = json::array();
            for (const auto &p : result.programs) if (p) programs.push_back(programToJson(*p));
            response["programs"] = std::move(programs);
            response["diagnostics"] = diagnosticsToJson(result.diagnostics);
        }
    } catch (const std::exception &e) {
        response["ok"] = false;
        response["programs"] = json::array();
        response["diagnostics"] = json::array({
            {{"level", 2}, {"path", requestPath}, {"line", 0}, {"column", 1},
             {"message", std::string("Clang worker exception: ") + e.what()}}
        });
    }
    std::ofstream out(responsePath, std::ios::binary);
    out << response.dump();
    return 0;
}

ClangCompileResult compileCppFileWithClang(
    const std::filesystem::path &source,
    const std::filesystem::path &objectFile,
    const ClangCompileOptions &options) {
    ClangCompileResult result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec) || ec) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, source, 0,
            "source file not found: " + source.string()));
        return result;
    }
    const std::filesystem::path absSource = std::filesystem::absolute(source, ec);
    const std::filesystem::path absObject = std::filesystem::absolute(objectFile, ec);
    json request{
        {"kind", "compile"},
        {"source", absSource.generic_string()},
        {"object", absObject.generic_string()},
        {"options", compileOptionsToJson(options)}
    };
    json response;
    std::string failure;
    if (!spawnCompileWorker(request, response, source.string(), failure)) {
        result.diagnostics.push_back(Elica::Core::Diagnostic(
            Elica::Core::Diagnostic::ERROR, source, 0, failure));
        return result;
    }
    result.ok = response.value("ok", false);
    result.objectFile = response.value("object", absObject.generic_string());
    if (response.contains("diagnostics"))
        result.diagnostics = diagnosticsFromJson(response["diagnostics"]);
    return result;
}

LldLinkResult linkWithLld(const LldLinkOptions &options) {
    LldLinkResult result;
    result.output = options.output;
#ifdef ELICA_WITH_LLD
    std::vector<std::string> args;
    args.push_back("ld.lld");
    if (options.elf) {
        if (!options.emulation.empty()) {
            args.push_back("-m");
            args.push_back(options.emulation);
        }
    } else {
        args.push_back("-m");
        args.push_back(options.emulation.empty() ? "i386pep" : options.emulation);
        args.push_back("-Bdynamic");
    }
    args.push_back("-o");
    args.push_back(options.output.generic_string());
    for (const auto &p : options.preObjects)
        if (!p.empty()) args.push_back(p.generic_string());
    for (const auto &p : options.objects)
        if (!p.empty()) args.push_back(p.generic_string());
    for (const auto &d : options.libraryDirs) {
        if (d.empty()) continue;
        args.push_back("-L");
        args.push_back(d.generic_string());
    }
    for (const auto &l : options.libraries)
        if (!l.empty()) args.push_back("-l" + l);
    for (const auto &p : options.postObjects)
        if (!p.empty()) args.push_back(p.generic_string());
    for (const auto &a : options.extraArgs)
        args.push_back(a);

    std::vector<const char *> argv;
    argv.reserve(args.size());
    for (const auto &a : args) argv.push_back(a.c_str());
    std::string outText, errText;
    {
        llvm::raw_string_ostream outOS(outText), errOS(errText);
        const auto argRef = llvm::ArrayRef<const char *>(argv.data(), argv.size());
        const bool ok = options.elf
            ? lld::elf::link(argRef, outOS, errOS, false, false)
            : lld::mingw::link(argRef, outOS, errOS, false, false);
        outOS.flush();
        errOS.flush();
        lld::CommonLinkerContext::destroy();
        std::error_code ec;
        result.ok = ok && std::filesystem::is_regular_file(options.output, ec);
        if (!result.ok) {
            std::string msg = errText.empty() ? outText : errText;
            if (msg.empty()) msg = "LLD link failed";
            result.diagnostics.push_back(Elica::Core::Diagnostic(
                Elica::Core::Diagnostic::ERROR, options.output, 0, msg));
        }
    }
#else
    result.diagnostics.push_back(Elica::Core::Diagnostic(
        Elica::Core::Diagnostic::ERROR, options.output, 0,
        "Elica was built without LLD support (ELICA_WITH_LLD)"));
#endif
    return result;
}

LldLinkResult linkCoffWithLld(const LldLinkOptions &options) {
    LldLinkOptions o = options;
    o.elf = false;
    return linkWithLld(o);
}

#else
ClangNativeResult parseNativeFileWithClang(
    const std::filesystem::path &file,
    const std::string &displayName,
    const ClangNativeOptions &options) {
    (void)options;
    ClangNativeResult result;
    result.diagnostics.push_back(Elica::Core::Diagnostic(
        Elica::Core::Diagnostic::ERROR, file, 0,
        "Elica was built without Clang frontend support (ELICA_WITH_CLANG)"));
    return result;
}

ClangNativeResult parseNativeSourceWithClang(
    const std::string &source,
    const std::string &displayName,
    const std::string &virtualFileName,
    bool isC,
    const ClangNativeOptions &options) {
    (void)source;
    (void)virtualFileName;
    (void)isC;
    (void)options;
    ClangNativeResult result;
    result.diagnostics.push_back(Elica::Core::Diagnostic(
        Elica::Core::Diagnostic::ERROR, displayName, 0,
        "Elica was built without Clang frontend support (ELICA_WITH_CLANG)"));
    return result;
}

ClangCompileResult compileCppFileWithClang(
    const std::filesystem::path &source,
    const std::filesystem::path &objectFile,
    const ClangCompileOptions &options) {
    (void)objectFile;
    (void)options;
    ClangCompileResult result;
    result.diagnostics.push_back(Elica::Core::Diagnostic(
        Elica::Core::Diagnostic::ERROR, source, 0,
        "Elica was built without Clang frontend support (ELICA_WITH_CLANG)"));
    return result;
}

LldLinkResult linkWithLld(const LldLinkOptions &options) {
    LldLinkResult result;
    result.output = options.output;
    result.diagnostics.push_back(Elica::Core::Diagnostic(
        Elica::Core::Diagnostic::ERROR, options.output, 0,
        "Elica was built without LLD support (ELICA_WITH_LLD)"));
    return result;
}

LldLinkResult linkCoffWithLld(const LldLinkOptions &options) {
    return linkWithLld(options);
}
#endif

} // namespace Elica::Features
