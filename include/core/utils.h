// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <vector>
#include <fstream>
#include <iostream>

#include "core/diagnostics.h"

namespace Elica::Core {

// creates empty project
bool createProject(std::string rootPath, const std::string &projectName, const std::string &version = "0.0.1");

// checks file for IDEs
std::vector<Error> checkFileForIDE(const fs::path &root);

// Compiler installation layout:
//   <root>/bin/elica(.exe)
//   <root>/runtime/elysquare/{lowcode/include,backend/include}
//   <root>/runtime/elysquare (root-style includes like "backend/include/...")
//   <root>/runtime/{include,lib}
//   <root>/runtime/SSDK/targets/<target>/{include,include/c++/v1,lib}
//   <root>/runtime/SSDK/resource/clang/22/{include,lib/{windows,linux}}
//   <root>/modules/<module>                (compiler-global modules, e.g. libely)
//   <root>/packages/                       (future package-manager store)
fs::path getExecutablePath();
fs::path getCompilerRoot();
std::vector<fs::path> getRuntimeIncludeDirs();
fs::path getGlobalModulesDir();
// Host target name in manager convention, e.g. "windows-x64", "linux-x64".
std::string getHostTargetName();


template <typename V>
class OrderedMap {
public:
    using Container    = std::vector<std::pair<std::string, V>>;
    using iterator     = typename Container::iterator;
    using const_iterator = typename Container::const_iterator;

    V &operator[](const std::string &key) {
        for (auto &p : items_) if (p.first == key) return p.second;
        items_.emplace_back(key, V{});
        return items_.back().second;
    }

    iterator       begin()       { return items_.begin(); }
    iterator       end()         { return items_.end();   }
    const_iterator begin() const { return items_.begin(); }
    const_iterator end()   const { return items_.end();   }

    size_t          size()  const { return items_.size();  }
    bool            empty() const { return items_.empty(); }
    const Container &getItems() const { return items_; }

private:
    Container items_;
};

}