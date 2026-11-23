// SPDX-License-Identifier: MIT
#pragma once
#include <string>
#include <unordered_map>
#include <unordered_set>
#include "features/native_index.h"
#include "parser/ast_nodes.h"

namespace Elica::Features {

class ElySymbolIndex {
public:
    void addProgram(const Elica::Parsing::Program &prog);
    SymbolKind lookup(const std::string &qualified) const;
    bool isPointer(const std::string &name) const;
private:
    std::unordered_map<std::string, SymbolKind> symbols_;
    std::unordered_set<std::string> pointers_;
    void walkDecl(const Elica::Parsing::Decl &d, const std::string &prefix);
};

} // namespace Elica::Features