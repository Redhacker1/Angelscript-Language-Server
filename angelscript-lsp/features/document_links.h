#pragma once

#include "compiler/source_index.h"

#include <string>
#include <vector>

namespace angelscript_lsp::features::document_links {
    struct Link {
        source_index::Position start;
        source_index::Position end;
        std::string targetPath;
    };

    std::vector<Link> Compute(const source_index::Index& index, const std::string& documentPath);
}