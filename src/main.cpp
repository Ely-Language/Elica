// Elica!

#include <iostream>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <vector>
#include <iomanip>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <set>
#include <thread>
#include <atomic>
#ifdef _WIN32
#include <process.h>
#endif

// Elica
#include "core/utils.h"
#include "core/collector.h"

#include "lexer/lexer.h"
#include "lexer/token.h"

#include "features/preprocessor.h"
#include "features/macro.h"
#include "features/jumper.h"
#include "features/toolchain.h"
#include "features/clang_frontend.h"
#include "features/jit_runner.h"
#include "parser/ast_maker.h"
#include "parser/grammars.h"
#include "semantic/analyzer.h"
#include "ir/ast_ir.h"
#include "codegen/cpp_codegen.h"
#include "nlohmann/json.hpp"

#ifdef ELICA_WITH_CLANG
#include "llvm/Object/ArchiveWriter.h"
#include "llvm/Support/Error.h"
#endif

#ifdef _WIN32
#include <windows.h>
#undef ERROR
#undef WARN
#endif

using namespace std;

namespace fs = std::filesystem;

// DEBUG MODE
#define ALL_DEBUG

#ifdef ALL_DEBUG
#define DEBUG
#define PREPOC_DEBUG
#define LEX_DEBUG
#define PARSE_DEBUG
#define SEMA_DEBUG
#endif


#define VERSION "27.1 devstream"
#define BUILD "3"

int help() {
    cout << "Elica compiler help:\n"
         << " - Create new project:\n"
         << "       elica project [root path] [project name] (-v/--version) [version of project]\n"
         << " - Activate project virtual environment:\n"
         << "       elica env [manager or project folder path]\n"
         << " - Fast JIT execution (host/Windows x64, in-process LLVM ORC JIT):\n"
         << "       elica run [manager or project folder path] [--target native]\n"
         << " - Test AOT build (-O0, output in <project>/bin):\n"
         << "       elica build [manager or project folder path] [--target <name>]\n"
         << " - Optimized release AOT build (-O3 -DNDEBUG, output in <project>/bin):\n"
         << "       elica release [manager or project folder path] [--target <name>]\n"
         << "   (compile is accepted as a release alias)\n"
         << " - Emit generated C++ (into <project>/_compilation):\n"
         << "       elica emit [manager or project folder path]\n"
         << " - Package an Ely module (module.json + module files) into bin/modules/<name>:\n"
         << "       elica module [manager or project folder path] [--target <name>]\n"
         << " - Build a native library (static by default; libType in manager.json):\n"
         << "       elica lib [manager or project folder path] [--target <name>]\n"
         << " - Get version:\n"
         << "       elica --version\n"
         << " - Check file for the errors:\n"
         << "       elica check [path to file] [--json]\n"
         << " - IDE API (JSON: errors, declarations, snippets):\n"
         << "       elica api [path to file]\n";
    return 0;
}

int project(string rootPath, string projectName, string version = "0.0.1") {
    bool success = Elica::Core::createProject(rootPath, projectName, version);
    return (success) ? 0 : 1;
}

int activateEnv(string &projectPath) {
    return 0;
}

int runProject(string &projectPath, const string &target = "");

int run(string &projectPath) {
    return runProject(projectPath);
}

int compileProject(string &projectPath, const string &target = "", bool release = false,
                   bool sharedLibrary = false);

int build(string &projectPath, const string &target = "") {
    return compileProject(projectPath, target);
}

static bool resolveBuildTarget(const Elica::Core::ProjectConfig &cfg,
                               const std::string &requested,
                               std::string &resolved,
                               std::string &error) {
    std::string target = requested.empty() ? cfg.target : requested;
    if (target.empty() || target == "native") {
        resolved = Elica::Core::getHostTargetName();
        return true;
    }
    if (cfg.targets.count(target) || target == Elica::Core::getHostTargetName()) {
        resolved = target;
        return true;
    }
    error = "unknown target '" + target +
            "' (not listed in manager targets and not 'native')";
    return false;
}

static bool loadProjectForStub(const string &projectPath,
                               Elica::Core::ProjectConfig &cfg) {
    auto project = new Elica::Core::Project(projectPath);
    if (!project->loadConfig()) {
        project->traceErrors();
        delete project;
        return false;
    }
    cfg = project->getConfig();
    delete project;
    return true;
}

int buildElyModule(const fs::path &root, string &projectPath);
int createElyModule(string &projectPath, const string &target) {
    (void)target;
    return buildElyModule(fs::path(projectPath), projectPath);
}

int createNativeLib(string &projectPath, const string &target) {
    return compileProject(projectPath, target, true, true);
}

static bool writeStaticLibrary(const fs::path &output,
                               const std::vector<fs::path> &objects,
                               bool windows, std::string &error) {
#ifdef ELICA_WITH_CLANG
    std::vector<llvm::NewArchiveMember> members;
    members.reserve(objects.size());
    for (const auto &object : objects) {
        auto member = llvm::NewArchiveMember::getFile(object.string(), true);
        if (!member) {
            error = llvm::toString(member.takeError());
            return false;
        }
        members.push_back(std::move(*member));
    }
    auto kind = windows ? llvm::object::Archive::K_COFF : llvm::object::Archive::K_GNU;
    if (auto err = llvm::writeArchive(output.string(), members,
                                      llvm::SymtabWritingMode::NormalSymtab,
                                      kind, true, false)) {
        error = llvm::toString(std::move(err));
        return false;
    }
    return true;
#else
    (void)output; (void)objects; (void)windows;
    error = "static library needs LLVM archive support";
    return false;
#endif
}

int version() {
    cout << VERSION << ", build " << BUILD << endl; 
    return 0;
}

int checkFile(string &pathToFile) {
    fs::path filePath = pathToFile;
    if (!fs::exists(pathToFile)) {
        Elica::Core::printDiagnostic(
            Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR, filePath, 0,
                                    "file not found"), cerr);
        return 1;
    } 

    vector<Elica::Core::Error> errorList = Elica::Core::checkFileForIDE(filePath);

    if (errorList.size() == 0) {
        cout << "[Ely][FILECHECK]: Success!";
    }

    for (size_t i = 0; i < errorList.size(); i++) {
        Elica::Core::printDiagnostic(errorList[i], cerr);
    }
    return errorList.empty() ? 0 : 1;
}

namespace {

std::string apiKind(const Elica::Parsing::Decl &d, bool inContainer) {
    using D = Elica::Parsing::Decl;
    switch (d.kind) {
        case D::FUNCTION:
            if (d.isCtor) return "constructor";
            if (d.isDtor) return "destructor";
            if (d.isOperator) return "operator";
            return inContainer ? "method" : "function";
        case D::VARIABLE: return inContainer ? "field" : "variable";
        case D::CLASS: return "class";
        case D::STRUCT: return "struct";
        case D::NAMESPACE: return "namespace";
        case D::TYPEDEF: return "typedef";
        case D::ENUM: return "enum";
        case D::USING: return "using";
        case D::TEMPLATE: return "template";
        case D::ALIAS: return "alias";
        case D::OPERATOR: return "operator";
        case D::INCLUDE: return "include";
        case D::EXTERN_BLOCK: return "extern";
        case D::NATIVE_BLOCK: return "native";
    }
    return "unknown";
}

std::string apiType(const Elica::Parsing::TypeRef &t) { return t.toString(); }

std::string apiSignature(const Elica::Parsing::Decl &d) {
    using D = Elica::Parsing::Decl;
    std::string s;
    for (const auto &m : d.modifiers) {
        if (!m.empty()) { if (!s.empty()) s += " "; s += m; }
    }
    if (!s.empty()) s += " ";
    if (d.kind == D::FUNCTION) {
        if (!d.ret.empty()) s += apiType(d.ret) + " ";
        if (d.isElyFuncStyle) s += "func ";
        s += d.name;
        if (!d.templateParams.empty()) {
            s += "<";
            for (size_t i = 0; i < d.templateParams.size(); ++i) {
                if (i) s += ", ";
                s += d.templateParams[i];
            }
            s += ">";
        }
        s += "(";
        for (size_t i = 0; i < d.params.size(); ++i) {
            if (i) s += ", ";
            const auto &p = d.params[i];
            if (d.variadic && i + 1 == d.params.size()) {
                if (!p.second.empty()) s += p.second + " ..." + apiType(p.first);
                else s += "..." + apiType(p.first);
            } else {
                if (!p.first.empty()) s += apiType(p.first) + " ";
                s += p.second;
            }
        }
        s += ")";
        return s;
    }
    if (d.kind == D::CLASS || d.kind == D::STRUCT) {
        s += (d.isStruct ? "struct " : "class ") + d.name;
        if (!d.templateParams.empty()) {
            s += "<";
            for (size_t i = 0; i < d.templateParams.size(); ++i) {
                if (i) s += ", ";
                s += d.templateParams[i];
            }
            s += ">";
        }
        for (size_t i = 0; i < d.bases.size(); ++i) {
            s += (i == 0 ? " : " : ", ");
            if (i < d.baseAccesses.size() && !d.baseAccesses[i].empty())
                s += d.baseAccesses[i] + " ";
            s += d.bases[i];
        }
        return s;
    }
    if (d.kind == D::VARIABLE) {
        if (!d.ret.empty()) s += apiType(d.ret) + " ";
        else if (!d.aliasType.empty()) s += apiType(d.aliasType) + " ";
        s += d.name;
        return s;
    }
    if (d.kind == D::NAMESPACE) return s + "namespace " + d.name;
    if (d.kind == D::TYPEDEF) return s + "typedef " + d.name;
    if (d.kind == D::ENUM) return s + "enum " + d.name;
    if (d.kind == D::USING) return s + "using " + d.name;
    if (d.kind == D::ALIAS) return s + "alias " + d.name;
    return s + d.name;
}

std::string apiSnippet(const Elica::Parsing::Decl &d, const std::string &sig) {
    using D = Elica::Parsing::Decl;
    if (d.kind == D::FUNCTION)
        return sig + " {\n\t$0\n}";
    if (d.kind == D::CLASS || d.kind == D::STRUCT || d.kind == D::ENUM)
        return sig + " {\n\t$0\n}";
    if (d.kind == D::VARIABLE)
        return sig + " = $0;";
    return sig + ";";
}

void apiCollect(const std::vector<std::shared_ptr<Elica::Parsing::Decl>> &decls,
                const std::string &file, const std::string &container,
                nlohmann::json &declarations, nlohmann::json &snippets) {
    for (const auto &dp : decls) {
        if (!dp) continue;
        const auto &d = *dp;
        const std::string sig = apiSignature(d);
        const std::string kind = apiKind(d, !container.empty());
        nlohmann::json item = {
            {"name", d.name}, {"kind", kind}, {"container", container},
            {"file", file}, {"line", d.pos.line}, {"column", d.pos.column},
            {"signature", sig}, {"snippet", apiSnippet(d, sig)},
            {"modifiers", d.modifiers}, {"templateParams", d.templateParams},
            {"variadic", d.variadic}
        };
        declarations.push_back(std::move(item));
        snippets.push_back({
            {"label", d.name}, {"kind", kind}, {"detail", sig},
            {"insertText", apiSnippet(d, sig)}
        });
        if (!d.members.empty())
            apiCollect(d.members, file, d.name, declarations, snippets);
        if (!d.nested.empty())
            apiCollect(d.nested, file, container.empty() ? d.name : container + "::" + d.name,
                       declarations, snippets);
    }
}

std::string apiLevel(Elica::Core::Diagnostic::Level level) {
    if (level == Elica::Core::Diagnostic::WARN) return "warning";
    if (level == Elica::Core::Diagnostic::INFO) return "info";
    return "error";
}

} // namespace

