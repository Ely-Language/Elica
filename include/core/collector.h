// SPDX-License-Identifier: MIT

#pragma once

#include <string>
#include <vector>
#include <filesystem>
#include <string>
#include <map>
#include <unordered_map>
#include <fstream>
#include <iostream>

#include "nlohmann/json.hpp"
#include "core/utils.h"

#include "features/macro.h"
#include "features/native_index.h"
#include "features/ely_index.h"


namespace fs = std::filesystem;

namespace Elica::Features {
namespace Preprocess {
class Preprocessor;
namespace Macro {
class Macro;
class CompilerMacro;
class TextMacro;
class StructMacro;
}
}
}

namespace Elica::Core {

// Language standards declared by the project (manager.json "language").
struct LanguageConfig {
    std::string c = "17";
    std::string cpp = "20";
};

// Legacy manager.json "compiler" block. Accepted for compatibility but not
// used: headers and libraries are resolved from runtime/SSDK.
struct CompilerConfig {
    std::string path;
    std::string type;
};

// Build target from manager.json:
//   "target": "windows-x64",                 // optional default; "native" = host
//   "targets": {
//       "windows-x64": { "os":"windows", "arch":"x86_64",
//                        "triple":"x86_64-w64-mingw32", "compiler":"g++",
//                        "libPrefix":"", "libSuffix":".dll" }
//   }
struct TargetConfig {
    std::string name;
    std::string os;
    std::string arch;
    std::string triple;
    std::string compiler;
    std::string libPrefix;
    std::string libSuffix;
    std::string libType; // "static" (default) | "dynamic"
};

// Configuration
struct ProjectConfig {
    std::string name;
    std::string version;
    fs::path entry;
    std::unordered_map<std::string, int> settings;

    // Structured manager.json groups.
    LanguageConfig language;
    CompilerConfig compiler;

    // Compatibility mirrors for existing call sites. Kept in sync with
    // language/compiler by loadConfig().
    std::string compilerPath;   // == compiler.path
    std::string compilerType;   // == compiler.type
    std::string cVersion;       // == language.c
    std::string cppVersion;     // == language.cpp

    // Package requirements from manager.json "requirements":
    // e.g. {"file": "", "json": "1.0.0"}. Values are version specs (empty = any).
    std::vector<std::pair<std::string, std::string>> requirements;

    // Native library kind for `elica lib`: "static" (default) | "dynamic".
    std::string libType = "static";
    // Build targets and optional default target ("native" / empty = host).
    std::string target;
    std::map<std::string, TargetConfig> targets;
};

struct ModuleInfo {
    std::string name;
    std::vector<fs::path> elycFiles; 
    std::vector<fs::path> headerFiles;
    std::vector<fs::path> libraryFiles;
};
    
enum FileType : uint8_t {
    ELY, ELYC, CPP, C, HPP, H, DLL, SO, dylib, LIB, A 
};

// Ely Project Representation
class Project {
private:
    fs::path rootDir;
    ProjectConfig config;

    std::vector<Error> errors;

    // ely, elyc
    std::vector<fs::path> elySourceFiles;
    // native sources (c, cpp)
    std::vector<fs::path> nativeSourceFiles;
    // native headers (h, hpp)
    std::vector<fs::path> nativeHeaderFiles;
    // Runtime codebase (collected by Jumper, not parsed as project native code):
    // ElySquare headers and sources used by codegen/linking.
    std::vector<fs::path> runtimeSourceFiles;
    std::vector<fs::path> runtimeHeaderFiles;
    // precompiled libs (.dll, .lib, .a, .so etc)
    std::vector<fs::path> externalLibs;

    // #gc generated runtime GC API wrappers (injected once per project)
    bool gcApiInjected = false;

    // macrosystem
    
    // #
    std::vector<::Elica::Features::Preprocess::Macro::CompilerMacro> compilerMacros;
    // @
    std::vector<::Elica::Features::Preprocess::Macro::TextMacro> textMacros;
    // &
    std::vector<::Elica::Features::Preprocess::Macro::StructMacro> structMacros;

    // external ("<...>") includes resolved via the toolchain (stdlib)
    std::vector<fs::path> externalIncludes;

    Elica::Features::NativeSymbolIndex externalIndex;
    Elica::Features::ElySymbolIndex elyIndex;

    fs::path locateModule(const std::string &moduleName) const;

    friend class Elica::Features::Preprocess::Preprocessor;
public:
    explicit Project(fs::path rootDir);

    void addExternalInclude(fs::path p) { externalIncludes.push_back(std::move(p)); }
    const std::vector<fs::path> &getExternalIncludes() const { return externalIncludes; }

    bool loadConfig();

    void addFile(fs::path path, FileType type);

    bool collectSources();

    bool addLib(const std::string &moduleName, ModuleInfo &outInfo);

    std::string getRawFile(fs::path filePath);

    const ProjectConfig &getConfig() const { return this->config; }
    const fs::path &getRootDir() const { return this->rootDir; }

    const std::vector<fs::path> &getElySourceFiles() const { return this->elySourceFiles; }
    const std::vector<fs::path> &getNativeSourceFiles() const { return this->nativeSourceFiles; }
    const std::vector<fs::path> &getNativeHeaderFiles() const { return this->nativeHeaderFiles; }
    const std::vector<fs::path> &getRuntimeSourceFiles() const { return this->runtimeSourceFiles; }
    const std::vector<fs::path> &getRuntimeHeaderFiles() const { return this->runtimeHeaderFiles; }
    void addRuntimeFile(fs::path path, bool header);
    const std::vector<fs::path> &getExternalLibraries() const { return this->externalLibs; }

    Elica::Features::NativeSymbolIndex &getExternalIndex() { return externalIndex; }
    const Elica::Features::NativeSymbolIndex &getExternalIndex() const { return externalIndex; }
    Elica::Features::ElySymbolIndex &getElyIndex() { return elyIndex; }
    const Elica::Features::ElySymbolIndex &getElyIndex() const { return elyIndex; }
    
    void pushError(Error e) { this->errors.push_back(e); }

    int traceErrors();
};

}