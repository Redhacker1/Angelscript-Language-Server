#include "selection_ranges.h"

namespace angelscript_lsp::features::selection_ranges {
    std::vector<Range> Compute(const source_index::Index& index, const source_index::Position position) {
        const auto offset = source_index::OffsetAt(index, position);
        const auto ranges = source_structure::SelectionRangesAt(index.structure, offset);
        std::vector<source_structure::ByteRange> chain;
        for (const auto& range : ranges)
            if (chain.empty() || (range.start <= chain.back().start && range.end >= chain.back().end))
                chain.push_back(range);
        if (chain.empty()) chain.push_back({offset, offset});

        std::vector<Range> result;
        result.reserve(chain.size());
        for (const auto& range : chain) {
            const auto [start, end] = source_index::PositionsAt(index, range.start, range.end);
            result.push_back({start, end});
        }
        return result;
    }
}