int ideApi(const std::string &pathToFile) {
    using namespace Elica;
    const fs::path filePath = pathToFile;
    nlohmann::json out;
    out["apiVersion"] = 1;
    out["file"] = filePath.generic_string();
    nlohmann::json errors = nlohmann::json::array();
    nlohmann::json declarations = nlohmann::json::array();
    nlohmann::json snippets = nlohmann::json::array();

    // Turn textual compiler diagnostics (`file:line:col: error: message`) into
    // structured API errors so editors can place squiggles precisely.
    auto addLocatedDiagnostics = [&](const std::string &text) -> bool {
        bool any = false;
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t p = 0;
            while ((p = line.find(':', p)) != std::string::npos) {
                size_t d1 = p + 1;
                while (d1 < line.size() && std::isdigit(static_cast<unsigned char>(line[d1]))) d1++;
                if (d1 == p + 1 || d1 >= line.size() || line[d1] != ':') { p++; continue; }
                size_t d2 = d1 + 1;
                while (d2 < line.size() && std::isdigit(static_cast<unsigned char>(line[d2]))) d2++;
                if (d2 == d1 + 1 || d2 >= line.size() || line[d2] != ':') { p++; continue; }
                int lineNo = 0, colNo = 0;
                try {
                    lineNo = std::stoi(line.substr(p + 1, d1 - p - 1));
                    colNo = std::stoi(line.substr(d1 + 1, d2 - d1 - 1));
                } catch (...) { p++; continue; }
                std::string file = line.substr(0, p);
                for (const char *prefix : {"parse failed: ", "preprocess failed: "}) {
                    const std::string pr(prefix);
                    if (file.rfind(pr, 0) == 0) file = file.substr(pr.size());
                }
                std::string rest = line.substr(d2 + 1);
                size_t start = rest.find_first_not_of(" \t");
                if (start == std::string::npos) { p++; continue; }
                rest = rest.substr(start);
                std::string level = "error";
                std::string msg = rest;
                size_t colon = rest.find(':');
                if (colon != std::string::npos) {
                    std::string word = rest.substr(0, colon);
                    std::transform(word.begin(), word.end(), word.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (word == "error" || word == "warning" || word == "note" || word == "info") {
                        level = word == "note" ? "info" : word;
                        size_t m = rest.find_first_not_of(" \t", colon + 1);
                        msg = m == std::string::npos ? "" : rest.substr(m);
                    }
                }
                if (msg.empty()) msg = line;
                errors.push_back({{"level", level}, {"file", file},
                                  {"line", lineNo}, {"column", colNo}, {"message", msg}});
                any = true;
                break;
            }
        }
        return any;
    };

    std::error_code ec;
    if (!fs::is_regular_file(filePath, ec)) {
        errors.push_back({{"level", "error"}, {"file", filePath.generic_string()},
                          {"line", 0}, {"column", 0}, {"message", "file not found"}});
    } else {
        const std::string ext = filePath.extension().string();
        const bool isEly = (ext == ".ely" || ext == ".elyc");
        fs::path file = filePath;
        std::string source;
        {
            std::ifstream in(file, std::ios::binary);
            std::ostringstream buf;
            buf << in.rdbuf();
            source = buf.str();
        }
        Lexer::LexerLanguage lang = isEly ? Lexer::LexerLanguage::ELY
                                          : (ext == ".c" ? Lexer::LexerLanguage::C
                                                         : Lexer::LexerLanguage::CPP);
        Lexer::Lexer lex(source, lang);
        lex.setSourceFile(file);
        auto tokens = lex.tokenize();
        for (const auto &d : lex.getDiagnostics())
            errors.push_back({{"level", apiLevel(d.level)}, {"file", d.path.generic_string()},
                              {"line", d.position.line}, {"column", d.position.column},
                              {"message", d.message}});
        if (isEly) {
            // Reuse the compiler's own preprocessor when the file belongs to a
            // project (searches upwards for manager.json).
            std::unique_ptr<Elica::Core::Project> owner;
            bool preprocessed = false;
            const fs::path absFile = fs::absolute(filePath, ec);
            for (fs::path p = absFile.parent_path(); !p.empty(); p = p.parent_path()) {
                if (fs::is_regular_file(p / "manager.json", ec)) {
                    try {
                        owner = std::make_unique<Elica::Core::Project>(p);
                        if (owner->loadConfig()) {
                            Elica::Features::Preprocess::Jumping::Jumper jumper(*owner);
                            std::ostringstream jumperOut;
                            auto *oldOut = std::cout.rdbuf(jumperOut.rdbuf());
                            auto *oldErr = std::cerr.rdbuf(jumperOut.rdbuf());
                            try {
                                jumper.jumpAll();
                            } catch (...) {
                                std::cout.rdbuf(oldOut);
                                std::cerr.rdbuf(oldErr);
                                throw;
                            }
                            std::cout.rdbuf(oldOut);
                            std::cerr.rdbuf(oldErr);
                            Elica::Features::Preprocess::Preprocessor prep(owner.get());
                            auto files = owner->getElySourceFiles();
                            if (std::find(files.begin(), files.end(), absFile) == files.end())
                                files.push_back(absFile);
                            prep.collectAll(files);
                            tokens = prep.preprocess(absFile, Lexer::LexerLanguage::ELY);
                            preprocessed = true;
                        }
                    } catch (const std::exception &e) {
                        if (!addLocatedDiagnostics(std::string("preprocess failed: ") + e.what())) {
                            errors.push_back({{"level", "error"}, {"file", filePath.generic_string()},
                                              {"line", 1}, {"column", 1},
                                              {"message", std::string("preprocess failed: ") + e.what()}});
                        }
                        preprocessed = true;
                        owner.reset();
                    }
                    break;
                }
                if (p.parent_path() == p) break;
            }
            if (!preprocessed) {
                // Standalone .ely/.elyc (or a module edited outside a loaded
                // manager): still strip/expand @, # and & macros from this file.
                try {
                    owner = std::make_unique<Elica::Core::Project>(absFile.parent_path());
                    Elica::Features::Preprocess::Preprocessor prep(owner.get());
                    prep.collectAll({absFile});
                    tokens = prep.preprocess(absFile, Lexer::LexerLanguage::ELY);
                } catch (const std::exception &e) {
                    if (!addLocatedDiagnostics(std::string("preprocess failed: ") + e.what())) {
                        errors.push_back({{"level", "error"}, {"file", filePath.generic_string()},
                                          {"line", 1}, {"column", 1},
                                          {"message", std::string("preprocess failed: ") + e.what()}});
                    }
                }
            }
            std::ostringstream parserErr;
            auto *oldCerr = std::cerr.rdbuf(parserErr.rdbuf());
            try {
                std::vector<std::string> blockLangs;
                auto clean = Parsing::collapseNativeBlocks(tokens, blockLangs);
                auto tree = Parsing::parseTokens(clean, Lexer::LexerLanguage::ELY,
                                                 filePath.generic_string());
                if (tree) {
                    auto prog = Parsing::buildProgram(*tree, clean, filePath.generic_string());
                    apiCollect(prog->decls, filePath.generic_string(), "",
                               declarations, snippets);
                } else {
                    const std::string parserText = parserErr.str();
                    if (!addLocatedDiagnostics(parserText) && errors.empty()) {
                        std::string msg = "parse failed";
                        if (!parserText.empty()) msg += ": " + parserText.substr(0, 300);
                        errors.push_back({{"level", "error"}, {"file", filePath.generic_string()},
                                          {"line", 1}, {"column", 1}, {"message", msg}});
                    }
                }
            } catch (const std::exception &e) {
                std::cerr.rdbuf(oldCerr);
                if (!addLocatedDiagnostics(std::string("parse failed: ") + e.what()) && errors.empty()) {
                    errors.push_back({{"level", "error"}, {"file", filePath.generic_string()},
                                      {"line", 1}, {"column", 1},
                                      {"message", std::string("parse failed: ") + e.what()}});
                }
            }
            std::cerr.rdbuf(oldCerr);
        }
    }
    out["ok"] = errors.empty();
    out["errors"] = errors;
    out["diagnostics"] = errors;
    out["declarations"] = declarations;
    out["snippets"] = snippets;
    cout << out.dump(2) << "\n";
    return errors.empty() ? 0 : 1;
}

