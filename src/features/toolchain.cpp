// SPDX-License-Identifier: MIT
#include "features/toolchain.h"
#include "core/utils.h"

#include <algorithm>

namespace fs = std::filesystem;

namespace Elica::Features {
namespace {

std::string normalizeTargetName(std::string name) {
    if (name.empty() || name == "native")
        name = Elica::Core::getHostTargetName();
    if (name == "linux-x64-musl") return "linux-x64";
    if (name == "linux-arm64-musl") return "linux-arm64";
    if (name == "windows-x64" || name == "x86_64-w64-windows-gnu" ||
        name == "x86_64-pc-windows-gnu" || name == "x86_64-w64-mingw32")
        return "windows-x64";
    if (name == "windows-arm64" || name == "aarch64-w64-windows-gnu" ||
        name == "aarch64-pc-windows-gnu" || name == "aarch64-w64-mingw32")
        return "windows-arm64";
    if (name == "linux-x64" || name == "x86_64-unknown-linux-musl")
        return "linux-x64";
    if (name == "linux-arm64" || name == "aarch64-unknown-linux-musl")
        return "linux-arm64";
    return Elica::Core::getHostTargetName();
}

std::string tripleForTarget(const std::string &target) {
    if (target == "windows-x64") return "x86_64-w64-windows-gnu";
    if (target == "windows-arm64") return "aarch64-w64-windows-gnu";
    if (target == "linux-x64") return "x86_64-unknown-linux-musl";
    if (target == "linux-arm64") return "aarch64-unknown-linux-musl";
    return "x86_64-w64-windows-gnu";
}

} // namespace

Toolchain::Toolchain(std::string compilerPath, std::string compilerType,
                     std::string target)
    : path_(std::move(compilerPath)), type_(std::move(compilerType)) {
    target_ = normalizeTargetName(std::move(target));
    triple_ = tripleForTarget(target_);
    const fs::path sdk = Elica::Core::getCompilerRoot() / "runtime" / "SSDK";
    const fs::path targetRoot = sdk / "targets" / target_;
    resourceDir_ = sdk / "resource" / "clang" / "22";

    // C++ headers: libc++ first, then Clang resource headers, then C headers.
    dirsCpp_.push_back(targetRoot / "include" / "c++" / "v1");
    dirsCpp_.push_back(resourceDir_ / "include");
    dirsCpp_.push_back(targetRoot / "include");
    // C headers: Clang resource headers first, then target C headers.
    dirsC_.push_back(resourceDir_ / "include");
    dirsC_.push_back(targetRoot / "include");

    // Runtime headers (ElySquare, Boost.Context) are needed when native
    // declarations refer to them during AST extraction.
    for (const auto &p : Elica::Core::getRuntimeIncludeDirs()) {
        if (std::find(dirsCpp_.begin(), dirsCpp_.end(), p) == dirsCpp_.end())
            dirsCpp_.push_back(p);
        if (std::find(dirsC_.begin(), dirsC_.end(), p) == dirsC_.end())
            dirsC_.push_back(p);
    }
}

const std::vector<fs::path> &Toolchain::includeDirs(
    ::Elica::Lexer::LexerLanguage lang) {
    return (lang == ::Elica::Lexer::LexerLanguage::C) ? dirsC_ : dirsCpp_;
}

fs::path Toolchain::resolveInclude(const std::string &name,
                                   ::Elica::Lexer::LexerLanguage lang) {
    for (const auto &dir : includeDirs(lang)) {
        const fs::path candidate = dir / name;
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec) && !ec) return candidate;
    }
    return {};
}

} // namespace Elica::Features
