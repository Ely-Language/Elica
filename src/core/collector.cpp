#include "core/collector.h"

using namespace std;

namespace Elica::Core {

Project::Project(fs::path root_dir) : rootDir(move(root_dir)) {
    this->errors.clear();
    this->elySourceFiles.clear();
    this->nativeHeaderFiles.clear();
    this->nativeSourceFiles.clear();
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

        // optional toolchain info, e.g.
        //   "compiler": { "path": "g++", "type": "g++" }
        this->config.compilerPath = "g++";
        this->config.compilerType = "g++";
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
            if (c.contains("path")) this->config.compilerPath = c["path"].get<string>();
            if (c.contains("type")) this->config.compilerType = c["type"].get<string>();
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
                     "' not found in local modules/ or across workspace projects");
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