struct CoutSilencer {
    std::ostringstream buf;
    std::streambuf *old = nullptr;
    explicit CoutSilencer(bool on) {
        if (on) old = std::cout.rdbuf(buf.rdbuf());
    }
    ~CoutSilencer() {
        if (old) std::cout.rdbuf(old);
    }
};

int dev(string &pathToFile, bool emitCpp = false, bool quiet = false) {
    CoutSilencer silencer(quiet);
    fs::path projectPath = pathToFile;
    auto project = new Elica::Core::Project(projectPath);

    // manager.json
    if (!project->loadConfig()) {
        project->traceErrors();
        delete project;
        return 1;
    }
    bool hadErrors = false;

    Elica::Core::ProjectConfig config = project->getConfig();
    cout << "Project: " << config.name << " v" << config.version << "\n";
    cout << "Entry:   " << config.entry << "\n";
    cout << "Compiler: runtime/SSDK (Clang 22)\n";
    cout << "Language: C" << config.language.c << " / C++" << config.language.cpp << "\n";
    if (!config.requirements.empty()) {
        cout << "Requirements:";
        for (const auto &req : config.requirements) {
            cout << " " << req.first;
            if (!req.second.empty()) cout << "=" << req.second;
        }
        cout << "\n";
    }
    cout << "\n";

    // Phase 0: graph walk — collect reachable files (ely/elyc/c/cpp/h/hpp)
    Elica::Features::Preprocess::Jumping::Jumper jumper(*project);
    cout << "JUMPING..." << endl;
    jumper.jumpAll();

    if (project->traceErrors() != 0) {
        hadErrors = true;
        delete project;
        return 1;
    }

    fs::path cacheFile = project->getRootDir() / "elica" / "cache" / "native_index.json";
    project->getExternalIndex().loadCache(cacheFile);

    const auto &elyFiles = project->getElySourceFiles();
    cout << "Runtime codebase: "
         << project->getRuntimeHeaderFiles().size() << " headers, "
         << project->getRuntimeSourceFiles().size() << " sources\n";
    cout << "Reachable Ely files: " << elyFiles.size() << "\n";
    for (const auto &f : elyFiles) {
        cout << "  " << fs::relative(f, config.entry.parent_path()) << "\n";
    }
    cout << "\n";

    // Phase 1: collect all macros across the whole project (cross-file macros)
    auto preprocessor = new Elica::Features::Preprocess::Preprocessor(project);
    preprocessor->collectAll(elyFiles);

    // cout << "Macros collected: #=" << project->compilerMacros.size()
    //      << " @=" << project->textMacros.size()
    //      << " &=" << project->structMacros.size() << "\n\n";

    // Helper: escape control characters so the dump stays one token per line.
    const auto escapeLexeme = [](const std::string &s) {
        std::string out;
        for (const char ch : s) {
            switch (ch) {
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(ch) < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\x%02X", static_cast<unsigned char>(ch));
                        out += buf;
                    } else {
                        out += ch;
                    }
            }
        }
        return out;
    };

    // Helper: print a token stream in a human-readable form.
    const auto printTokens = [&](const std::vector<Elica::Lexer::Token> &tokens) {
        for (const auto &token : tokens) {
            if (std::holds_alternative<Elica::Lexer::CommonToken>(token.type) &&
                std::get<Elica::Lexer::CommonToken>(token.type) ==
                    Elica::Lexer::CommonToken::END_OF_FILE) {
                continue;
            }
            cout << "  [" << token.position.line
                 << ":" << token.position.column << "] "
                 << std::left << std::setw(26)
                 << Elica::Lexer::tokenTypeName(token)
                 << escapeLexeme(token.lexeme) << "\n";
        }
    };

    // Helper: parse tokens into an AST and print it (or report the failure).
    const auto parseAndDump = [&](const std::vector<Elica::Lexer::Token> &tokens,
                                  Elica::Lexer::LexerLanguage lang,
                                  const std::string &rel) {
        auto tree = Elica::Parsing::parseTokens(tokens, lang, rel);
        if (tree) {
            auto prog = Elica::Parsing::buildProgram(*tree, tokens, rel);
            Elica::Parsing::printProgram(*prog, cout);
        } else {
            cerr << "  [PARSE FAILED: " << rel << "]\n";
        }
    };

    // Phase 2: preprocess + lex each Ely file, then parse into an AST.
    std::vector<std::shared_ptr<Elica::Parsing::Program>> elyPrograms;
    for (const auto &file : elyFiles) {
        const auto rel = fs::relative(file, fs::current_path());
        cout << "── " << rel << " ──\n";

        auto tokens = preprocessor->preprocess(file,
                                               Elica::Lexer::LexerLanguage::ELY);

        printTokens(tokens);
        cout << "\n";

        // Collapse cCode/cppCode blocks into leaf nodes, then parse.
        vector<std::string> blockLangs;
        vector<Elica::Lexer::Token> clean = Elica::Parsing::collapseNativeBlocks(tokens, blockLangs);
        shared_ptr<Elica::Parsing::Earley::ParseNode> tree;
        try {
            tree = Elica::Parsing::parseTokens(clean, Elica::Lexer::LexerLanguage::ELY, rel.string());
        } catch (const std::exception &e) {
            hadErrors = true;
            Elica::Core::printDiagnostic(
                Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR, rel, 0,
                    std::string("parser internal error: ") + e.what()), cerr);
        }
        if (tree) {
            try {
                auto prog = Elica::Parsing::buildProgram(*tree, clean, rel.string());
                elyPrograms.push_back(prog);
                Elica::Parsing::printProgram(*prog, cout);
            } catch (const std::exception &e) {
                hadErrors = true;
                Elica::Core::printDiagnostic(
                    Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR,
                        rel, 0, std::string("AST construction failed: ") + e.what()),
                    cerr);
            }
        } else {
            hadErrors = true;
            cerr << "  [PARSE FAILED: " << rel << "]\n";
        }
        cout << "\n";
    }

    // Phase 3: native C/C++ declarations.
    std::vector<std::shared_ptr<Elica::Parsing::Program>> nativePrograms;
#ifdef ELICA_WITH_CLANG
    Elica::Features::Toolchain nativeToolchain(config.compilerPath, config.compilerType,
                                               config.target);
    const auto cppIncludeDirs = nativeToolchain.includeDirs(Elica::Lexer::LexerLanguage::CPP);
    const auto cIncludeDirs = nativeToolchain.includeDirs(Elica::Lexer::LexerLanguage::C);
    const auto nativeRoot = project->getRootDir();
    const auto parseNativeFile = [&](const fs::path &file) {
        const auto rel = fs::relative(file, fs::current_path());
        cout << "── " << rel << " [" << (file.extension() == ".c" ? "C" : "C++")
             << "/clang] ──\n";
        Elica::Features::ClangNativeOptions opts;
        opts.target = nativeToolchain.targetTriple();
        opts.resourceDir = nativeToolchain.resourceDir();
        opts.noStdInc = true;
        opts.noStdIncXX = file.extension() != ".c";
        opts.systemIncludeDirs = (file.extension() == ".c") ? cIncludeDirs : cppIncludeDirs;
        opts.includeDirs.push_back(nativeRoot);
        opts.workDir = nativeRoot / "_compilation";
        auto result = Elica::Features::parseNativeFileWithClang(file, rel.string(), opts);
        // Native C++ is trusted code: Clang still builds an AST for files with
        // body-level semantic errors (the legacy native test suite relies on
        // that).  Only a failed AST build is a native frontend error here;
        // generated code is fully diagnosed by Clang during codegen.
        if (result.programs.empty()) {
            for (const auto &d : result.diagnostics) {
                project->pushError(d);
                if (d.level == Elica::Core::Diagnostic::ERROR) hadErrors = true;
            }
        }
        for (auto &p : result.programs) {
            nativePrograms.push_back(p);
            Elica::Parsing::printProgram(*p, cout);
        }
        cout << "\n";
    };
    for (const auto &file : project->getNativeSourceFiles()) parseNativeFile(file);
    for (const auto &file : project->getNativeHeaderFiles()) parseNativeFile(file);

    // Phase 3b: top-level cppCode/cCode blocks from Ely files.  Each Ely file
    // gets one synthetic TU per language; declarations are merged like any
    // other native declarations (no extern).
    struct NativeBlockInfo {
        std::string lang;
        std::string code;
        std::string qual;
        uint32_t line = 1;
    };
    for (const auto &ep : elyPrograms) {
        if (!ep) continue;
        std::vector<NativeBlockInfo> blocks;
        std::function<void(const std::vector<std::shared_ptr<Elica::Parsing::Decl>> &,
                           const std::string &)> walkDecls;
        walkDecls = [&](const std::vector<std::shared_ptr<Elica::Parsing::Decl>> &decls,
                        const std::string &qual) {
            for (const auto &d : decls) {
                if (!d) continue;
                if (d->kind == Elica::Parsing::Decl::NATIVE_BLOCK) {
                    std::string code = d->nativeCode;
                    const size_t marker = (d->nativeLang == "cpp") ? 9 : 7;
                    if (code.rfind(d->nativeLang == "cpp" ? "<cppCode>" : "<cCode>", 0) == 0)
                        code.erase(0, marker);
                    // collapseNativeBlocks keeps the opening '{' of the block
                    // (but not the closing '}'); strip it for the synthetic TU.
                    if (!code.empty() && code[0] == '{') code.erase(0, 1);
                    NativeBlockInfo b;
                    b.lang = d->nativeLang;
                    b.code = std::move(code);
                    b.qual = qual;
                    b.line = d->pos.line ? d->pos.line + 1 : 1;
                    blocks.push_back(std::move(b));
                } else if (d->kind == Elica::Parsing::Decl::NAMESPACE) {
                    const std::string q = qual.empty()
                        ? d->name : (qual + "::" + d->name);
                    walkDecls(d->nested, q);
                } else if (d->kind == Elica::Parsing::Decl::TEMPLATE ||
                           d->kind == Elica::Parsing::Decl::EXTERN_BLOCK) {
                    walkDecls(d->nested, qual);
                }
            }
        };
        walkDecls(ep->decls, "");
        for (const std::string &lang : {std::string("cpp"), std::string("c")}) {
            std::string synthetic;
            for (const auto &b : blocks) {
                if (b.lang != lang) continue;
                if (!b.qual.empty()) synthetic += "namespace " + b.qual + " {\n";
                synthetic += b.code;
                synthetic += "\n";
                if (!b.qual.empty()) synthetic += "}\n";
            }
            if (synthetic.empty()) continue;
            Elica::Features::ClangNativeOptions opts;
            opts.target = nativeToolchain.targetTriple();
            opts.resourceDir = nativeToolchain.resourceDir();
            opts.noStdInc = true;
            opts.noStdIncXX = lang != "c";
            opts.systemIncludeDirs = (lang == "c") ? cIncludeDirs : cppIncludeDirs;
            opts.includeDirs.push_back(nativeRoot);
            opts.includeDirs.push_back(nativeRoot / "modules");
            opts.includeDirs.push_back(ep->fileName.empty() ? nativeRoot
                : fs::path(ep->fileName).parent_path());
            opts.workDir = nativeRoot / "_compilation";
            const bool isC = (lang == "c");
            auto result = Elica::Features::parseNativeSourceWithClang(
                synthetic, ep->fileName,
                fs::path(ep->fileName).generic_string() +
                    (isC ? ".cCode.c" : ".cppCode.cpp"),
                isC, opts);
            if (result.programs.empty()) {
                for (const auto &d : result.diagnostics) {
                    project->pushError(d);
                    if (d.level == Elica::Core::Diagnostic::ERROR) hadErrors = true;
                }
            }
            for (auto &p : result.programs) {
                nativePrograms.push_back(p);
                Elica::Parsing::printProgram(*p, cout);
            }
        }
    }
