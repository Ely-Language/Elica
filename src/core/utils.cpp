#include "core/utils.h"

#include "lexer/lexer.h"

#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef ERROR
#undef WARN
#else
#include <unistd.h>
#endif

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
                        << "    \"enter\": \"main.ely\",\n"
                        << "    \"language\": {\n"
                        << "        \"c\": \"17\",\n"
                        << "        \"cpp\": \"20\"\n"
                        << "    },\n"
                        << "    \"requirements\": {\n"
                        << "        \"file\": \"\",\n"
                        << "        \"json\": \"1.0.0\"\n"
                        << "    },\n"
                        << "    \"target\": \"native\",\n"
                        << "    \"targets\": {\n"
                        << "        \"windows-x64\": {\n"
                        << "            \"os\": \"windows\",\n"
                        << "            \"arch\": \"x86_64\",\n"
                        << "            \"triple\": \"x86_64-w64-mingw32\",\n"
                        << "            \"libSuffix\": \".dll\"\n"
                        << "        },\n"
                        << "        \"linux-x64\": {\n"
                        << "            \"os\": \"linux\",\n"
                        << "            \"arch\": \"x86_64\",\n"
                        << "            \"triple\": \"x86_64-linux-gnu\",\n"
                        << "            \"libSuffix\": \".so\"\n"
                        << "        }\n"
                        << "    }\n"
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

namespace {

fs::path executablePathImpl() {
    std::error_code ec;
#ifdef _WIN32
    std::wstring buf;
    buf.resize(32768);
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n > 0 && n < buf.size()) {
        buf.resize(n);
        return fs::path(buf);
    }
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return fs::path(buf);
    }
#endif
    return fs::current_path(ec);
}

} // namespace

fs::path Elica::Core::getExecutablePath() {
    std::error_code ec;
    fs::path p = executablePathImpl();
    fs::path canon = fs::weakly_canonical(p, ec);
    return ec ? p : canon;
}

fs::path Elica::Core::getCompilerRoot() {
    fs::path dir = getExecutablePath().parent_path();
    if (dir.filename() == "bin" || dir.filename() == "build")
        return dir.parent_path();
    return dir;
}

std::vector<fs::path> Elica::Core::getRuntimeIncludeDirs() {
    const fs::path root = getCompilerRoot();
    const std::vector<fs::path> candidates = {
        // Preferred vendor tree: <compiler>/runtime/elysquare/...
        root / "runtime" / "elysquare" / "lowcode" / "include",
        root / "runtime" / "elysquare" / "backend" / "include",
        root / "runtime" / "elysquare" / "external" / "boost_context" / "include",
        root / "runtime" / "elysquare",
        // Directly copied runtime tree: <compiler>/runtime/...
        root / "runtime" / "include",
        root / "runtime" / "lowcode" / "include",
        root / "runtime" / "backend" / "include",
        root / "runtime",
        // Bundled C++ standard library (libc++ / libstdc++ headers)
        root / "toolchain" / "libcxx" / "include",
        root / "toolchain" / "libc++" / "include",
        root / "libcxx" / "include",
        // Compiler-adjacent lowcode/backend tree (useful during development)
        root / "lowcode" / "include",
        root / "backend" / "include",
    };
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto &c : candidates) {
        if (fs::is_directory(c, ec) && !ec) {
            auto canon = fs::weakly_canonical(c, ec);
            fs::path p = ec ? c : canon;
            bool dup = false;
            for (const auto &x : out) if (x == p) { dup = true; break; }
            if (!dup) out.push_back(p);
        }
    }
    return out;
}

fs::path Elica::Core::getGlobalModulesDir() {
    return getCompilerRoot() / "modules";
}

std::string Elica::Core::getHostTargetName() {
    std::string os;
#if defined(_WIN32)
    os = "windows";
#elif defined(__APPLE__)
    os = "macos";
#else
    os = "linux";
#endif
    std::string arch;
#if defined(_M_X64) || defined(__x86_64__) || defined(__amd64__)
    arch = "x86_64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    arch = "arm64";
#elif defined(_M_IX86) || defined(__i386__)
    arch = "x86";
#elif defined(__arm__)
    arch = "arm";
#else
    arch = "unknown";
#endif
    if (arch == "x86_64") arch = "x64";
    return os + "-" + arch;
}