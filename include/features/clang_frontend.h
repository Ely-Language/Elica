// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "core/diagnostics.h"
#include "parser/ast_nodes.h"

namespace Elica::Features {

// Parses native C/C++ translation units with the linked Clang frontend and
// converts their main-file declarations into Elica's shared AST Decl nodes.
// Included headers are parsed by Clang for correct types/semantics, but only
// declarations physically in the given file are emitted to Elica.
struct ClangNativeOptions {
    std::string cppStandard = "c++20";
    std::string cStandard = "c17";
    std::string target; // empty => host/default Clang target
    std::vector<std::filesystem::path> includeDirs;       // -I (project-local)
    std::vector<std::filesystem::path> systemIncludeDirs; // -isystem (SDK headers)
    std::filesystem::path resourceDir; // empty => runtime/SSDK/resource/clang/22
    std::filesystem::path workDir;     // worker request/response dir; empty => system temp
    bool noStdInc = false;    // -nostdinc
    bool noStdIncXX = false;  // -nostdinc++
};

struct ClangNativeResult {
    std::vector<std::shared_ptr<Elica::Parsing::Program>> programs;
    std::vector<Elica::Core::Diagnostic> diagnostics;
};

ClangNativeResult parseNativeFileWithClang(
    const std::filesystem::path &file,
    const std::string &displayName,
    const ClangNativeOptions &options);

// Parses an in-memory source (e.g. a synthetic TU assembled from top-level
// cppCode/cCode blocks). virtualFileName is used for include search and
// source management; displayName is used in Elica diagnostics/origins.
ClangNativeResult parseNativeSourceWithClang(
    const std::string &source,
    const std::string &displayName,
    const std::string &virtualFileName,
    bool isC,
    const ClangNativeOptions &options);

struct ClangCompileOptions {
    std::string cppStandard = "c++20";
    std::string target = "x86_64-w64-windows-gnu";
    std::filesystem::path resourceDir;
    std::filesystem::path workDir;
    std::vector<std::filesystem::path> includeDirs;       // -I (project code)
    std::vector<std::filesystem::path> systemIncludeDirs; // -isystem (SDK C/C++ headers)
    bool noStdInc = false;    // -nostdinc
    bool noStdIncXX = false;  // -nostdinc++
    std::string optimization = "-O0";
    bool ndebug = false;
    bool noDebugInfo = false; // -g0
    bool noUnwindTables = false; // -fno-asynchronous-unwind-tables -fno-unwind-tables
    bool noExceptions = false; // -fno-exceptions, defines ESL_NO_EXCEPTIONS
    bool largeCodeModel = false; // -mcmodel=large (JIT far calls)
    bool pic = false; // -fPIC
    bool libraryEntry = false; // -Dmain=ely_lib_entry (library builds)
};

struct ClangCompileResult {
    bool ok = false;
    std::filesystem::path objectFile;
    std::vector<Elica::Core::Diagnostic> diagnostics;
};

ClangCompileResult compileCppFileWithClang(
    const std::filesystem::path &source,
    const std::filesystem::path &objectFile,
    const ClangCompileOptions &options = {});

struct LldLinkOptions {
    std::filesystem::path output;
    std::vector<std::filesystem::path> preObjects;  // crt2, crtbegin
    std::vector<std::filesystem::path> objects;     // project + runtime objects
    std::vector<std::filesystem::path> libraryDirs;
    std::vector<std::string> libraries;
    std::vector<std::filesystem::path> postObjects; // manifest, crtend/crtn
    std::vector<std::string> extraArgs;
    bool elf = false;              // true => lld::elf::link, false => lld::mingw::link
    std::string emulation;         // i386pep/arm64pe, elf_x86_64/aarch64linux
};

struct LldLinkResult {
    bool ok = false;
    std::filesystem::path output;
    std::vector<Elica::Core::Diagnostic> diagnostics;
};

LldLinkResult linkWithLld(const LldLinkOptions &options);
LldLinkResult linkCoffWithLld(const LldLinkOptions &options);

// Hidden `elica --clang-worker <request.json> <response.json>` entry point.
// Runs Clang in a child process so malformed C++/Clang crashes cannot take
// down the compiler driver.
int runClangWorker(const std::string &requestPath, const std::string &responsePath);

} // namespace Elica::Features
