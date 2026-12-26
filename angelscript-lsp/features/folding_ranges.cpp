#include "folding_ranges.h"

namespace angelscript_lsp::features::folding_ranges {
    std::vector<Range> Compute(const source_index::Index& index) {
        std::vector<Range> result;
        for (const auto& range : source_structure::FoldableRanges(index.structure)) {
            const auto [start, end] = source_index::PositionsAt(index, range.start, range.end);
            auto endLine = end.line;
            if (end.character == 0 && endLine > start.line) --endLine;
            if (endLine > start.line) result.push_back({start.line, endLine});
        }
        return result;
    }
}