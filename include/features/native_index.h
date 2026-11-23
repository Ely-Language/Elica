// SPDX-License-Identifier: MIT
#pragma once

#include "nlohmann/json.hpp"

#include <fstream>
#include <filesystem>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace Elica::Features {

namespace fs = std::filesystem;

enum class SymbolKind {
    Unknown,
    Namespace,
    Type,        // class / struct / union / enum / typedef / using-alias
    Function,
    Variable,
};

class NativeSymbolIndex {
private:
    // qualified name -> kind
    std::unordered_map<std::string, SymbolKind> symbols_;

    std::unordered_map<fs::path, fs::file_time_type> headerMtimes_;   // NEW
    std::unordered_map<fs::path, uintmax_t> headerSizes_;

    void record(const std::string &qualified, SymbolKind k) {
        if (qualified.empty()) return;
        auto it = symbols_.find(qualified);
        if (it == symbols_.end() || it->second == SymbolKind::Unknown) {
            symbols_[qualified] = k;
        }
    }

public:
    // Scans the header and registers all declarations (namespace/type/…)
    // Does not throw; in the event of syntactic garbage, it simply skips the block
    void indexHeader(const fs::path &header);

    // Scans source code as a header
    void indexSource(const std::string &source, const fs::path &origin);

    // Resolves the qualified name "a::b::c". Returns Unknown if
    // no such symbol exists in the index.
    SymbolKind lookup(const std::string &qualified) const;

    // Resolves the chain of parts. Useful for `a.b.c`: look at a, then
    // a::b (if a is a namespace/type), etc.
    SymbolKind lookupChain(const std::vector<std::string> &parts) const;

    // How many symbols from every type are there
    size_t size() const { return symbols_.size(); }

    bool loadCache(const fs::path &cacheFile);
    void saveCache(const fs::path &cacheFile) const;

};

} // namespace Elica::Features