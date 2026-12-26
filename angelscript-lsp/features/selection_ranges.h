#pragma once

#include "compiler/source_index.h"

#include <vector>

namespace angelscript_lsp::features::selection_ranges {
    struct Range {
        source_index::Position start;
        source_index::Position end;
    };

    std::vector<Range> Compute(const source_index::Index& index, source_index::Position position);
}