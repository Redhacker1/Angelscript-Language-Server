#ifndef ANGELSCRIPT_LSP_REFLECTION_SYMBOLS_H
#define ANGELSCRIPT_LSP_REFLECTION_SYMBOLS_H

#include "analysis.h"
#include "angelscript.h"

#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace angelscript_lsp::reflection {
    using ReflectedSymbol = AnalysisSymbol;
    struct AccessorPropertyIndex {
        std::unordered_map<std::string, std::size_t> positions;
        bool initialized = false;
    };

    std::string QualifiedName(std::string_view name, std::string_view nameSpace);
    void ForEachGlobalProperty(const asIScriptEngine* engine,
                               const std::function<void(const char*, const char*, int)>& visitor);
    void ReflectEngineSymbols(asIScriptEngine* engine, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols);
    void ReflectModuleSymbols(const asIScriptModule* module, const std::set<std::string>& nativeInterfaces,
                              std::vector<ReflectedSymbol>& symbols, AccessorPropertyIndex& accessorPropertyIndex);
    void SortAndUniqueSymbols(std::vector<ReflectedSymbol>& symbols);
    std::vector<ReflectedSymbol> MergeSortedUniqueSymbols(std::vector<ReflectedSymbol> sortedSymbols,
                                                          std::vector<ReflectedSymbol> otherSymbols);
}

#endif