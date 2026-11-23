// SPDX-License-Identifier: MIT

#include "features/ely_index.h"

using namespace Elica::Parsing;

namespace Elica::Features {

void ElySymbolIndex::walkDecl(const Decl &d, const std::string &prefix) {
    std::string q = prefix.empty() ? d.name : (prefix + "::" + d.name);
    switch (d.kind) {
        case Decl::FUNCTION: symbols_[q] = SymbolKind::Function; break;
        case Decl::VARIABLE:
            symbols_[q] = SymbolKind::Variable;
            if (d.ret.pointerDepth > 0) pointers_.insert(q);
            break;
        case Decl::CLASS:
        case Decl::STRUCT:
        case Decl::ENUM:
        case Decl::TYPEDEF:
        case Decl::ALIAS:
            symbols_[q] = SymbolKind::Type;
            for (const auto &m : d.members) walkDecl(*m, q);
            break;
        case Decl::NAMESPACE:
            symbols_[q] = SymbolKind::Namespace;
            for (const auto &m : d.nested) walkDecl(*m, q);
            break;
        case Decl::USING:
        case Decl::INCLUDE:
        case Decl::TEMPLATE:
        case Decl::EXTERN_BLOCK:
            for (const auto &m : d.nested) walkDecl(*m, prefix);
            break;
    }
}

void ElySymbolIndex::addProgram(const Program &prog) {
    for (const auto &d : prog.decls) walkDecl(*d, "");
}

SymbolKind ElySymbolIndex::lookup(const std::string &qualified) const {
    auto it = symbols_.find(qualified);
    return (it == symbols_.end()) ? SymbolKind::Unknown : it->second;
}

bool ElySymbolIndex::isPointer(const std::string &name) const {
    return pointers_.count(name) > 0;
}

} // Elica::Features