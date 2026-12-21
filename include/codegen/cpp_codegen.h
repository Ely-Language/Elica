// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "ir/ast_ir.h"
#include "parser/ast_nodes.h"

namespace Elica::Codegen {

struct CppEmitOptions {
    std::string moduleName = "module";
    std::string runtimeInclude = "<elysquare.hpp>";
    std::string headerName = "ely_generated.hpp";
    std::string sourceName = "ely_generated.cpp";
    std::string typeInfoHeaderName = "ely_typeinfo.hpp";
    std::string typeInfoSourceName = "ely_typeinfo.cpp";
    std::vector<std::string> extraIncludes;
    std::vector<std::string> usingIncludes;    // #include "..." generated from Ely `using`
    std::vector<std::string> sourceIncludes;   // includes added only to generated .cpp
    std::vector<std::string> registrationCalls; // ely_registerTypeInfos_* calls in main
    bool emitMain = true;
    bool emitTypeInfo = true;
};

struct CppGeneratedFile {
    std::string name;
    std::string content;
};

struct CppEmitResult {
    std::vector<CppGeneratedFile> files;
    std::vector<Elica::Core::Diagnostic> diagnostics;
};

CppEmitResult emitCpp(
    const Elica::IR::AstIR &ir,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &elyPrograms,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &nativePrograms,
    const CppEmitOptions &options = {});

} // namespace Elica::Codegen
