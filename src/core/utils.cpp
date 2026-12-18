#include "core/utils.h"

#include "lexer/lexer.h"

#include <fstream>

using namespace std;

bool Elica::Core::createProject(string rootPath, const string &projectName, const string &version) {
    if (rootPath.empty() || projectName.empty()) {
        printDiagnostic(Diagnostic(Diagnostic::ERROR, fs::path(rootPath),
                                   0, "project root and name must not be empty"), cerr);
        return false;
    }
    if (projectName.find('/') != string::npos || projectName.find('\\') != string::npos ||
        projectName == "." || projectName == "..") {
        printDiagnostic(Diagnostic(Diagnostic::ERROR, fs::path(rootPath),
                                   0, "invalid project name: '" + projectName + "'"), cerr);
        return false;
    }

    fs::path root = rootPath;
    std::error_code ec;
    fs::path newRoot = root / projectName;
    if (!fs::exists(newRoot, ec)) {
        if (!fs::create_directories(newRoot, ec)) {
            printDiagnostic(Diagnostic(Diagnostic::ERROR, newRoot, 0,
                                       "cannot create project directory: " + ec.message()), cerr);
            return false;
        }
    } else if (!fs::is_directory(newRoot, ec)) {
        printDiagnostic(Diagnostic(Diagnostic::ERROR, newRoot, 0,
                                   "project path exists but is not a directory"), cerr);
        return false;
    }
    root = newRoot;

    try {
        for (const char *sub : {"modules", "elica", "bin", "_compilation"}) {
            if (!fs::exists(root / sub, ec)) {
                if (!fs::create_directory(root / sub, ec)) {
                    printDiagnostic(Diagnostic(Diagnostic::ERROR, root / sub, 0,
                                               "cannot create project subdirectory '" +
                                               string(sub) + "': " + ec.message()), cerr);
                    return false;
                }
            } else if (!fs::is_directory(root / sub, ec)) {
                printDiagnostic(Diagnostic(Diagnostic::ERROR, root / sub, 0,
                                           "path '" + string(sub) +
                                           "' exists but is not a directory"), cerr);
                return false;
            }
        }

        // manager.json
        fs::path manager = root / "manager.json";
        if (!fs::exists(manager, ec)) {
            ofstream managerFile(manager);
            if (!managerFile.is_open()) {
                printDiagnostic(Diagnostic(Diagnostic::ERROR, manager, 0,
                                           "cannot write manager.json"), cerr);
                return false;
            }
            managerFile << "{\n"
                        << "    \"project\": \"" << projectName << "\",\n"
                        << "    \"version\": \"" << version << "\",\n"
                        << "    \"enter\": \"main.ely\"\n"
                        << "}\n";
            if (!managerFile) {
                printDiagnostic(Diagnostic(Diagnostic::ERROR, manager, 0,
                                           "failed while writing manager.json"), cerr);
                return false;
            }
        }

        // main.ely
        fs::path main = root / "main.ely";
        if (!fs::exists(main, ec)) {
            ofstream mainFile(main);
            if (!mainFile.is_open()) {
                printDiagnostic(Diagnostic(Diagnostic::ERROR, main, 0,
                                           "cannot write main.ely"), cerr);
                return false;
            }
            mainFile << "int func main() {\n"
                     << "   console.print(\"Hello, World!\");\n"
                     << "}\n";
            if (!mainFile) {
                printDiagnostic(Diagnostic(Diagnostic::ERROR, main, 0,
                                           "failed while writing main.ely"), cerr);
                return false;
            }
        }

        return true;
    } catch (const exception &e) {
        printDiagnostic(Diagnostic(Diagnostic::ERROR, root, 0,
                                   string("failed to create project structure: ") + e.what()), cerr);
        return false;
    }
}

vector<Elica::Core::Error> Elica::Core::checkFileForIDE(const fs::path &root) {
    vector<Elica::Core::Error> result;
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_regular_file(root, ec)) {
        result.emplace_back(0, 0, root, "file does not exist or is not a regular file");
        return result;
    }

    ifstream in(root, ios::binary);
    if (!in.is_open()) {
        result.emplace_back(0, 0, root, "cannot open file for reading");
        return result;
    }
    ostringstream buffer;
    buffer << in.rdbuf();
    const string source = buffer.str();

    const string ext = root.extension().string();
    Lexer::LexerLanguage lang = Lexer::LexerLanguage::ELY;
    if (ext == ".c") lang = Lexer::LexerLanguage::C;
    else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" ||
             ext == ".h" || ext == ".hpp") lang = Lexer::LexerLanguage::CPP;
    else if (ext != ".ely" && ext != ".elyc") {
        result.emplace_back(0, 0, root, "unsupported source extension: '" + ext + "'");
        return result;
    }

    Lexer::Lexer lex(source, lang);
    lex.setSourceFile(root);
    lex.tokenize();
    for (const auto &d : lex.getDiagnostics()) {
        result.push_back(d);
    }
    return result;
}