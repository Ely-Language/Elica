// SPDX-License-Identifier: MIT
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Elica::Features {

struct JitRunResult {
    bool ok = false;
    int exitCode = 1;
    std::string error;
};

// Loads the prebuilt host-ABI runtime DLL and the generated objects into an
// in-process LLVM ORC JIT, then invokes the generated `main`.
JitRunResult runJitObjects(const std::vector<std::filesystem::path> &objects,
                           const std::filesystem::path &runtimeDll);

} // namespace Elica::Features
