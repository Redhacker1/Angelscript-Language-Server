#pragma once

#include "analysis.h"
#include "compiler/source_index.h"

#include <angelscript.h>

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace angelscript_lsp::features::signature_help {
    using Resolver = std::function<std::vector<const AnalysisSymbol*>(std::size_t tokenIndex,
                                                                      std::size_t contextOffset)>;

    std::string Compute(const source_index::Index& sourceIndex,
                        std::size_t offset,
                        const asIScriptEngine& lexerEngine,
                        const Resolver& resolve);
}