#else
    const auto lexNative = [&](const fs::path &file, Elica::Lexer::LexerLanguage lang) {
        const auto rel = fs::relative(file, fs::current_path());
        cout << "── " << rel << " ["
             << (lang == Elica::Lexer::LexerLanguage::C ? "C" : "C++") << "] ──\n";

        string source = project->getRawFile(file);
        // Strip native preprocessor directives at source level (before lexing)
        // so #define/#include/#ifdef lines, including backslash-continued ones,
        // never reach the lexer/parser. Line/column layout is preserved.
        std::vector<std::string> directives;
        string cleanSource = Elica::Parsing::stripNativeDirectives(source, directives);
        Elica::Lexer::Lexer rawLexer(cleanSource, lang);
        rawLexer.setSourceFile(file);
        auto tokens = rawLexer.tokenize();
        for (const auto &d : rawLexer.getDiagnostics()) project->pushError(d);
        printTokens(tokens);
        cout << "\n";

        if (!directives.empty()) {
            cout << "  directives:\n";
            for (const auto &d : directives) cout << "    " << d << "\n";
            cout << "\n";
        }
        shared_ptr<Elica::Parsing::Earley::ParseNode> tree;
        try {
            tree = Elica::Parsing::parseTokens(tokens, lang, file);
        } catch (const std::exception &e) {
            hadErrors = true;
            Elica::Core::printDiagnostic(
                Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR, file, 0,
                    std::string("parser internal error: ") + e.what()), cerr);
        }
        if (tree) {
            try {
                auto prog = Elica::Parsing::buildProgram(*tree, tokens, rel.string());
                Elica::Parsing::addNativeDefineDeclarations(*prog, directives);
                nativePrograms.push_back(prog);
                Elica::Parsing::printProgram(*prog, cout);
            } catch (const std::exception &e) {
                hadErrors = true;
                Elica::Core::printDiagnostic(
                    Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR,
                        rel, 0, std::string("AST construction failed: ") + e.what()),
                    cerr);
            }
        } else {
            hadErrors = true;
            cerr << "  [PARSE FAILED: " << rel << "]\n";
        }
        cout << "\n";
    };

    for (const auto &file : project->getNativeSourceFiles()) {
        const auto ext = file.extension().string();
        lexNative(file, (ext == ".c") ? Elica::Lexer::LexerLanguage::C
                                      : Elica::Lexer::LexerLanguage::CPP);
    }
    for (const auto &file : project->getNativeHeaderFiles()) {
        lexNative(file, Elica::Lexer::LexerLanguage::CPP);
    }
#endif

    for (const auto &p : elyPrograms)    project->getElyIndex().addProgram(*p);
    for (const auto &p : nativePrograms) project->getElyIndex().addProgram(*p);

    // ---- Project-level: merge top-level inits into one __ely_init() ----
    if (!elyPrograms.empty()) {
        std::shared_ptr<Elica::Parsing::Program> entryProg = nullptr;
        const std::string entryFileName = config.entry.filename().string();
        for (auto &p : elyPrograms) {
            if (p && p->fileName == entryFileName) { entryProg = p; break; }
        }
        Elica::Parsing::buildProjectInit(elyPrograms, entryProg);
    }


    // Phase 3.5: semantic analysis with the full picture — Ely AND native
    // declarations share one code space (direct C++ calls, no extern).
    if (!elyPrograms.empty() || !nativePrograms.empty()) {
        cout << "── SEMANTIC ANALYSIS ──\n";
        auto sem = Elica::Semantic::analyzeEly(elyPrograms, nativePrograms);
        if (sem.errors != 0) hadErrors = true;
        if (quiet) {
            for (const auto &d : sem.diagnostics)
                if (d.level == Elica::Core::Diagnostic::ERROR)
                    Elica::Core::printDiagnostic(d, cerr);
        } else {
            Elica::Semantic::printAnalysis(sem, cout);
            cout << "\n";
        }
        auto astIR = Elica::IR::buildAstIR(elyPrograms, nativePrograms, sem);
        if (!quiet) {
            Elica::IR::printAstIR(astIR, cout);
            cout << "\n";
        }
        if (emitCpp) {
            Elica::Codegen::CppEmitOptions opts;
            opts.moduleName = config.name;
            auto generated = Elica::Codegen::emitCpp(astIR, elyPrograms, nativePrograms, opts);
            fs::path outDir = project->getRootDir() / "_compilation";
            std::error_code ec;
            fs::create_directories(outDir, ec);
            std::set<std::string> currentGenerated;
            for (const auto &f : generated.files) currentGenerated.insert(f.name);
            for (const auto &entry : fs::directory_iterator(outDir, ec)) {
                if (!entry.is_regular_file()) continue;
                const auto ext = entry.path().extension();
                if ((ext == ".cpp" || ext == ".hpp") &&
                    !currentGenerated.count(entry.path().filename().string())) {
                    std::error_code rmEc;
                    fs::remove(entry.path(), rmEc);
                }
            }
            for (const auto &f : generated.files) {
                fs::path out = outDir / f.name;
                std::string old;
                {
                    std::ifstream in(out, std::ios::binary);
                    if (in) {
                        std::ostringstream buf;
                        buf << in.rdbuf();
                        old = buf.str();
                    }
                }
                if (!old.empty() && old == f.content) {
                    cout << "[Elica][codegen] unchanged " << out.string() << "\n";
                    continue;
                }
                std::ofstream outFile(out, std::ios::binary);
                if (!outFile) {
                    hadErrors = true;
                    Elica::Core::printDiagnostic(
                        Elica::Core::Diagnostic(Elica::Core::Diagnostic::ERROR, out, 0,
                                                "cannot write generated file"),
                        cerr);
                    continue;
                }
                outFile << f.content;
                cout << "[Elica][codegen] wrote " << out.string() << "\n";
            }
            if (!generated.diagnostics.empty()) {
                for (const auto &d : generated.diagnostics) project->pushError(d);
            }
        }
    }

    // Stdlib resolution report (system <...> includes found via the toolchain).
    if (!project->getExternalIncludes().empty()) {
        const auto &incs = project->getExternalIncludes();
        cout << "Resolved system includes (" << incs.size() << "):\n";
        for (const auto &inc : incs) {
            cout << "  " << inc.string() << "\n";
        }
        cout << "\n";
    }

    if (project->traceErrors() != 0) {
        hadErrors = true;
    }

    delete preprocessor;
    delete project;
    return hadErrors ? 1 : 0;
}

struct SdkTarget {
    std::string name;
    std::string triple;
    std::string emulation;
    std::string arch;
    bool windows = false;
    bool elf = false;
    fs::path root;
    fs::path includeDir;
    fs::path cxxIncludeDir;
    fs::path libDir;
    fs::path builtinsDir;
    std::string builtinsLib;
};

