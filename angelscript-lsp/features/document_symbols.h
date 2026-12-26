#pragma once

#include "analysis.h"
#include "compiler/source_index.h"

#include <string>
#include <vector>

namespace angelscript_lsp::features::document_symbols {
    std::string Compute(const source_index::Index& sourceIndex,
                        const std::string& documentPath,
                        const std::string& documentUri,
                        const std::vector<const AnalysisSymbol*>& symbols,
                        bool hierarchical);
}
