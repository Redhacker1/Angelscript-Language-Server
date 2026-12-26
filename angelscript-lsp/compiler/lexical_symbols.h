#pragma once

#include "analysis.h"
#include "source_index.h"

#include <string>
#include <vector>

namespace angelscript_lsp::compiler::lexical_symbols {
    std::vector<AnalysisSymbol> Compute(const source_index::Index& sourceIndex, const std::string& documentPath);
}