static bool resolveSdkTarget(const Elica::Core::ProjectConfig &config,
                             const std::string &requested,
                             SdkTarget &out,
                             std::string &error) {
    std::string name = requested.empty() ? config.target : requested;
    if (name.empty() || name == "native")
        name = Elica::Core::getHostTargetName();
    if (name == "linux-x64-musl") name = "linux-x64";
    else if (name == "linux-arm64-musl") name = "linux-arm64";
    else if (name == "windows-x64" || name == "x86_64-w64-windows-gnu" ||
             name == "x86_64-pc-windows-gnu" || name == "x86_64-w64-mingw32") name = "windows-x64";
    else if (name == "windows-arm64" || name == "aarch64-w64-windows-gnu" ||
             name == "aarch64-pc-windows-gnu" || name == "aarch64-w64-mingw32") name = "windows-arm64";
    else if (name == "linux-x64" || name == "x86_64-unknown-linux-musl") name = "linux-x64";
    else if (name == "linux-arm64" || name == "aarch64-unknown-linux-musl") name = "linux-arm64";
    if (name != "windows-x64" && name != "windows-arm64" &&
        name != "linux-x64" && name != "linux-arm64") {
        error = "unknown SDK target '" + name + "'";
        return false;
    }
    const fs::path sdkRoot = Elica::Core::getCompilerRoot() / "runtime" / "SSDK";
    SdkTarget t;
    t.name = name;
    t.root = sdkRoot / "targets" / name;
    t.includeDir = t.root / "include";
    t.cxxIncludeDir = t.includeDir / "c++" / "v1";
    t.libDir = t.root / "lib";
    t.windows = name.rfind("windows-", 0) == 0;
    t.elf = !t.windows;
    if (name == "windows-x64") {
        t.triple = "x86_64-w64-windows-gnu";
        t.emulation = "i386pep";
        t.arch = "x86_64";
    } else if (name == "windows-arm64") {
        t.triple = "aarch64-w64-windows-gnu";
        t.emulation = "arm64pe";
        t.arch = "aarch64";
    } else if (name == "linux-x64") {
        t.triple = "x86_64-unknown-linux-musl";
        t.emulation = "elf_x86_64";
        t.arch = "x86_64";
    } else {
        t.triple = "aarch64-unknown-linux-musl";
        t.emulation = "aarch64linux";
        t.arch = "aarch64";
    }
    t.builtinsDir = sdkRoot / "resource" / "clang" / "22" / "lib" / (t.windows ? "windows" : "linux");
    t.builtinsLib = "clang_rt.builtins-" + t.arch;
    std::error_code ec;
    if (!fs::is_directory(t.includeDir, ec) || !fs::is_directory(t.libDir, ec) ||
        !fs::is_directory(t.builtinsDir, ec)) {
        error = "SSDK target is incomplete: " + t.root.string();
        return false;
    }
    out = std::move(t);
    return true;
}

static Elica::Features::ClangCompileOptions makeSdkCompileOptions(
    const SdkTarget &target, const fs::path &workDir, bool release) {
    Elica::Features::ClangCompileOptions opts;
    opts.cppStandard = "c++20";
    opts.target = target.triple;
    opts.resourceDir = Elica::Core::getCompilerRoot() / "runtime" / "SSDK" /
                       "resource" / "clang" / "22";
    opts.workDir = workDir;
    opts.noStdInc = true;
    opts.noStdIncXX = true;
    opts.optimization = release ? "-O3" : "-O0";
    opts.ndebug = release;
    opts.pic = target.elf;
    opts.systemIncludeDirs.push_back(target.cxxIncludeDir);
    opts.systemIncludeDirs.push_back(opts.resourceDir / "include");
    opts.systemIncludeDirs.push_back(target.includeDir);
    return opts;
}

#if defined(ELICA_HOST_CXX_INCLUDE) && defined(ELICA_HOST_CXX_ARCH_INCLUDE) && \
    defined(ELICA_HOST_C_INCLUDE)
static Elica::Features::ClangCompileOptions makeJitCompileOptions(
    const fs::path &workDir) {
    Elica::Features::ClangCompileOptions opts;
    opts.cppStandard = "c++20";
    opts.target = "x86_64-w64-windows-gnu";
    opts.resourceDir = Elica::Core::getCompilerRoot() / "runtime" / "SSDK" /
                       "resource" / "clang" / "22";
    opts.workDir = workDir;
    opts.noStdInc = true;
    opts.noStdIncXX = true;
    opts.optimization = "-O0";
    opts.noDebugInfo = true;
    opts.noUnwindTables = true;
    opts.noExceptions = true;
    opts.largeCodeModel = true;
    opts.systemIncludeDirs.push_back(ELICA_HOST_CXX_INCLUDE);
    opts.systemIncludeDirs.push_back(ELICA_HOST_CXX_ARCH_INCLUDE);
    opts.systemIncludeDirs.push_back(ELICA_HOST_C_INCLUDE);
    opts.systemIncludeDirs.push_back(opts.resourceDir / "include");
    return opts;
}

static bool jitRuntimeDllUpToDate(const fs::path &runtimeRoot,
                                 const fs::path &dll) {
    std::error_code ec;
    if (!fs::is_regular_file(dll, ec)) return false;
    const auto dllTime = fs::last_write_time(dll, ec);
    if (ec) return false;
    for (const auto &entry : fs::recursive_directory_iterator(runtimeRoot, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path p = entry.path();
        const auto ext = p.extension().string();
        if (ext != ".cpp" && ext != ".h" && ext != ".hpp") continue;
        const std::string rel = fs::relative(p, runtimeRoot, ec).generic_string();
        if (rel.rfind("prebuilt/", 0) == 0) continue;
        if (fs::last_write_time(p, ec) > dllTime) return false;
    }
    return true;
}

static bool buildJitRuntimeDll(const fs::path &runtimeRoot,
                               const fs::path &dll,
                               std::string &error) {
    const fs::path sdkRoot = Elica::Core::getCompilerRoot() / "runtime" / "SSDK";
    const fs::path targetRoot = sdkRoot / "targets" / "windows-x64";
    const fs::path libDir = targetRoot / "lib";
    const fs::path objDir = dll.parent_path() / "obj";
    std::error_code ec;
    fs::create_directories(objDir, ec);

    Elica::Features::ClangCompileOptions opts = makeJitCompileOptions(dll.parent_path());
    opts.includeDirs.push_back(runtimeRoot / "lowcode" / "include");
    opts.includeDirs.push_back(runtimeRoot / "backend" / "include");
    opts.includeDirs.push_back(runtimeRoot);
    opts.includeDirs.push_back(runtimeRoot / "external" / "boost_context" / "include");

    std::vector<fs::path> runtimeSources;
    for (const auto &entry : fs::recursive_directory_iterator(runtimeRoot, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".cpp") continue;
        const std::string rel = fs::relative(entry.path(), runtimeRoot, ec).generic_string();
        if (rel.rfind("prebuilt/", 0) == 0) continue;
        if (rel.find("external/boost_context/src/asm/") != std::string::npos) continue;
        runtimeSources.push_back(entry.path());
    }
    std::sort(runtimeSources.begin(), runtimeSources.end());
    std::vector<fs::path> objects;
    for (const auto &src : runtimeSources) {
        const std::string rel = fs::relative(src, runtimeRoot, ec).generic_string();
        std::string safe;
        for (char ch : rel) {
            if (ch == '/' || ch == '\\' || ch == ':') safe.push_back('_');
            else safe.push_back(ch);
        }
        const fs::path obj = objDir / (safe + ".o");
        if (!(fs::exists(obj, ec) && fs::is_regular_file(obj, ec) &&
              fs::last_write_time(obj, ec) >= fs::last_write_time(src, ec))) {
            auto result = Elica::Features::compileCppFileWithClang(src, obj, opts);
            if (!result.ok) {
                for (const auto &d : result.diagnostics)
                    Elica::Core::printDiagnostic(d, cerr);
                error = "failed to compile JIT runtime source " + src.string();
                return false;
            }
        }
        objects.push_back(obj);
    }
    for (const char *name : {"jump_fcontext.o", "make_fcontext.o", "ontop_fcontext.o"}) {
        const fs::path obj = runtimeRoot / "external" / "boost_context" / "prebuilt" /
                             "x86_64-w64-windows-gnu" / name;
        if (!fs::is_regular_file(obj, ec)) {
            error = "missing prebuilt Boost.Context object for JIT: " + obj.string();
            return false;
        }
        objects.push_back(obj);
    }

    Elica::Features::LldLinkOptions link;
    link.elf = false;
    link.emulation = "i386pep";
    link.output = dll;
    link.preObjects.push_back(libDir / "dllcrt2.o");
    link.preObjects.push_back(libDir / "crtbegin.o");
    for (const auto &o : objects) link.objects.push_back(o);
    link.libraryDirs.push_back(libDir);
    link.libraryDirs.push_back(ELICA_HOST_LIB_DIR);
    link.libraryDirs.push_back(sdkRoot / "resource" / "clang" / "22" / "lib" / "windows");
    link.libraries = {"stdc++", "gcc_s", "winpthread",
                      "clang_rt.builtins-x86_64", "ucrt", "mingw32", "mingwex",
                      "kernel32", "user32", "advapi32", "shell32", "ws2_32",
                      "synchronization", "bcrypt", "ntdll", "ole32", "uuid"};
    link.extraArgs = {"-shared", "--allow-multiple-definition", "--export-all-symbols"};
    link.postObjects.push_back(libDir / "crtend.o");
    auto result = Elica::Features::linkWithLld(link);
    if (!result.ok) {
        for (const auto &d : result.diagnostics)
            Elica::Core::printDiagnostic(d, cerr);
        error = "failed to link JIT runtime DLL";
        return false;
    }
    return true;
}
#endif

int runProject(string &projectPath, const string &requestedTarget) {
#if defined(ELICA_HOST_CXX_INCLUDE) && defined(ELICA_HOST_CXX_ARCH_INCLUDE) && \
    defined(ELICA_HOST_C_INCLUDE) && defined(ELICA_HOST_LIB_DIR)
    const int emitted = dev(projectPath, true, true);
    if (emitted != 0) return emitted;
    auto project = new Elica::Core::Project(fs::path(projectPath));
    if (!project->loadConfig()) {
        project->traceErrors();
        delete project;
        return 1;
    }
    Elica::Core::ProjectConfig config = project->getConfig();
    SdkTarget target;
    std::string targetError;
    if (!resolveSdkTarget(config, requestedTarget, target, targetError)) {
        cerr << "[Elica][run] " << targetError << "\n";
        delete project;
        return 1;
    }
    if (target.name != "windows-x64") {
        cerr << "[Elica][run] ORC JIT is currently available only for the host "
                "target windows-x64 (requested " << target.name << ")\n";
        delete project;
        return 1;
    }

    const fs::path runtimeRoot = Elica::Core::getCompilerRoot() / "runtime" / "elysquare";
    const fs::path jitRoot = runtimeRoot / "prebuilt" / "jit" / "windows-x64";
    const fs::path runtimeDll = jitRoot / "elysquare_jit.dll";
    std::error_code ec;
    if (!jitRuntimeDllUpToDate(runtimeRoot, runtimeDll)) {
        std::string buildError;
        if (!buildJitRuntimeDll(runtimeRoot, runtimeDll, buildError)) {
            cerr << "[Elica][run] " << buildError << "\n";
            delete project;
            return 1;
        }
    }

    const fs::path genDir = project->getRootDir() / "_compilation";
    const fs::path objDir = genDir / "jit_obj" / "windows-x64";
    fs::create_directories(objDir, ec);
    Elica::Features::ClangCompileOptions opts = makeJitCompileOptions(genDir);
    opts.includeDirs.push_back(runtimeRoot / "lowcode" / "include");
    opts.includeDirs.push_back(runtimeRoot / "backend" / "include");
    opts.includeDirs.push_back(runtimeRoot);
    opts.includeDirs.push_back(runtimeRoot / "external" / "boost_context" / "include");
    opts.includeDirs.push_back(genDir);
    opts.includeDirs.push_back(project->getRootDir());
    opts.includeDirs.push_back(project->getRootDir() / "modules");
    const fs::path modulesDir = project->getRootDir() / "modules";
    if (fs::is_directory(modulesDir, ec)) {
        for (const auto &entry : fs::recursive_directory_iterator(modulesDir, ec)) {
            if (entry.is_directory(ec)) opts.includeDirs.push_back(entry.path());
        }
    }
    opts.includeDirs.push_back(fs::current_path());

    std::vector<fs::path> sources;
    for (const auto &entry : fs::directory_iterator(genDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() == ".cpp") sources.push_back(entry.path());
    }
    std::sort(sources.begin(), sources.end());
    if (sources.empty()) {
        cerr << "[Elica][run] no generated .cpp files in " << genDir.string() << "\n";
        delete project;
        return 1;
    }
    std::vector<fs::path> objects;
    for (const auto &src : sources) {
        const fs::path obj = objDir / (src.stem().string() + ".o");
        auto result = Elica::Features::compileCppFileWithClang(src, obj, opts);
        if (!result.ok) {
            for (const auto &d : result.diagnostics)
                Elica::Core::printDiagnostic(d, cerr);
            delete project;
            return 1;
        }
        objects.push_back(obj);
    }
    delete project;

    auto result = Elica::Features::runJitObjects(objects, runtimeDll);
    if (!result.ok) {
        cerr << "[Elica][run] " << result.error << "\n";
        cout.flush();
        cerr.flush();
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 1);
#endif
        return 1;
    }
    cout.flush();
    cerr.flush();
    return result.exitCode;
#else
    (void)projectPath;
    (void)requestedTarget;
    cerr << "[Elica][run] JIT is unavailable: Elica was not built with "
            "host C++/LLVM JIT paths\n";
    return 1;
#endif
}

