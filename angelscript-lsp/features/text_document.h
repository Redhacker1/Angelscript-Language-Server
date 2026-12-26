#pragma once

#include "analysis.h"
#include "compiler/source_index.h"

#include "jsonxx.h"

#include <cstddef>
#include <string>
#include <vector>

namespace angelscript_lsp::features::text_document {
    struct ConversionHint {
        std::size_t offset = 0;
        std::string targetType;
    };

    std::string Formatting(const source_index::Index& index, const jsonxx::Object& params, bool rangeOnly);
    std::string CodeActions(const source_index::Index& index, const std::string& documentUri,
                            const std::vector<ConversionHint>& hints, const jsonxx::Object& params);
    std::string DocumentLinks(const source_index::Index& index, const std::string& documentPath);
    std::string DocumentSymbols(const source_index::Index& index, const std::string& documentPath,
                                const std::string& documentUri, const std::vector<const AnalysisSymbol*>& symbols,
                                bool hierarchical);
    std::string FoldingRanges(const source_index::Index& index);
    std::string SelectionRanges(const source_index::Index& index, const jsonxx::Object& params);
}