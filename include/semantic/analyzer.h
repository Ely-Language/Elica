// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "parser/ast_nodes.h"

namespace Elica::Semantic {

// ---------------------------------------------------------------------------
// Semantic analysis for Ely.
//
// Ely and C++ live in ONE code space: C++ functions/classes/types from
// native modules (.h/.cpp/.hpp, cppCode blocks) are callable from Ely
// directly — no extern/FFI declarations needed. Therefore the analyzer
// merges declarations from native programs into the same symbol/type tables.
//
// Scope:
//   * collects declarations: functions, classes/structs, typedefs, variables
//     (both explicit `int x;` — C-style static typing — and duck-typed ones)
//     from Ely AND native (C/C++) programs;
//   * builds type tables (builtins + user types) and resolves TypeRefs;
//   * checks duplicate implementations of functions/classes, treating
//     overloads (same name, different parameter types) as legal;
//   * does duck typing: a bare `x = expr;` (no keywords, no declared type)
//     declares `x` with the inferred type of the RHS; explicit `any` works
//     the same;
//   * checks usage: undeclared identifiers, calls (args count / overloads).
//     If a name is not found but the project contains native code, the call
//     is accepted as a direct C++ symbol (one code space) with a warning,
//     and the type is treated as unknown ("any").
// C/C++ file BODIES are not analyzed — only their declarations are merged.
// ---------------------------------------------------------------------------

struct SymbolInfo {
    std::string name;
    std::string type;                 // canonical type name ("int", "flt", ...)
    std::string kind;                 // "func" | "var" | "class" | "typedef" | "param"
    std::string file;
    size_t line = 0;
    bool duckTyped = false;           // declared by first assignment, no type
    bool isStatic = false;            // explicit C-style type in declaration
    std::vector<std::string> params;  // func: parameter types (for overloads)
    std::string ret;                  // func: return type
    bool outer = false;               // symbol visible from other files (module)
    bool native = false;              // defined in C/C++ (same code space)
    std::vector<std::string> templateParams; // generic params (T, U, ...)
    size_t minParams = 0;             // params without defaults (arity floor)
    bool variadic = false;            // last parameter is `args ...T` (arr<T> in body)
    std::vector<std::string> modifiers; // wait/unwait/temp/stack/heap/static/...
    bool isWait = false, isUnwait = false, isTemp = false;
    bool isStack = false, isHeap = false, isStaticStorage = false;
    bool isOverride = false;          // derived method overrides a base method
    std::string storage;              // "stack" | "heap" | "static" | "temp" | "any"
    bool unique = true;               // no aliases/address taken (for free/delete)
    bool addressTaken = false;
    bool gcManaged = false;           // value is a GC-heap allocation (`new`)
    int gcToken = 0;                  // allocation identity (for UAF invalidation)
    bool freed = false;               // heap token invalidated by free/delete
    bool moved = false;               // stack value moved into a heap variable
    bool pointsToStack = false;       // pointer/reference holds address of a local
    bool hasInitializer = false;      // class field has an initializer expression
    bool isConst = false;
    bool isAbstract = false;
    bool initialized = false;         // during fixing the bug with const
};

struct FunctionEffects {
    std::string name;
    std::string file;
    size_t line = 0;
    bool readsGlobals = false;
    bool writesGlobals = false;
    bool hasIO = false;
    bool hasRaise = false;
    bool hasNative = false;
    std::vector<std::string> calls;
};

struct CallEdge {
    std::string caller;
    std::string callee;
};

struct FieldOpInfo {
    std::string className;
    std::string op;
    std::string ret;
    std::vector<std::string> params;
};

using Diagnostic = ::Elica::Core::Diagnostic;

// One smart type conversion recorded during analysis: the code generator can
// emit its own conversion (numeric promotion, upcast along the inheritance
// vector, implicit str<->any, ...) instead of failing or guessing.
struct TypeConversion {
    std::string from;
    std::string to;
    std::string how;                 // "numeric" | "upcast" | "downcast" | "implicit"
    std::string file;
    size_t line = 0;
};

// Full inheritance chain of a class (already resolved, no bitmask): each
// entry is the name of an ancestor. directBases are the declared parents;
// ancestors is the flattened, order-preserving vector (parent first).
struct InheritanceInfo {
    std::string name;
    std::vector<std::string> directBases;
    std::vector<std::string> ancestors;
};

struct AnalysisResult {
    std::vector<SymbolInfo> symbols;      // full symbol table (files merged)
    std::vector<std::string> builtinTypes; // all known type names
    std::vector<Diagnostic> diagnostics;
    std::vector<TypeConversion> conversions;
    std::vector<InheritanceInfo> inheritance;   // precomputed lineages
    std::vector<FieldOpInfo> fieldOps;          // F3OPL operator table
    std::vector<FunctionEffects> functionEffects; // side-effects for codegen
    std::vector<CallEdge> callGraph;              // Ely call graph
    size_t cachedAccesses = 0;                    // dict member accesses marked cached
    // resolved variable types for the codegen cache: name -> canonical type
    // (last winning decl wins; locals are file-qualified: "file::name")
    std::vector<std::pair<std::string, std::string>> variableTypes;
    size_t errors = 0;
    size_t warnings = 0;
};

// Runs semantic analysis over one or more parsed Ely files (e.g. the whole
// project). `nativePrograms` are parsed C/C++ files whose DECLARATIONS are
// merged into the same code space (their bodies are not analyzed).
AnalysisResult analyzeEly(
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &elyPrograms,
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &nativePrograms = {});

// Pretty-prints the report (symbol table, types, diagnostics).
void printAnalysis(const AnalysisResult &result, std::ostream &os);

} // namespace Elica::Semantic