static bool writeExportHeaders(const fs::path &genDir, const fs::path &binDir,
                               const std::string &name) {
    std::error_code ec;
    const fs::path outDir = binDir / "include";
    fs::create_directories(outDir, ec);
    std::vector<std::string> headers;
    for (const auto &entry : fs::directory_iterator(genDir, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".hpp") continue;
        const fs::path dst = outDir / entry.path().filename();
        fs::copy_file(entry.path(), dst, fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
        headers.push_back(entry.path().filename().string());
    }
    std::sort(headers.begin(), headers.end());
    std::ofstream out(outDir / (name + ".hpp"), std::ios::binary);
    if (!out) return false;
    out << "#pragma once\n";
    for (const auto &h : headers) out << "#include \"" << h << "\"\n";
    out << "int ely_lib_entry(int argc, char** argv);\n";
    return static_cast<bool>(out);
}

int buildElyModule(const fs::path &root, string &projectPath) {
    (void)projectPath;
    std::error_code ec;
    fs::path moduleRoot = root;
    if (fs::is_regular_file(moduleRoot, ec)) moduleRoot = moduleRoot.parent_path();
    if (!fs::is_directory(moduleRoot, ec)) {
        cerr << "[Elica][module] project not found: " << moduleRoot.string() << "\n";
        return 1;
    }
    const fs::path manifest = moduleRoot / "module.json";
    const bool hasManifest = fs::is_regular_file(manifest, ec);
    nlohmann::json moduleJson;
    std::string name;
    std::string version = "0.0.1";
    std::vector<fs::path> files;
    auto addFile = [&](const fs::path &rel) -> bool {
        if (rel.empty() || rel.is_absolute()) return false;
        for (const auto &part : rel) {
            if (part == "..") return false;
        }
        const fs::path full = moduleRoot / rel;
        if (!fs::is_regular_file(full, ec)) return false;
        if (std::find(files.begin(), files.end(), full) == files.end())
            files.push_back(full);
        return true;
    };
    if (hasManifest) {
        try {
            std::ifstream in(manifest);
            in >> moduleJson;
        } catch (const std::exception &e) {
            cerr << "[Elica][module] cannot parse module.json: " << e.what() << "\n";
            return 1;
        }
        if (!moduleJson.is_object()) {
            cerr << "[Elica][module] module.json must contain a JSON object\n";
            return 1;
        }
        if (moduleJson.contains("name") && !moduleJson["name"].is_string()) {
            cerr << "[Elica][module] module.json \"name\" must be a string\n";
            return 1;
        }
        if (moduleJson.contains("version") && !moduleJson["version"].is_string()) {
            cerr << "[Elica][module] module.json \"version\" must be a string\n";
            return 1;
        }
        name = moduleJson.value("name", moduleRoot.filename().string());
        version = moduleJson.value("version", version);
        std::function<bool(const nlohmann::json &)> walk = [&](const nlohmann::json &v) -> bool {
            if (v.is_string()) return addFile(fs::path(v.get<std::string>()));
            if (v.is_array()) {
                for (const auto &item : v) if (!walk(item)) return false;
                return true;
            }
            if (v.is_object()) {
                for (auto it = v.begin(); it != v.end(); ++it) {
                    if (it.key() == "name" || it.key() == "version" ||
                        it.key() == "description") continue;
                    if (!walk(it.value())) return false;
                }
            }
            return true;
        };
        for (auto it = moduleJson.begin(); it != moduleJson.end(); ++it) {
            if (it.key() == "name" || it.key() == "version" ||
                it.key() == "description") continue;
            if (!walk(it.value())) {
                cerr << "[Elica][module] invalid or missing module file for key '"
                     << it.key() << "'\n";
                return 1;
            }
        }
    } else {
        auto project = std::make_unique<Elica::Core::Project>(moduleRoot);
        if (!project->loadConfig()) {
            project->traceErrors();
            return 1;
        }
        auto config = project->getConfig();
        name = config.name;
        version = config.version;
        std::vector<std::string> rels;
        for (const auto &entry : fs::recursive_directory_iterator(moduleRoot, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string rel = fs::relative(entry.path(), moduleRoot, ec).generic_string();
            if (rel.rfind("bin/", 0) == 0 || rel.rfind("_compilation/", 0) == 0 ||
                rel.rfind("elica/", 0) == 0 || rel.rfind("modules/", 0) == 0) continue;
            const std::string ext = entry.path().extension().string();
            if (ext != ".ely" && ext != ".elyc" && ext != ".h" && ext != ".hpp" &&
                ext != ".c" && ext != ".cpp") continue;
            rels.push_back(rel);
        }
        std::sort(rels.begin(), rels.end());
        moduleJson = {{"name", name}, {"version", version}, {"*", rels}};
    }
    if (name.empty()) name = moduleRoot.filename().string();
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        cerr << "[Elica][module] invalid module name: " << name << "\n";
        return 1;
    }
    const fs::path outDir = moduleRoot / "bin" / "modules" / name;
    fs::create_directories(outDir, ec);
    if (hasManifest) {
        fs::copy_file(manifest, outDir / "module.json",
                      fs::copy_options::overwrite_existing, ec);
        if (ec) {
            cerr << "[Elica][module] cannot copy module.json\n";
            return 1;
        }
    } else {
        std::ofstream out(outDir / "module.json", std::ios::binary);
        out << moduleJson.dump(4) << "\n";
        if (!out) {
            cerr << "[Elica][module] cannot write module.json\n";
            return 1;
        }
    }
    for (const auto &file : files) {
        const fs::path rel = fs::relative(file, moduleRoot, ec);
        const fs::path dst = outDir / rel;
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(file, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            cerr << "[Elica][module] cannot copy module file: " << rel.string() << "\n";
            return 1;
        }
    }
    return 0;
}

int compileProject(string &projectPath, const string &requestedTarget, bool release,
                   bool sharedLibrary) {
    const int emitted = dev(projectPath, true, true);
    if (emitted != 0) return emitted;
    auto project = new Elica::Core::Project(fs::path(projectPath));
    if (!project->loadConfig()) {
        project->traceErrors();
        delete project;
        return 1;
    }
    Elica::Core::ProjectConfig config = project->getConfig();
    SdkTarget target;
    std::string targetError;
    if (!resolveSdkTarget(config, requestedTarget, target, targetError)) {
        cerr << "[Elica][compile] " << targetError << "\n";
        delete project;
        return 1;
    }
    const fs::path genDir = project->getRootDir() / "_compilation";
    const fs::path objDir = release ? (genDir / "obj" / target.name / "release")
                                    : (genDir / "obj" / target.name);
    const fs::path runtimeObjDir = release ? (genDir / "runtime_obj" / target.name / "release")
                                           : (genDir / "runtime_obj" / target.name);
    std::error_code ec;
    fs::create_directories(objDir, ec);
    fs::create_directories(runtimeObjDir, ec);

    Elica::Features::ClangCompileOptions opts = makeSdkCompileOptions(target, genDir, release);
    opts.libraryEntry = sharedLibrary;
    const fs::path runtimeRoot = Elica::Core::getCompilerRoot() / "runtime" / "elysquare";
    opts.includeDirs.push_back(runtimeRoot / "lowcode" / "include");
    opts.includeDirs.push_back(runtimeRoot / "backend" / "include");
    opts.includeDirs.push_back(runtimeRoot);
    opts.includeDirs.push_back(runtimeRoot / "external" / "boost_context" / "include");
    opts.includeDirs.push_back(genDir);
    opts.includeDirs.push_back(project->getRootDir());
    opts.includeDirs.push_back(project->getRootDir() / "modules");
    const fs::path modulesDir = project->getRootDir() / "modules";
    if (fs::is_directory(modulesDir, ec)) {
        for (const auto &entry : fs::recursive_directory_iterator(modulesDir, ec)) {
            if (entry.is_directory(ec)) opts.includeDirs.push_back(entry.path());
        }
    }
    opts.includeDirs.push_back(fs::current_path());

    std::vector<fs::path> sources;
    if (fs::is_directory(genDir, ec)) {
        for (const auto &entry : fs::directory_iterator(genDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == ".cpp") sources.push_back(entry.path());
        }
    }
    std::sort(sources.begin(), sources.end());
    if (sources.empty()) {
        cerr << "[Elica][compile] no generated .cpp files in " << genDir.string() << "\n";
        delete project;
        return 1;
    }

    auto compileBatch = [&](const std::vector<std::pair<fs::path, fs::path>> &jobs,
                            const Elica::Features::ClangCompileOptions &options) -> bool {
        if (jobs.empty()) return true;
        size_t workers = 1;
        unsigned hc = std::thread::hardware_concurrency();
        if (hc > 0) workers = hc;
        if (const char *env = std::getenv("ELICA_JOBS")) {
            try {
                const int n = std::stoi(env);
                if (n > 0) workers = static_cast<size_t>(n);
            } catch (...) {}
        }
        workers = std::max<size_t>(1, std::min<size_t>(workers, jobs.size()));
        workers = std::min<size_t>(workers, 4);
        std::vector<Elica::Features::ClangCompileResult> results(jobs.size());
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        pool.reserve(workers);
        for (size_t t = 0; t < workers; ++t) {
            pool.emplace_back([&]() {
                for (;;) {
                    const size_t i = next.fetch_add(1);
                    if (i >= jobs.size()) break;
                    results[i] = Elica::Features::compileCppFileWithClang(
                        jobs[i].first, jobs[i].second, options);
                }
            });
        }
        for (auto &th : pool) th.join();
        bool allOk = true;
        for (const auto &r : results) {
            for (const auto &d : r.diagnostics)
                Elica::Core::printDiagnostic(d, cerr);
            if (!r.ok) allOk = false;
        }
        return allOk;
    };

    // Latest generated/module header mtime: an object newer than its source
    // and every header is reusable without invoking Clang again.
    std::error_code htEc;
    fs::file_time_type latestHeaderTime = fs::file_time_type::min();
    std::function<void(const fs::path &)> scanHeaders = [&](const fs::path &root) {
        for (const auto &entry : fs::recursive_directory_iterator(root, htEc)) {
            if (htEc) break;
            if (!entry.is_regular_file(htEc)) continue;
            const auto ext = entry.path().extension();
            if (ext != ".h" && ext != ".hpp") continue;
            const auto t = fs::last_write_time(entry.path(), htEc);
            if (!htEc && t > latestHeaderTime) latestHeaderTime = t;
        }
    };
    if (fs::is_directory(genDir, ec)) {
        for (const auto &entry : fs::recursive_directory_iterator(genDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const auto ext = entry.path().extension();
            if (ext != ".h" && ext != ".hpp") continue;
            const auto t = fs::last_write_time(entry.path(), ec);
            if (!ec && t > latestHeaderTime) latestHeaderTime = t;
        }
    }
    if (fs::is_directory(modulesDir, ec)) scanHeaders(modulesDir);

    // Runtime headers are also dependencies of generated sources (str/any/
    // dict/gc layouts and inline helpers).  Runtime objects use a separate
    // stamp so a project change does not invalidate the shared runtime cache.
    std::error_code rhtEc;
    fs::file_time_type runtimeHeaderTime = fs::file_time_type::min();
    if (fs::is_directory(runtimeRoot, rhtEc)) {
        for (const auto &entry : fs::recursive_directory_iterator(runtimeRoot, rhtEc)) {
            if (rhtEc) break;
            if (!entry.is_regular_file(rhtEc)) continue;
            const auto ext = entry.path().extension();
            if (ext != ".h" && ext != ".hpp") continue;
            const auto t = fs::last_write_time(entry.path(), rhtEc);
            if (!rhtEc && t > runtimeHeaderTime) runtimeHeaderTime = t;
        }
    }
    if (runtimeHeaderTime > latestHeaderTime) latestHeaderTime = runtimeHeaderTime;

    bool ok = true;
    std::vector<fs::path> generatedObjects;
    std::vector<std::pair<fs::path, fs::path>> generatedJobs;
    for (const auto &src : sources) {
        const fs::path obj = objDir / (src.stem().string() + ".o");
        generatedObjects.push_back(obj);
        std::error_code fec;
        const bool fresh = fs::exists(obj, fec) && fs::is_regular_file(obj, fec) &&
            fs::last_write_time(obj, fec) >= fs::last_write_time(src, fec) &&
            fs::last_write_time(obj, fec) >= latestHeaderTime;
        if (!fresh) generatedJobs.emplace_back(src, obj);
    }
    ok = compileBatch(generatedJobs, opts);
    if (!ok) {
        delete project;
        return 1;
    }

    // Compile ElySquare with the same target SDK headers and flags.
    if (!fs::is_directory(runtimeRoot, ec)) {
        cerr << "[Elica][compile] runtime not found: " << runtimeRoot.string() << "\n";
        delete project;
        return 1;
    }
    Elica::Features::ClangCompileOptions rtOpts = makeSdkCompileOptions(target, genDir, release);
    rtOpts.includeDirs.push_back(runtimeRoot / "lowcode" / "include");
    rtOpts.includeDirs.push_back(runtimeRoot / "backend" / "include");
    rtOpts.includeDirs.push_back(runtimeRoot);
    rtOpts.includeDirs.push_back(runtimeRoot / "external" / "boost_context" / "include");
    // Runtime objects are shared between projects: compiling ElySquare is
    // by far the most expensive part of a clean build.  Existing per-project
    // caches are migrated lazily to the shared cache.
    fs::path sharedRuntimeObjDir = Elica::Core::getCompilerRoot() / "cache" /
        "runtime_obj" / target.name;
    if (release) sharedRuntimeObjDir /= "release";
    fs::create_directories(sharedRuntimeObjDir, ec);
    std::vector<fs::path> runtimeSources;
    for (const auto &entry : fs::recursive_directory_iterator(runtimeRoot, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".cpp") continue;
        const std::string rel = fs::relative(entry.path(), runtimeRoot, ec).generic_string();
        if (rel.find("external/boost_context/src/asm/") != std::string::npos) continue;
        runtimeSources.push_back(entry.path());
    }
    std::sort(runtimeSources.begin(), runtimeSources.end());
    auto objFresh = [&](const fs::path &obj, const fs::path &src) {
        std::error_code e;
        return fs::exists(obj, e) && fs::is_regular_file(obj, e) &&
            fs::last_write_time(obj, e) >= fs::last_write_time(src, e) &&
            fs::last_write_time(obj, e) >= runtimeHeaderTime;
    };
    std::vector<fs::path> runtimeObjects;
    std::vector<std::pair<fs::path, fs::path>> runtimeJobs;
    for (const auto &src : runtimeSources) {
        const std::string rel = fs::relative(src, runtimeRoot, ec).generic_string();
        std::string safe;
        for (char ch : rel) {
            if (ch == '/' || ch == '\\' || ch == ':') safe.push_back('_');
            else safe.push_back(ch);
        }
        const fs::path sharedObj = sharedRuntimeObjDir / (safe + ".o");
        const fs::path legacyObj = runtimeObjDir / (safe + ".o");
        const bool sharedFresh = objFresh(sharedObj, src);
        const bool legacyFresh = objFresh(legacyObj, src);
        if (legacyFresh && !sharedFresh) {
            std::error_code copyEc;
            fs::copy_file(legacyObj, sharedObj, fs::copy_options::overwrite_existing, copyEc);
        }
        if (sharedFresh || objFresh(sharedObj, src)) {
            runtimeObjects.push_back(sharedObj);
        } else if (legacyFresh) {
            runtimeObjects.push_back(legacyObj);
        } else {
            runtimeObjects.push_back(sharedObj);
            runtimeJobs.emplace_back(src, sharedObj);
        }
    }
    ok = compileBatch(runtimeJobs, rtOpts);
    if (!ok) {
        delete project;
        return 1;
    }

    const fs::path boostRoot = runtimeRoot / "external" / "boost_context";
    const fs::path boostPrebuilt = boostRoot / "prebuilt" / target.triple;
    for (const char *name : {"jump_fcontext.o", "make_fcontext.o", "ontop_fcontext.o"}) {
        const fs::path obj = boostPrebuilt / name;
        if (!fs::is_regular_file(obj, ec)) {
            cerr << "[Elica][compile] missing prebuilt Boost.Context object: "
                 << obj.string() << "\n";
            delete project;
            return 1;
        }
        runtimeObjects.push_back(obj);
    }

    const fs::path binDir = project->getRootDir() / "bin";
    fs::create_directories(binDir, ec);
    const std::string baseName = config.name.empty() ? std::string("ely_app") : config.name;
    std::string exeName = baseName;
    bool libraryDynamic = false;
    std::string libraryPrefix, librarySuffix;
    if (sharedLibrary) {
        std::string libType = config.libType;
        auto it = config.targets.find(target.name);
        if (it != config.targets.end()) {
            if (!it->second.libType.empty()) libType = it->second.libType;
            libraryPrefix = it->second.libPrefix;
            if (!it->second.libSuffix.empty()) librarySuffix = it->second.libSuffix;
        }
        libraryDynamic = (libType == "dynamic" || libType == "shared" ||
                          libType == "dll" || libType == "so");
        if (libraryPrefix.empty() && target.elf) libraryPrefix = "lib";
        if (!libraryDynamic) {
            librarySuffix = target.windows ? ".lib" : ".a";
        } else if (librarySuffix.empty()) {
            librarySuffix = target.windows ? ".dll" : ".so";
        }
        exeName = libraryPrefix + baseName + librarySuffix;
        if (!libraryDynamic) {
            std::vector<fs::path> archiveObjects = generatedObjects;
            archiveObjects.insert(archiveObjects.end(),
                                  runtimeObjects.begin(), runtimeObjects.end());
            std::string archiveError;
            if (!writeStaticLibrary(binDir / exeName, archiveObjects,
                                    target.windows, archiveError)) {
                cerr << "[Elica][lib] cannot write static library: " << archiveError << "\n";
                delete project;
                cout.flush();
                cerr.flush();
#ifdef _WIN32
                TerminateProcess(GetCurrentProcess(), 1);
#else
                return 1;
#endif
            }
            if (!writeExportHeaders(genDir, binDir, baseName)) {
                cerr << "[Elica][lib] cannot write export headers\n";
                delete project;
                return 1;
            }
            delete project;
            cout.flush();
            cerr.flush();
#ifdef _WIN32
            TerminateProcess(GetCurrentProcess(), 0);
#else
            return 0;
#endif
        }
    } else {
        exeName += target.windows ? ".exe" : "";
    }

    Elica::Features::LldLinkOptions linkOpts;
    linkOpts.elf = target.elf;
    linkOpts.emulation = target.emulation;
    linkOpts.output = binDir / exeName;
    linkOpts.libraryDirs.push_back(target.libDir);
    linkOpts.libraryDirs.push_back(target.builtinsDir);
    for (const auto &o : generatedObjects) linkOpts.objects.push_back(o);
    for (const auto &o : runtimeObjects) linkOpts.objects.push_back(o);

    if (target.windows) {
        const char *startName = sharedLibrary ? "dllcrt2.o" : "crt2.o";
        for (const char *name : {startName, "crtbegin.o"}) {
            const fs::path p = target.libDir / name;
            if (fs::is_regular_file(p, ec)) linkOpts.preObjects.push_back(p);
        }
        const fs::path manifest = target.libDir / "default-manifest.o";
        if (fs::is_regular_file(manifest, ec)) linkOpts.postObjects.push_back(manifest);
        const fs::path crtend = target.libDir / "crtend.o";
        if (fs::is_regular_file(crtend, ec)) linkOpts.postObjects.push_back(crtend);
        linkOpts.libraries = {"c++", "c++abi", "unwind", target.builtinsLib,
                              "ucrt", "mingw32", "mingwex", "kernel32", "user32",
                              "advapi32", "shell32", "ws2_32", "synchronization",
                              "bcrypt", "ntdll", "ole32", "uuid", "pthread"};
        if (sharedLibrary) {
            linkOpts.extraArgs.push_back("-shared");
            linkOpts.extraArgs.push_back("--export-all-symbols");
            linkOpts.extraArgs.push_back("--out-implib=" +
                (binDir / (libraryPrefix + baseName + ".lib")).string());
        }
        linkOpts.extraArgs.push_back("--allow-multiple-definition");
    } else {
        if (!sharedLibrary) {
            const fs::path crt1 = target.libDir / "crt1.o";
            if (fs::is_regular_file(crt1, ec)) linkOpts.preObjects.push_back(crt1);
        }
        const fs::path crti = target.libDir / "crti.o";
        if (fs::is_regular_file(crti, ec)) linkOpts.preObjects.push_back(crti);
        const fs::path crtn = target.libDir / "crtn.o";
        if (fs::is_regular_file(crtn, ec)) linkOpts.postObjects.push_back(crtn);
        linkOpts.libraries = {"c++", "c++abi", "unwind", "unwind-" + target.arch,
                              target.builtinsLib, "lzma", "ucontext", "c", "m"};
        if (sharedLibrary) {
            linkOpts.extraArgs.push_back("-shared");
        } else {
            linkOpts.extraArgs.push_back("-static");
        }
        linkOpts.extraArgs.push_back("--gc-sections");
        linkOpts.extraArgs.push_back("--allow-multiple-definition");
    }

    auto linkResult = Elica::Features::linkWithLld(linkOpts);
    for (const auto &d : linkResult.diagnostics)
        Elica::Core::printDiagnostic(d, cerr);
    if (!linkResult.ok) {
        delete project;
        cout.flush();
        cerr.flush();
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 1);
#else
        return 1;
#endif
    }
    if (sharedLibrary && !writeExportHeaders(genDir, binDir, baseName)) {
        cerr << "[Elica][lib] cannot write export headers\n";
        delete project;
        return 1;
    }
    delete project;
    cout.flush();
    cerr.flush();
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#else
    return 0;
#endif
}
int main(int argc, char* argv[]) {
    vector<string> args(argv, argv + argc);

#ifdef ELICA_WITH_CLANG
    if (args.size() >= 4 && args[1] == "--clang-worker")
        return Elica::Features::runClangWorker(args[2], args[3]);
#endif

    // version
    if (args.size() >= 2  && (args[1] == "-v" || args[1] == "--version")) {
        return version();
    }

    // help
    if (args.size() == 1 || (args.size() >= 2  && (args[1] == "-h" || args[1] == "--help"))) {
        return help();
    }

    // other commands
    if (args.size() > 1) {
        string command = args[1];

        if (command == "project") {
            string rootPath = "";
            string projectName = "";
            string versionStr = "";

            for (size_t i = 2; i < args.size(); i++) {
                if (args[i] == "-v"  && i + 1 < args.size()) {
                    versionStr = args[++i];
                } else if (rootPath.empty()) {
                    rootPath = args[i];
                } else if (projectName.empty()) {
                    projectName = args[i];
                }
            }

            if (!rootPath.empty()  && !projectName.empty()) {
                if (!versionStr.empty()) {
                    return project(rootPath, projectName, versionStr);
                } else {
                    return project(rootPath, projectName);
                }
            } else {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"project\","
                     << " try elica --help or elica -h to get more info.\n";
                return 1;
            }
        } 
        else if (command == "env") {
            if (args.size() == 3) {
                return activateEnv(args[2]);
            } else {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"env\","
                     << " try elica --help or elica -h to get more info.\n";  
                return 1;             
            }
        } 
        else if (command == "run") {
            if (args.size() < 3) {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"run\","
                     << " try elica --help or elica -h to get more info.\n";
                return 1;
            }
            string projectPath = args[2];
            string target;
            for (size_t i = 3; i < args.size(); ++i) {
                if ((args[i] == "--target" || args[i] == "-t") && i + 1 < args.size()) {
                    target = args[++i];
                } else if (args[i].rfind("--target=", 0) == 0) {
                    target = args[i].substr(std::string("--target=").size());
                } else {
                    cerr << "[Elica][ERROR]: Unknown argument '" << args[i]
                         << "' for command \"run\".\n";
                    return 1;
                }
            }
            return runProject(projectPath, target);
        }
        else if (command == "build" || command == "release" || command == "compile") {
            if (args.size() < 3) {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"" << command
                     << "\", try elica --help or elica -h to get more info.\n";
                return 1;
            }
            string projectPath = args[2];
            string target;
            for (size_t i = 3; i < args.size(); ++i) {
                if ((args[i] == "--target" || args[i] == "-t") && i + 1 < args.size()) {
                    target = args[++i];
                } else if (args[i].rfind("--target=", 0) == 0) {
                    target = args[i].substr(std::string("--target=").size());
                } else {
                    cerr << "[Elica][ERROR]: Unknown argument '" << args[i]
                         << "' for command \"" << command << "\".\n";
                    return 1;
                }
            }
            // build = fast/unoptimized test build; release/compile = -O3 + NDEBUG.
            return compileProject(projectPath, target, command != "build");
        }
        else if (command == "emit" || command == "codegen") {
            if (args.size() != 3) {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"" << command
                     << "\", try elica --help or elica -h to get more info.\n";
                return 1;
            }
            return dev(args[2], true);
        }
        else if (command == "api") {
            if (args.size() == 3) return ideApi(args[2]);
            cerr << "[Elica][ERROR]: Invalid arguments for command \"api\".\n";
            return 1;
        }
        else if (command == "check") {
            if (args.size() == 3) return checkFile(args[2]);
            if (args.size() == 4 && (args[3] == "--json" || args[3] == "-j" || args[3] == "--api"))
                return ideApi(args[2]);
            cerr << "[Elica][ERROR]: Invalid arguments for command \"check\","
                 << " try elica --help or elica -h to get more info.\n";
            return 1;
        } else if (command == "module" || command == "lib") {
            if (args.size() < 3) {
                cerr << "[Elica][ERROR]: Missing project path for command \"" << command
                     << "\", try elica --help or elica -h to get more info.\n";
                return 1;
            }
            string projectPath = args[2];
            string target;
            bool badArgs = false;
            for (size_t i = 3; i < args.size(); ++i) {
                if ((args[i] == "--target" || args[i] == "-t") && i + 1 < args.size()) {
                    target = args[++i];
                } else if (args[i].rfind("--target=", 0) == 0) {
                    target = args[i].substr(std::string("--target=").size());
                } else {
                    cerr << "[Elica][ERROR]: Unknown argument '" << args[i]
                         << "' for command \"" << command << "\".\n";
                    badArgs = true;
                    break;
                }
            }
            if (badArgs) return 1;
            if (command == "module")
                return createElyModule(projectPath, target);
            return createNativeLib(projectPath, target);
        } else if (command == "dev") {
            if (args.size() == 3) {
                return dev(args[2]);
            } else {
                cerr << "[Elica][ERROR]: Invalid arguments for command \"dev\","
                     << " try elica --help or elica -h to get more info.\n";
                return 1; 
            }
        }
    }

    cerr << "[Elica][ERROR]: Unknown command. Try elica --help.\n";
    return 1;
}
