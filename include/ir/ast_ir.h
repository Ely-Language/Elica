// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "parser/ast_nodes.h"
#include "semantic/analyzer.h"

namespace Elica::IR {

enum class RuntimeRepr {
    Primitive, Str, Any, GcObject, PtrHandle, Array, Dict, Custom, Foreign, Opaque
};

enum class StorageClass { Value, Stack, Heap, Static, Temp, Unknown };

enum class CallKind {
    Normal, Make, GcRetain, GcRelease, WriteBarrier, Freeze, Cook,
    Send, Call, Except, Native, Unknown
};

struct ResolvedType {
    std::string name;          // canonical type name
    std::string cppType;       // C++ spelling for the emitter
    RuntimeRepr repr = RuntimeRepr::Opaque;
    StorageClass storage = StorageClass::Value;
    bool owning = false;
    bool isConst = false;
    bool native = false;
    std::string elementName;   // arr<T> / dict<V> element/value
    std::string typeInfoSymbol;// ely_ti_* for GC user types
    std::string typeInfoOf;    // es::TypeInfoOf<...>
};

struct ExprIR {
    int id = 0;
    const Elica::Parsing::Expr *node = nullptr;
    ResolvedType type;
    bool lvalue = false;
    bool addressTaken = false;
    bool requiresRoot = false;
    bool writeBarrier = false;
    CallKind callKind = CallKind::Unknown;
    bool nativeOpaque = false;
    bool isNew = false;
    bool isMember = false;
    bool isLocal = false;
    bool isGlobal = false;
    bool isField = false;
    bool isCached = false;
    bool isInitList = false;
    bool isSafeNav = false;
    bool isConst = false;
    std::string resolvedCall;
    std::string resolvedField;
    std::string resolvedFieldOp;
    std::string castTo;          // implicit conversion target type
    std::string castKind;        // numeric / upcast / any-wrap / any-unwrap / implicit
    std::string cppOperator;     // lowered C++ operator/helper, if any
    std::vector<ResolvedType> callArgs;
    std::vector<ResolvedType> callParams;
    ResolvedType callReturn;
    bool callVariadic = false;
    int callVariadicFixed = 0;
};

struct StmtIR {
    int id = 0;
    const Elica::Parsing::Stmt *node = nullptr;
    bool safepoint = false;
    int loopDepth = 0;
    bool isRaise = false;
    bool nativeOpaque = false;
    bool isReturn = false;
    bool isBreak = false;
    bool isContinue = false;
    std::string raiseError;
    std::string minimalReturn;
    std::string declaredType;
    std::string storage;
    std::string nativeLang;
    std::string currentFunctionReturn;
    std::vector<std::string> rootLocals;
};

struct FieldIR {
    std::string name;
    std::string cppName;
    ResolvedType type;
    std::string typeInfoKind;
    std::string pointeeName;
    bool isStatic = false;
    bool isTemp = false;
    bool hasInitializer = false;
};

struct TypeInfoPlan {
    std::string qualifiedName;
    std::string cppName;
    std::string symbol;       // ely_ti_*
    std::string typeInfoOf;   // es::TypeInfoOf<...>
    bool isGcObject = true;
    bool registerTypeInfo = true;
    bool native = false;
    bool genericInstance = false;
    std::vector<std::string> bases;
    std::vector<FieldIR> fields;
};

struct DeclIR {
    int id = 0;
    const Elica::Parsing::Decl *node = nullptr;
    std::string kind;
    std::string name;
    std::string qualifiedName;
    bool native = false;
    ResolvedType type;
    std::vector<ResolvedType> params;
    std::vector<std::string> paramNames;
    bool isCtor = false;
    bool isDtor = false;
    bool isOperator = false;
    bool isAbstract = false;
    bool isSealed = false;
    bool hasIO = false;
    bool hasRaise = false;
    bool hasNative = false;
    bool readsGlobals = false;
    bool writesGlobals = false;
    std::vector<std::string> calls;
    std::vector<std::string> bases;
    std::vector<std::string> templateParams;
    std::vector<FieldIR> fields;
    int bodyStmtId = 0;
};

struct AstIR {
    std::vector<ExprIR> exprs;
    std::vector<StmtIR> stmts;
    std::vector<DeclIR> decls;
    std::vector<TypeInfoPlan> typePlans;
    std::vector<Elica::Semantic::FunctionEffects> effects;
    std::unordered_map<const Elica::Parsing::Expr *, size_t> exprByNode;
    std::unordered_map<const Elica::Parsing::Stmt *, size_t> stmtByNode;
    std::unordered_map<const Elica::Parsing::Decl *, size_t> declByNode;

    const ExprIR *expression(const Elica::Parsing::Expr *e) const;
    const StmtIR *statement(const Elica::Parsing::Stmt *s) const;
    const DeclIR *declaration(const Elica::Parsing::Decl *d) const;
};

AstIR buildAstIR(
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &elyPrograms,
    const std::vector<std::shared_ptr<Elica::Parsing::Program>> &nativePrograms,
    const Elica::Semantic::AnalysisResult &semantic);

void printAstIR(const AstIR &ir, std::ostream &os);

} // namespace Elica::IR
