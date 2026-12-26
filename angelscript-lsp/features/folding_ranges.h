#pragma once

#include "compiler/source_index.h"

#include <cstddef>
#include <vector>

namespace angelscript_lsp::features::folding_ranges {
    struct Range {
        std::size_t startLine = 0;
        std::size_t endLine = 0;
    };

    std::vector<Range> Compute(const source_index::Index& index);
}