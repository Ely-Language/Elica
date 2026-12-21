#include "core/collector.h"

using namespace std;

namespace Elica::Core {

Project::Project(fs::path root_dir) : rootDir(move(root_dir)) {
    this->errors.clear();
    this->elySourceFiles.clear();
    this->nativeHeaderFiles.clear();
    this->nativeSourceFiles.clear();
    this->runtimeSourceFiles.clear();
    this->runtimeHeaderFiles.clear();
    this->externalLibs.clear();
}

static void projectError(Project &p, const fs::path &file, const std::string &msg,
                         size_t line = 0, size_t column = 0) {
    p.pushError(::Elica::Core::Diagnostic(::Elica::Core::Diagnostic::ERROR, file, line, msg,
                                          column ? column : 1));
}

bool Project::loadConfig() {
    const fs::path managerPath = this->rootDir / "manager.json";

    std::error_code ec;
    if (!fs::exists(this->rootDir, ec) || !fs::is_directory(this->rootDir, ec)) {
        projectError(*this, managerPath,
                     "project root does not exist or is not a directory: " +
                     this->rootDir.string());
        return false;
    }
    if (!fs::exists(managerPath, ec)) {
        projectError(*this, managerPath, "manager.json not found in project root");
        return false;
    }
    if (!fs::is_regular_file(managerPath, ec)) {
        projectError(*this, managerPath, "manager.json is not a regular file");
        return false;
    }

    try {
        ifstream file(managerPath);
        if (!file.is_open()) {
            projectError(*this, managerPath, "cannot open manager.json for reading");
            return false;
        }
        nlohmann::json j;
        file >> j;

        if (!j.is_object()) {
            projectError(*this, managerPath, "manager.json must contain a JSON object");
            return false;
        }
        if (!j.contains("project") || !j.contains("version") || !j.contains("enter")) {
            projectError(*this, managerPath,
                         "manager.json must have \"project\", \"version\", \"enter\"");
            return false;
        }
        if (!j["project"].is_string() || j["project"].get<string>().empty()) {
            projectError(*this, managerPath, "\"project\" must be a non-empty string");
            return false;
        }
        if (!j["version"].is_string() || j["version"].get<string>().empty()) {
            projectError(*this, managerPath, "\"version\" must be a non-empty string");
            return false;
        }
        if (!j["enter"].is_string() || j["enter"].get<string>().empty()) {
            projectError(*this, managerPath, "\"enter\" must be a non-empty string");
            return false;
        }

        this->config.name = j["project"].get<string>();
        this->config.version = j["version"].get<string>();
        this->config.entry = rootDir / j["enter"].get<string>();

        if (!fs::exists(this->config.entry, ec) ||
            !fs::is_regular_file(this->config.entry, ec)) {
            projectError(*this, managerPath,
                         "\"enter\" file does not exist or is not a regular file: " +
                         this->config.entry.string());
            return false;
        }

        // Structured configuration groups:
        //   "language": { "c": "17", "cpp": "20" }
        //   "compiler": { ... }  (legacy, ignored: resolved from runtime/SSDK)
        this->config.language = LanguageConfig{};
        this->config.compiler = CompilerConfig{};
        this->config.requirements.clear();
        this->config.target.clear();
        this->config.targets.clear();

        auto readVersion = [&](const nlohmann::json &obj, const char *key,
                               std::string &out, const std::string &label,
                               bool &seen) -> bool {
            if (!obj.contains(key)) return true;
            const auto &v = obj[key];
            if (v.is_string()) {
                if (v.get<string>().empty()) {
                    projectError(*this, managerPath,
                                 "\"" + label + "\" must not be empty");
                    return false;
                }
                out = v.get<string>();
                seen = true;
                return true;
            }
            if (v.is_number_integer() || v.is_number_unsigned()) {
                out = std::to_string(v.get<long long>());
                seen = true;
                return true;
            }
            projectError(*this, managerPath,
                         "\"" + label + "\" must be a string or an integer");
            return false;
        };

        if (j.contains("compiler")) {
            if (!j["compiler"].is_object()) {
                projectError(*this, managerPath, "\"compiler\" must be an object");
                return false;
            }
            const auto &c = j["compiler"];
            for (const char *key : {"path", "type"}) {
                if (!c.contains(key)) continue;
                if (!c[key].is_string() || c[key].get<string>().empty()) {
                    projectError(*this, managerPath,
                                 std::string("\"compiler.") + key +
                                 "\" must be a non-empty string");
                    return false;
                }
            }
            if (c.contains("path")) this->config.compiler.path = c["path"].get<string>();
            if (c.contains("type")) this->config.compiler.type = c["type"].get<string>();
        }

        // Canonical `language` object (preferred).
        bool langC = false, langCpp = false;
        if (j.contains("language")) {
            if (!j["language"].is_object()) {
                projectError(*this, managerPath, "\"language\" must be an object");
                return false;
            }
            const auto &lang = j["language"];
            if (!readVersion(lang, "c", this->config.language.c, "language.c", langC))
                return false;
            if (!readVersion(lang, "cpp", this->config.language.cpp, "language.cpp", langCpp))
                return false;
            // tolerate old key names inside the group
            if (!langC && !readVersion(lang, "cVersion", this->config.language.c,
                                       "language.cVersion", langC))
                return false;
            if (!langCpp && !readVersion(lang, "cppVersion", this->config.language.cpp,
                                         "language.cppVersion", langCpp))
                return false;
        }
        // Legacy flat fields.
        if (!langC) {
            if (j.contains("cVersion") &&
                !readVersion(j, "cVersion", this->config.language.c, "cVersion", langC))
                return false;
            else if (!langC && j.contains("c") &&
                     !readVersion(j, "c", this->config.language.c, "c", langC))
                return false;
        }
        if (!langCpp) {
            if (j.contains("cppVersion") &&
                !readVersion(j, "cppVersion", this->config.language.cpp, "cppVersion", langCpp))
                return false;
            else if (!langCpp && j.contains("cpp") &&
                     !readVersion(j, "cpp", this->config.language.cpp, "cpp", langCpp))
                return false;
        }
        // Very old location: inside `compiler`.
        if (j.contains("compiler") && j["compiler"].is_object()) {
            const auto &c = j["compiler"];
            if (!langC && c.contains("cVersion") &&
                !readVersion(c, "cVersion", this->config.language.c,
                             "compiler.cVersion", langC))
                return false;
            if (!langCpp && c.contains("cppVersion") &&
                !readVersion(c, "cppVersion", this->config.language.cpp,
                             "compiler.cppVersion", langCpp))
                return false;
        }

        // Keep compatibility mirrors in sync.
        this->config.compilerPath = this->config.compiler.path;
        this->config.compilerType = this->config.compiler.type;
        this->config.cVersion = this->config.language.c;
        this->config.cppVersion = this->config.language.cpp;

        // Dependency facts for the future package manager.
        // Example: "requirements": { "file": "", "json": "1.0.0" }
        if (j.contains("requirements")) {
            if (!j["requirements"].is_object()) {
                projectError(*this, managerPath,
                             "\"requirements\" must be an object");
                return false;
            }
            for (auto it = j["requirements"].begin(); it != j["requirements"].end(); ++it) {
                if (!it.value().is_string()) {
                    projectError(*this, managerPath,
                                 "\"requirements." + it.key() + "\" must be a string");
                    return false;
                }
                this->config.requirements.emplace_back(it.key(), it.value().get<string>());
            }
        }

        // Build targets: "target" (default) and "targets" (map or name array).
        if (j.contains("target")) {
            if (!j["target"].is_string() || j["target"].get<string>().empty()) {
                projectError(*this, managerPath,
                             "\"target\" must be a non-empty string");
                return false;
            }
            this->config.target = j["target"].get<string>();
        }
        if (j.contains("targets")) {
            const auto &tj = j["targets"];
            auto readTargetField = [&](const nlohmann::json &obj, const char *key,
                                       std::string &out) -> bool {
                if (!obj.contains(key)) return true;
                if (!obj[key].is_string()) {
                    projectError(*this, managerPath,
                                 std::string("\"targets.") + key +
                                 "\" entry must be a string");
                    return false;
                }
                out = obj[key].get<string>();
                return true;
            };
            if (tj.is_object()) {
                for (auto it = tj.begin(); it != tj.end(); ++it) {
                    if (it.key().empty() || !it.value().is_object()) {
                        projectError(*this, managerPath,
                                     "\"targets." + it.key() +
                                     "\" must be a target object");
                        return false;
                    }
                    TargetConfig t;
                    t.name = it.key();
                    const auto &o = it.value();
                    if (!readTargetField(o, "os", t.os)) return false;
                    if (!readTargetField(o, "arch", t.arch)) return false;
                    if (!readTargetField(o, "triple", t.triple)) return false;
                    if (!readTargetField(o, "compiler", t.compiler)) return false;
                    if (!readTargetField(o, "libPrefix", t.libPrefix)) return false;
                    if (!readTargetField(o, "libSuffix", t.libSuffix)) return false;
                    if (!readTargetField(o, "libType", t.libType)) return false;
                    if (!readTargetField(o, "libraryType", t.libType)) return false;
                    this->config.targets.emplace(t.name, std::move(t));
                }
            } else if (tj.is_array()) {
                for (const auto &item : tj) {
                    if (!item.is_string() || item.get<string>().empty()) {
                        projectError(*this, managerPath,
                                     "\"targets\" array entries must be non-empty strings");
                        return false;
                    }
                    TargetConfig t;
                    t.name = item.get<string>();
                    this->config.targets.emplace(t.name, std::move(t));
                }
            } else {
                projectError(*this, managerPath,
                             "\"targets\" must be an object or an array of names");
                return false;
            }
        }

        if (j.contains("libType")) {
            if (!j["libType"].is_string() || j["libType"].get<string>().empty()) {
                projectError(*this, managerPath, "\"libType\" must be a non-empty string");
                return false;
            }
            this->config.libType = j["libType"].get<string>();
        }
        if (j.contains("libraryType")) {
            if (!j["libraryType"].is_string() || j["libraryType"].get<string>().empty()) {
                projectError(*this, managerPath, "\"libraryType\" must be a non-empty string");
                return false;
            }
            this->config.libType = j["libraryType"].get<string>();
        }

        return true;
    } catch (const nlohmann::json::exception &e) {
        projectError(*this, managerPath,
                     std::string("failed to parse manager.json: ") + e.what());
        return false;
    } catch (const exception &e) {
        projectError(*this, managerPath,
                     std::string("failed to load manager.json: ") + e.what());
        return false;
    }
}

fs::path Project::locateModule(const string &moduleName) const {
    // modules/
    fs::path local_module_dir = this->rootDir / "modules" / moduleName;
    if (fs::exists(local_module_dir)  && fs::is_directory(local_module_dir)) {
        return local_module_dir;
    }

    // compiler-global modules (package-manager installed, e.g. libely/IO)
    fs::path global_module_dir = getGlobalModulesDir() / moduleName;
    if (fs::exists(global_module_dir) && fs::is_directory(global_module_dir)) {
        return global_module_dir;
    }

    // fallback
    fs::path parent_dir = this->rootDir.parent_path();
    if (fs::exists(parent_dir)  && fs::is_directory(parent_dir)) {
        for (const auto &entry : fs::directory_iterator(parent_dir)) {
            if (entry.is_directory()  && entry.path() != rootDir) {
                // Проверяем наличие папки modules/<module_name> внутри соседнего проекта
                fs::path candidate = entry.path() / "modules" / moduleName;
                if (fs::exists(candidate)  && fs::is_directory(candidate)) {
                    return candidate;
                }
                // Или если сам соседний проект и есть искомый модуль (совпадает имя папки)
                if (entry.path().filename() == moduleName) {
                    return entry.path();
                }
            }
        }
    }

    return {};
}

bool Project::addLib(const string &moduleName, ModuleInfo &outInfo) {
    outInfo = ModuleInfo{};
    if (moduleName.empty()) {
        projectError(*this, this->rootDir / "module.json",
                     "module name must not be empty");
        return false;
    }
    fs::path module_dir = this->locateModule(moduleName);
    if (module_dir.empty()) {
        projectError(*this, this->rootDir / "modules" / moduleName,
                     "module '" + moduleName +
                     "' not found in local modules/, compiler modules/ or across workspace projects");
        return false;
    }

    fs::path json_path = module_dir / "module.json";
    std::error_code ec;
    if (!fs::exists(json_path, ec)) {
        projectError(*this, json_path,
                     "module '" + moduleName + "' is missing module.json");
        return false;
    }
    if (!fs::is_regular_file(json_path, ec)) {
        projectError(*this, json_path,
                     "module.json is not a regular file");
        return false;
    }

    try {
        ifstream file(json_path);
        if (!file.is_open()) {
            projectError(*this, json_path, "cannot open module.json for reading");
            return false;
        }
        nlohmann::json j;
        file >> j;
        if (!j.is_object()) {
            projectError(*this, json_path, "module.json must contain a JSON object");
            return false;
        }
        if (j.contains("name") && !j["name"].is_string()) {
            projectError(*this, json_path, "\"name\" must be a string");
            return false;
        }
        outInfo.name = j.value("name", moduleName);

        auto readList = [&](const char *key, std::vector<fs::path> &out) -> bool {
            if (!j.contains(key)) return true;
            if (!j[key].is_array()) {
                projectError(*this, json_path,
                             std::string("\"") + key + "\" must be an array of paths");
                return false;
            }
            for (const auto &item : j[key]) {
                if (!item.is_string() || item.get<string>().empty()) {
                    projectError(*this, json_path,
                                 std::string("\"") + key +
                                 "\" entries must be non-empty strings");
                    return false;
                }
                const fs::path full = module_dir / item.get<string>();
                if (!fs::exists(full, ec) || !fs::is_regular_file(full, ec)) {
                    projectError(*this, json_path,
                                 std::string("file listed in \"") + key +
                                 "\" does not exist or is not a regular file: " +
                                 item.get<string>());
                    return false;
                }
                out.push_back(full);
            }
            return true;
        };

        if (!readList("sources", outInfo.elycFiles)) return false;
        if (!readList("headers", outInfo.headerFiles)) return false;
        if (!readList("libraries", outInfo.libraryFiles)) return false;
        return true;
    } catch (const nlohmann::json::exception &e) {
        projectError(*this, json_path,
                     std::string("failed to parse module.json: ") + e.what());
        return false;
    } catch (const exception &e) {
        projectError(*this, json_path,
                     std::string("failed to load module.json: ") + e.what());
        return false;
    }
}

void Project::addRuntimeFile(fs::path path, bool header) {
    auto &into = header ? runtimeHeaderFiles : runtimeSourceFiles;
    for (const auto &existing : into)
        if (existing == path) return;
    into.push_back(std::move(path));
}

void Project::addFile(fs::path path, FileType type) {
    if (type == FileType::ELY || type == FileType::ELYC) {
        this->elySourceFiles.push_back(path);
    } else if (type == FileType::H || type == FileType::HPP) {
        this->nativeHeaderFiles.push_back(path);
    } else if (type == FileType::C || type == FileType ::CPP) { 
        this->nativeSourceFiles.push_back(path);
    } else {
        this->externalLibs.push_back(path);
    }
}

string Project::getRawFile(fs::path filePath) {
    std::error_code ec;
    if (!fs::exists(filePath, ec) || !fs::is_regular_file(filePath, ec)) {
        projectError(*this, filePath,
                     "cannot read file: path does not exist or is not a regular file");
        return string();
    }

    ifstream contentStream(filePath, ios::in | ios::binary);
    if (!contentStream.is_open()) {
        projectError(*this, filePath, "cannot open file for reading");
        return string();
    }

    ostringstream buffer;
    buffer << contentStream.rdbuf();
    return buffer.str();
}

bool Project::collectSources() {
    std::error_code ec;
    if (!fs::exists(rootDir, ec) || !fs::is_directory(rootDir, ec)) {
        projectError(*this, rootDir,
                     "project root does not exist or is not a directory");
        return false;
    }

    try {
        for (const auto &entry : fs::recursive_directory_iterator(rootDir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;

            fs::path path = entry.path();
            string ext = path.extension().string();

            fs::path relPath = fs::relative(path, rootDir, ec);
            if (!relPath.empty()) {
                fs::path firstDirPath = *relPath.begin();
                string firstDir = firstDirPath.generic_string();
                if (firstDir == "build" || firstDir == "bin" || firstDir == "_compilation" || firstDir == ".git") {
                    continue;
                }
            }

            if (ext == ".cpp" || ext == ".cc" || ext == ".cxx") {
                addFile(path, FileType::CPP);
            } else if (ext == ".c") {
                addFile(path, FileType::C);
            }
        }
        if (ec) {
            projectError(*this, rootDir,
                         "failed while walking project sources: " + ec.message());
            return false;
        }
        return true;
    } catch (const exception &e) {
        projectError(*this, rootDir,
                     std::string("failed to collect sources: ") + e.what());
        return false;
    }
}

int Project::traceErrors() {
    if (this->errors.size() == 0) {
        return 0;
    }

    for (const auto &error : this->errors) {
        Elica::Core::printDiagnostic(error, cerr);
    }
    return 1;
}

}