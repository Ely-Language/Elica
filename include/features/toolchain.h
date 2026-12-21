// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "lexer/token.h"

namespace Elica::Features {

// Resolves C/C++ system headers from the bundled Spruce System Kit (SSDK).
// The SDK target layout is:
//   runtime/SSDK/targets/<target>/{include,include/c++/v1,lib}
//   runtime/SSDK/resource/clang/22/{include,lib}
// No host compiler is probed and no external toolchain is required.
class Toolchain {
public:
    Toolchain(std::string compilerPath, std::string compilerType,
              std::string target = "");

    // SDK include directories for C++ / C (C++ includes libc++ and C headers).
    const std::vector<std::filesystem::path> &includeDirs(
        ::Elica::Lexer::LexerLanguage lang);

    // Resolves "<name>" against the SDK include paths; empty on miss.
    std::filesystem::path resolveInclude(
        const std::string &name, ::Elica::Lexer::LexerLanguage lang);

    const std::string &path() const { return path_; }
    const std::string &type() const { return type_; }
    const std::string &target() const { return target_; }
    const std::string &targetTriple() const { return triple_; }
    const std::filesystem::path &resourceDir() const { return resourceDir_; }

private:
    std::string path_;
    std::string type_;
    std::string target_;
    std::string triple_;
    std::filesystem::path resourceDir_;
    std::vector<std::filesystem::path> dirsCpp_;
    std::vector<std::filesystem::path> dirsC_;
};

} // namespace Elica::Features
