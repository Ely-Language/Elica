// SPDX-License-Identifier: MIT
#include "features/jit_runner.h"

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

#ifdef ELICA_WITH_CLANG
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorSymbolDef.h"
#include "llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#endif

namespace Elica::Features {

#ifdef ELICA_WITH_CLANG
namespace {
void jitMainNoop() {}

std::string errorToString(llvm::Error err) {
    return llvm::toString(std::move(err));
}
} // namespace
#endif

JitRunResult runJitObjects(const std::vector<std::filesystem::path> &objects,
                           const std::filesystem::path &runtimeDll) {
    JitRunResult result;
#ifdef ELICA_WITH_CLANG
    using namespace llvm;
    using namespace llvm::orc;

    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
    InitializeNativeTargetAsmParser();

    auto jitOrErr = LLJITBuilder().create();
    if (!jitOrErr) {
        result.error = errorToString(jitOrErr.takeError());
        return result;
    }
    auto jit = std::move(*jitOrErr);
    auto defaultOrder = jit->defaultLinkOrder();
    auto &es = jit->getExecutionSession();

    auto getJD = [&](const std::string &name) -> JITDylib * {
        auto jd = jit->createJITDylib(name);
        if (!jd) {
            result.error = errorToString(jd.takeError());
            return nullptr;
        }
        return &*jd;
    };

    auto *helpers = getJD("__ely_helpers");
    if (!helpers) return result;
    {
        SymbolMap symbols;
        symbols[es.intern("__main")] = ExecutorSymbolDef(
            ExecutorAddr::fromPtr(&jitMainNoop),
            JITSymbolFlags::Exported | JITSymbolFlags::Callable);
        if (auto err = helpers->define(absoluteSymbols(std::move(symbols)))) {
            result.error = errorToString(std::move(err));
            return result;
        }
    }

    auto runtimeJDOrErr = jit->loadPlatformDynamicLibrary(runtimeDll.string().c_str());
    if (!runtimeJDOrErr) {
        result.error = "load runtime DLL: " +
                       errorToString(runtimeJDOrErr.takeError());
        return result;
    }
    JITDylib *runtimeJD = &*runtimeJDOrErr;

    std::vector<JITDylib *> objectJDs;
    for (const auto &path : objects) {
        auto bufferOrErr = MemoryBuffer::getFile(path.string());
        if (!bufferOrErr) {
            result.error = "cannot read JIT object " + path.string() + ": " +
                           bufferOrErr.getError().message();
            return result;
        }
        auto *jd = getJD("ely_obj_" + std::to_string(objectJDs.size()));
        if (!jd) return result;
        if (auto err = jit->addObjectFile(*jd, std::move(*bufferOrErr))) {
            result.error = "add JIT object " + path.string() + ": " +
                           errorToString(std::move(err));
            return result;
        }
        objectJDs.push_back(jd);
    }
    if (objectJDs.empty()) {
        result.error = "no JIT objects";
        return result;
    }

    auto makeOrder = [&](JITDylib *self) {
        JITDylibSearchOrder order;
        // Each generated object gets its own JITDylib.  The same ELY helper
        // (e.g. __console::ely_out) may be emitted in several generated
        // headers; keeping objects separate lets each local definition win,
        // while unresolved symbols fall through to all other objects and the
        // runtime DLL.
        for (auto *jd : objectJDs) {
            if (jd == self) continue;
            order.emplace_back(jd, JITDylibLookupFlags::MatchAllSymbols);
        }
        order.emplace_back(helpers, JITDylibLookupFlags::MatchAllSymbols);
        order.emplace_back(runtimeJD, JITDylibLookupFlags::MatchAllSymbols);
        for (auto &entry : defaultOrder) order.push_back(entry);
        return order;
    };
    for (auto *jd : objectJDs) jd->setLinkOrder(makeOrder(jd));

    for (auto *jd : objectJDs) {
        auto mainSym = jit->lookupLinkerMangled(*jd, "main");
        if (!mainSym) {
            consumeError(mainSym.takeError());
            continue;
        }
        auto fn = mainSym->toPtr<int(int, char **)>();
        char arg0[] = "ely";
        char *argv[] = {arg0, nullptr};
        result.exitCode = fn(1, argv);
        result.ok = true;
        // ORC/LLVM teardown after a JIT'd Windows process has been observed to
        // hang; flush all streams and terminate immediately, like the LLD path.
        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(),
                         static_cast<UINT>(result.exitCode));
#endif
        return result;
    }
    result.error = "JIT: main symbol not found";
    return result;
#else
    (void)objects;
    (void)runtimeDll;
    result.error = "Elica was built without Clang/LLVM JIT support";
    return result;
#endif
}

} // namespace Elica::Features
