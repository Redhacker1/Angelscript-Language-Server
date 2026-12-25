#ifndef ANGELSCRIPT_LSP_REFLECTION_SYMBOLS_H
#define ANGELSCRIPT_LSP_REFLECTION_SYMBOLS_H

#include "analysis.h"
#include "angelscript.h"

#include <set>
#include <vector>

namespace angelscript_lsp::reflection {
    using ReflectedSymbol = AnalysisSymbol;
    void ReflectEngineSymbols(asIScriptEngine* engine, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols);
    void ReflectModuleSymbols(const asIScriptModule* module, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols);
    void SortAndUniqueSymbols(std::vector<ReflectedSymbol>& symbols);
}

#endif