// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "parser/ast_nodes.h"

namespace Elica::Codegen {

struct TypeInfoGenOptions {
    // Header with the es::TypeInfo / es::FieldDescriptor contract.
    std::string typeInfoInclude = "<meta/type_info.h>";
    // Optional include with the generated C++ definitions of the user types.
    // May be a path, or already quoted / in angle brackets.
    std::string typesInclude;
    // Emit direct offsetof/sizeof references. Generated TUs are compiled with
    // Clang's -fno-access-control (Ely has no access control), so this also
    // works for fields declared protected/private.
    bool useHelperAccessors = false;
};

struct GeneratedTypeInfo {
    std::string qualifiedName; // e.g. "app::Player" or "Box<int>"
    std::string symbol;        // ely_ti_<symbol>
    std::string cppTypeName;   // e.g. "app::Player", "Box<int>"
    std::string kind;          // "GCObject"
    std::size_t fieldCount = 0;
};

struct TypeInfoOutput {
    std::string header;  // declarations: extern const es::TypeInfo ...
    std::string source;  // definitions in a separate .cpp file
    std::vector<GeneratedTypeInfo> types;
    std::vector<std::string> warnings;
};

// Generates C++ TypeInfo definitions from the Ely AST for every canonical
// user class/struct (including generic instantiations that are referenced by
// the AST).  Output is split into declarations + es::TypeInfoOf<T>
// specializations (`header`) and a separate translation unit (`source`), both
// using the meta/type_info.h contract.
//
// `header` also declares `ely_registerAllTypeInfos()`; `source` defines it
// with `es::registerTypeInfo(&ely_ti_X)` for every emitted type.  The codegen
// entry point is expected to call it after `es::initMachine()`.
TypeInfoOutput generateTypeInfo(
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &elyPrograms,
    const TypeInfoGenOptions &options = {});

} // namespace Elica::Codegen
