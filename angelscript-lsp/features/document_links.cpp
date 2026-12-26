#include "document_links.h"

#include <filesystem>
#include <string_view>
#include <system_error>

namespace angelscript_lsp::features::document_links {
    std::vector<Link> Compute(const source_index::Index& index, const std::string& documentPath) {
        std::vector<Link> result;
        for (const auto start : index.lineStarts) {
            const auto end = source_index::LineEnd(index, start);
            const auto text = std::string_view(index.sourceText).substr(start, end - start);
            const auto directive = text.find("#include");
            if (directive == std::string_view::npos) continue;
            const auto delimiter = text.find_first_of("\"<", directive + 8);
            if (delimiter == std::string_view::npos) continue;
            const char closing = text[delimiter] == '<' ? '>' : '\"';
            const auto pathEnd = text.find(closing, delimiter + 1);
            if (pathEnd == std::string_view::npos || pathEnd == delimiter + 1) continue;
            const auto includePath = std::string(text.substr(delimiter + 1, pathEnd - delimiter - 1));
            const auto resolved = std::filesystem::path(documentPath).parent_path() / std::filesystem::path(includePath);
            std::error_code error;
            if (!std::filesystem::is_regular_file(resolved, error) || error) continue;
            result.push_back({
                source_index::PositionAt(index, start + delimiter + 1),
                source_index::PositionAt(index, start + pathEnd),
                resolved.string()
            });
        }
        return result;
    }
}