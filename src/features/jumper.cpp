// SPDX-License-Identifier: MIT
#include "features/jumper.h"
#include "features/protected_regions.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <sstream>

#include "core/collector.h"
#include "nlohmann/json.hpp"

// #define DEBUG

using namespace std;
namespace fs = filesystem;

namespace Elica::Core {
    class Project;
}

namespace Elica::Features::Preprocess::Jumping {

namespace {

bool isIdentChar(char c) {
    return isalnum(static_cast<unsigned char>(c)) || c == '_';
}

string trimCopy(const string &s) {
    size_t start = 0;
    size_t end = s.size();
    while (start < end && isspace(static_cast<unsigned char>(s[start]))) start++;
    while (end > start && isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

vector<string> splitDots(const string &s) {
    vector<string> parts;
    string cur;
    for (char c : s) {
        if (c == '.') {
            if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

bool isElyFile(const fs::path &p) {
    const auto ext = p.extension().string();
    return ext == ".ely" || ext == ".elyc";
}

bool isCppSource(const fs::path &p) {
    const auto ext = p.extension().string();
    return ext == ".cpp" || ext == ".cc" || ext == ".cxx";
}

bool isCSource(const fs::path &p) {
    return p.extension() == ".c";
}

bool isHeader(const fs::path &p) {
    const auto ext = p.extension().string();
    return ext == ".h" || ext == ".hpp";
}

} // namespace

Jumper::Jumper(::Elica::Core::Project &proj) : project(proj) {}

// ---------------------------------------------------------------
// File registration & recursion
// ---------------------------------------------------------------

bool Jumper::addFileIfNew(const fs::path &file) {
    cout << "Adding file: \"" << file << "\" if it's new... ";
    std::error_code ec;
    const fs::path normalized = fs::weakly_canonical(file, ec);
    if (ec) return false;
    if (visited.count(normalized)) return false;
    visited.insert(normalized);

    const auto ext = file.extension().string();
    cout << "matching extention: " << ext << endl;

    if (ext == ".ely") {
        project.addFile(file, ::Elica::Core::FileType::ELY);
    } else if (ext == ".elyc") {
        project.addFile(file, ::Elica::Core::FileType::ELYC);
    } else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx") {
        project.addFile(file, ::Elica::Core::FileType::CPP);
    } else if (ext == ".c") {
        project.addFile(file, ::Elica::Core::FileType::C);
    } else if (ext == ".h") {
        project.addFile(file, ::Elica::Core::FileType::H);
    } else if (ext == ".hpp") {
        project.addFile(file, ::Elica::Core::FileType::HPP);
    } else {
        return false;
    }

    cout << "visiting: " << file << endl;
    return visitFile(file);
}

bool Jumper::visitFile(const fs::path &file) {
    const string source = project.getRawFile(file);
    if (source.empty()) return false;
    cout << "scanning file imports..." << endl;
    scanImports(file, source);
    return true;
}

// ---------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------

void Jumper::scanImports(const fs::path &file, const string &source) {
    cout << "regions scan..." << endl;
    const auto regions = ProtectedRegions::scan(source);
    vector<string> originals;
    cout << "masking..." << endl;
    const string masked = ProtectedRegions::mask(source, regions, originals);

    if (isCppSource(file) || isCSource(file) || isHeader(file)) {
        cout << "scanning includes..." << endl;
        // C/C++: only #include (no cppCode/cCode inside these files).
        scanIncludes(masked, originals, file);
        return;
    }

    if (isElyFile(file)) {
        cout << "scanning usings..." << endl;
        // Ely: `using` in the masked body.
        scanUsings(masked, originals, file);

        // #include only lives inside cppCode/cCode blocks.
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            const auto &r = regions[idx];
            if (r.kind != ProtectedRegion::CPP_CODE &&
                r.kind != ProtectedRegion::C_CODE) {
                continue;
            }
            // Re-mask the block to strip embedded strings/comments.
            const auto subRegions = ProtectedRegions::scan(originals[idx]);
            vector<string> subOriginals;
            const string subMasked =
                ProtectedRegions::mask(originals[idx], subRegions, subOriginals);
            cout << "scanning external includes from Ely..." << endl; 
            scanIncludes(subMasked, subOriginals, file);
        }
    }
}

static string unmaskProtected(const string &masked, const vector<string> &originals) {
    string out;
    for (size_t i = 0; i < masked.size();) {
        if (masked[i] == '\x01') {
            size_t j = masked.find('\x01', i + 1);
            if (j != string::npos) {
                try {
                    size_t idx = stoul(masked.substr(i + 1, j - i - 1));
                    if (idx < originals.size()) {
                        out += originals[idx];
                        i = j + 1;
                        continue;
                    }
                } catch (...) {}
            }
        }
        out += masked[i++];
    }
    return out;
}

static bool markerValueAt(const string &masked, size_t pos, const vector<string> &originals,
                          string &value, size_t &endPos) {
    if (pos >= masked.size() || masked[pos] != '\x01') return false;
    size_t j = masked.find('\x01', pos + 1);
    if (j == string::npos) return false;
    try {
        size_t idx = stoul(masked.substr(pos + 1, j - pos - 1));
        if (idx >= originals.size()) return false;
        value = originals[idx];
        endPos = j + 1;
        return true;
    } catch (...) { return false; }
}

void Jumper::scanIncludes(const string &masked, const vector<string> &originals,
                          const fs::path &fromFile) {
    size_t pos = 0;
    while ((pos = masked.find("#include", pos)) != string::npos) {
        size_t p = pos + 8;
        while (p < masked.size() && isspace(static_cast<unsigned char>(masked[p]))) p++;
        if (p >= masked.size()) break;

        const char opener = masked[p];

        // A quoted include was masked by ProtectedRegions. Restore it instead
        // of trying to parse \x01N\x01 as a path.
        if (opener == '\x01') {
            string original;
            size_t endPos = p;
            if (markerValueAt(masked, p, originals, original, endPos) &&
                original.size() >= 2 && original.front() == '"' && original.back() == '"') {
                handleInclude(original.substr(1, original.size() - 2), fromFile);
                pos = endPos;
                continue;
            }
        }

        // #include "local.h"
        if (opener == '"') {
#ifdef DEBUG
            cout << "found a locale include" << endl;
#endif
            const size_t end = masked.find('"', p + 1);
            if (end != string::npos) {
                handleInclude(masked.substr(p + 1, end - p - 1), fromFile);
                pos = end + 1;
                continue;
            } else {
                project.pushError(::Elica::Core::Error(0, 0, fromFile,
                    "malformed #include: missing closing '\"'"));
            }
        }

        // #include <system.h> — try to resolve locally, then via the
        // toolchain (stdlib; resolution only, no recursion into stdlib).
        if (opener == '<') {
#ifdef DEBUG
            cout << "found an system header" << endl;
#endif
            const size_t end = masked.find('>', p + 1);
            if (end != string::npos) {
                const string target = masked.substr(p + 1, end - p - 1);
                fs::path candidate = fromFile.parent_path() / target;
                if (!fs::exists(candidate)) {
                    candidate = project.getRootDir() / target;
                }
                if (fs::exists(candidate) && fs::is_regular_file(candidate)) {
                    addFileIfNew(candidate);
                } else {
                    const auto &cfg = project.getConfig();
                    if (!toolchain) {
                        toolchain = std::make_unique<Elica::Features::Toolchain>(
                            cfg.compilerPath, cfg.compilerType, cfg.target);
                    }
                    const auto lang =
                        (fromFile.extension() == ".c")
                            ? ::Elica::Lexer::LexerLanguage::C
                            : ::Elica::Lexer::LexerLanguage::CPP;
                    fs::path sys = toolchain->resolveInclude(target, lang);
                    if (!sys.empty()) {
                        project.addExternalInclude(sys);
                        project.getExternalIndex().indexHeader(sys);
                    } else {
                        project.pushError(::Elica::Core::Error(0, 0, fromFile,
                            "Cannot resolve system include: <" + target + ">"));
                    }
                }
                pos = end + 1;
                continue;
            } else {
                project.pushError(::Elica::Core::Error(0, 0, fromFile,
                    "malformed #include: missing closing '>'"));
            }
        }

        pos += 8;
    }
#ifdef DEBUG
    cout << "here we are at the end of includes scan" << endl;
#endif
}

void Jumper::scanUsings(const string &masked, const vector<string> &originals,
                        const fs::path &fromFile) {
    size_t pos = 0;
    while ((pos = masked.find("using", pos)) != string::npos) {
        const bool leftOk  = (pos == 0) || !isIdentChar(masked[pos - 1]);
        const size_t after = pos + 5;
        const bool rightOk = (after >= masked.size()) || !isIdentChar(masked[after]);
        if (!leftOk || !rightOk) { pos += 5; continue; }

        const size_t semi = masked.find(';', after);
        if (semi == string::npos) { pos += 5; continue; }

        const string target = trimCopy(unmaskProtected(
            masked.substr(after, semi - after), originals));
        if (!target.empty()) handleUsing(target, fromFile);
        pos = semi + 1;
    }
}

// ---------------------------------------------------------------
// #include resolution
// ---------------------------------------------------------------

bool Jumper::handleInclude(const string &target, const fs::path &fromFile) {
    if (target.empty()) {
        project.pushError(::Elica::Core::Error(0, 0, fromFile,
            "Empty #include target"));
        return false;
    }

    // 1. relative to current file
    fs::path candidate = fromFile.parent_path() / target;
    
    // 2. relative to project root
    if (!fs::exists(candidate)) {
        candidate = project.getRootDir() / target;
        if (!fs::exists(candidate)) {
            project.pushError(::Elica::Core::Error(0, 0, fromFile,
                "Cannot resolve #include: \"" + target + "\""));
            return false;
        }
    }

    if (!fs::is_regular_file(candidate)) {
        project.pushError(::Elica::Core::Error(0, 0, fromFile,
            "#include target is not a regular file: \"" + target + "\""));
        return false;
    }
    return addFileIfNew(candidate);
}

// ---------------------------------------------------------------
// using resolution
// ---------------------------------------------------------------

bool Jumper::handleUsing(const string &target, const fs::path &fromFile) {
    if (target.empty()) return false;

    // using "folder/file";  |  using 'folder/file';
    const char first = target.front();
    if (first == '"' || first == '\'') {
        const char quote = first;
        const size_t end = target.find(quote, 1);
        if (end == string::npos) {
            project.pushError(::Elica::Core::Error(0, 0, fromFile,
                "Malformed using path: " + target));
            return false;
        }
        const string path = target.substr(1, end - 1);

        // 1. relative to current file
        fs::path candidate = fromFile.parent_path() / path;
        if (!fs::exists(candidate)) {
            // 2. relative to project root
            candidate = project.getRootDir() / path;
            if (!fs::exists(candidate)) {
                project.pushError(::Elica::Core::Error(0, 0, fromFile,
                    "Cannot resolve using path: \"" + path + "\""));
                return false;
            }
        }

        if (fs::is_regular_file(candidate)) {
            return addFileIfNew(candidate);
        }
        if (fs::is_directory(candidate)) {
            return loadModuleFiles(candidate, "", fromFile);
        }
        project.pushError(::Elica::Core::Error(0, 0, fromFile,
            "using path is not a file or directory: \"" + path + "\""));
        return false;
    }

    // using module;  |  using module.submodule;
    const auto parts = splitDots(target);
    if (parts.empty()) {
        project.pushError(::Elica::Core::Error(0, 0, fromFile,
            "Malformed using target: '" + target + "'"));
        return false;
    }
    if (parts.size() > 2) {
        project.pushError(::Elica::Core::Error(0, 0, fromFile,
            "using target has too many components: '" + target + "'"));
        return false;
    }

    const string &moduleName = parts[0];
    const string subKey = (parts.size() > 1) ? parts[1] : "";

    const fs::path moduleDir = resolveModuleDir(moduleName, fromFile);
    if (!moduleDir.empty()) {
        return loadModuleFiles(moduleDir, subKey, fromFile);
    }

    // Fallback for `using io;` inside console.elyc (F5 case):
    // a sibling file in the same directory.
    const fs::path base = fromFile.parent_path();
    const fs::path fallbackCandidates[] = {
        base / (moduleName + ".ely"),
        base / (moduleName + ".elyc"),
        base / moduleName,
    };
    for (const auto &cand : fallbackCandidates) {
        if (fs::exists(cand) && fs::is_regular_file(cand)) {
            return addFileIfNew(cand);
        }
    }

    project.pushError(::Elica::Core::Error(0, 0, fromFile,
        "Module not found: " + moduleName));
    return false;
}

fs::path Jumper::resolveModuleDir(const string &moduleName,
                                    const fs::path &fromFile) {
    // 1. modules/ at project root
    const fs::path local = project.getRootDir() / "modules" / moduleName;
    if (fs::exists(local) && fs::is_directory(local)) return local;

    // 1.5. compiler-global modules/ (libely, IO, package-manager installs)
    const fs::path global = Elica::Core::getGlobalModulesDir() / moduleName;
    if (fs::exists(global) && fs::is_directory(global)) return global;

    // 2. walk-up from the current file (any ancestor's modules/<name>)
    fs::path walker = fromFile.parent_path();
    while (!walker.empty()) {
        const fs::path candidate = walker / "modules" / moduleName;
        if (fs::exists(candidate) && fs::is_directory(candidate)) return candidate;
        if (!walker.has_parent_path() || walker.parent_path() == walker) break;
        walker = walker.parent_path();
    }

    return {};
}

bool Jumper::loadModuleFiles(const fs::path &moduleDir,
                               const string &subKey,
                               const fs::path &fromFile) {
    const fs::path manifest = moduleDir / "module.json";
    std::error_code ec;
    if (!fs::exists(manifest, ec) || !fs::is_regular_file(manifest, ec)) {
        project.pushError(::Elica::Core::Error(0, 0, manifest,
            "module.json missing or not a regular file in " + moduleDir.string()));
        return false;
    }

    try {
        ifstream in(manifest);
        if (!in.is_open()) {
            project.pushError(::Elica::Core::Error(0, 0, manifest,
                "cannot open module.json for reading"));
            return false;
        }
        nlohmann::json j;
        in >> j;
        if (!j.is_object()) {
            project.pushError(::Elica::Core::Error(0, 0, manifest,
                "module.json must contain a JSON object"));
            return false;
        }

        vector<string> filesToAdd;

        auto addEntry = [&](const nlohmann::json &v) -> bool {
            if (v.is_string()) {
                if (v.get<string>().empty()) return false;
                filesToAdd.push_back(v.get<string>());
                return true;
            }
            if (v.is_array()) {
                for (const auto &s : v) {
                    if (!s.is_string() || s.get<string>().empty()) return false;
                    filesToAdd.push_back(s.get<string>());
                }
                return true;
            }
            return false;
        };

        // Legacy shape: { "sources": [...], ... }
        if (j.contains("sources")) {
            if (!addEntry(j["sources"])) {
                project.pushError(::Elica::Core::Error(0, 0, manifest,
                    "\"sources\" must be a string or array of non-empty strings"));
                return false;
            }
        }

        // desdoc shape: named keys + "*"
        if (!subKey.empty()) {
            if (!j.contains(subKey)) {
                project.pushError(::Elica::Core::Error(0, 0, manifest,
                    "module.json has no entry for \"" + subKey + "\""));
                return false;
            }
            if (!addEntry(j[subKey])) {
                project.pushError(::Elica::Core::Error(0, 0, manifest,
                    "entry \"" + subKey + "\" must be a string or array of non-empty strings"));
                return false;
            }
        } else {
            if (j.contains("*")) {
                if (!j["*"].is_array() || !addEntry(j["*"])) {
                    project.pushError(::Elica::Core::Error(0, 0, manifest,
                        "\"*\" must be an array of non-empty strings"));
                    return false;
                }
            } else if (filesToAdd.empty()) {
                // Fallback: every .elyc / .ely in the module directory.
                for (const auto &entry : fs::directory_iterator(moduleDir, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    const auto ext = entry.path().extension().string();
                    if (ext == ".elyc" || ext == ".ely") {
                        filesToAdd.push_back(entry.path().filename().string());
                    }
                }
            }
        }

        if (filesToAdd.empty()) {
            project.pushError(::Elica::Core::Error(0, 0, manifest,
                "module.json resolves no source files for " +
                (subKey.empty() ? string("*") : ("\"" + subKey + "\""))));
            return false;
        }

        bool ok = false;
        for (const auto &fname : filesToAdd) {
            const fs::path full = (moduleDir / fname).lexically_normal();
            const fs::path rel = fs::relative(full, moduleDir.lexically_normal(), ec);
            if (ec || (!rel.empty() && *rel.begin() == "..")) {
                project.pushError(::Elica::Core::Error(0, 0, manifest,
                    "module file escapes module directory: " + fname));
                continue;
            }
            if (fs::exists(full, ec) && fs::is_regular_file(full, ec)) {
                addFileIfNew(full);
                ok = true;
            } else {
                project.pushError(::Elica::Core::Error(0, 0, manifest,
                    "Module file not found or not a regular file: " + fname));
            }
        }
        return ok;
    } catch (const nlohmann::json::exception &e) {
        project.pushError(::Elica::Core::Error(0, 0, manifest,
            string("Failed to parse module.json: ") + e.what()));
        return false;
    } catch (const std::exception &e) {
        project.pushError(::Elica::Core::Error(0, 0, manifest,
            string("Failed to load module.json: ") + e.what()));
        return false;
    }
}

// ---------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------

bool Jumper::jumpFrom(const fs::path &entry) {
    std::error_code e;
    if (!fs::exists(entry, e)) {
        project.pushError(::Elica::Core::Error(0, 0, entry,
            "Entry file not found"));
        return false;
    }
    if (!fs::is_regular_file(entry, e)) {
        project.pushError(::Elica::Core::Error(0, 0, entry,
            "Entry path is not a regular file"));
        return false;
    }
    std::error_code ec;
    const fs::path normalized = fs::weakly_canonical(entry, ec);
#ifdef DEBUG
	cout<<"Normalized path is "<< normalized << endl;
#endif
    if (!ec && visited.count(normalized)) {
#ifdef DEBUG
        cout << "(!ec && visited.count(normalized)) = true." << endl;
#endif
        return true;
    }
    addFileIfNew(entry);
    collectRuntimeCodebase();
    return true;
}

// Include the compiler-adjacent ElySquare runtime in the project codebase.
// Runtime files are kept in dedicated runtimeSource/Header lists: they are
// consumed by codegen/linking, not re-parsed as user native modules.
void Jumper::collectRuntimeCodebase() {
    std::error_code ec;
    fs::path root = Elica::Core::getCompilerRoot() / "runtime" / "elysquare";
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        root = Elica::Core::getCompilerRoot() / "runtime";
        if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return;
        cerr << "runtime not found" << endl;
    }
    std::vector<fs::path> headers, sources;
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const fs::path p = entry.path();
        // Skip VCS metadata if the runtime was copied as a nested repo.
        const std::string rel = fs::relative(p, root, ec).generic_string();
        if (ec || rel.rfind(".git/", 0) == 0) continue;
        const std::string ext = p.extension().string();
        if (ext == ".h" || ext == ".hpp") headers.push_back(p);
        else if (ext == ".c" || ext == ".cpp" || ext == ".cc" || ext == ".cxx")
            sources.push_back(p);
    }
    std::sort(headers.begin(), headers.end());
    std::sort(sources.begin(), sources.end());
    std::error_code relEc;
    for (const auto &p : headers) {
        project.addRuntimeFile(p, true);
        cout << "  runtime header: "
             << fs::relative(p, root, relEc).generic_string() << "\n";
    }
    for (const auto &p : sources) {
        project.addRuntimeFile(p, false);
        cout << "  runtime source: "
             << fs::relative(p, root, relEc).generic_string() << "\n";
    }
}

bool Jumper::jumpAll() {
    const auto &entry = project.getConfig().entry;
#ifdef DEBUG
    cout << "Config recieved" << endl;
#endif
    if (entry.empty()) {
        project.pushError(::Elica::Core::Error(0, 0, project.getRootDir(),
        "manager.json has no \"enter\" field"));
        return false;
    }
#ifdef DEBUG
    cout <<"Jumping from entry..." << endl;
#endif
    bool jumpingResult = jumpFrom(entry);
    cout << "jumping finished with result: " << jumpingResult << endl; 
    return jumpingResult;
}

}