#include "text_document.h"

#include "analysis_json.h"
#include "features/document_links.h"
#include "features/document_symbols.h"
#include "features/folding_ranges.h"
#include "features/selection_ranges.h"
#include "path_utils.h"
#include "script_tokenizer.h"
#include "string_utils.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

namespace angelscript_lsp::features::text_document {
    namespace {
        using source_index::Position;

        int IntegerField(const jsonxx::Object& object, const std::string& key, const int fallback = 0) {
            return object.has<jsonxx::Number>(key)
                       ? static_cast<int>(object.get<jsonxx::Number>(key))
                       : fallback;
        }

        bool BooleanField(const jsonxx::Object& object, const std::string& key, const bool fallback) {
            return object.has<jsonxx::Boolean>(key) ? object.get<jsonxx::Boolean>(key) : fallback;
        }

        Position ReadPosition(const jsonxx::Object& object) {
            return {
                static_cast<std::size_t>(std::max(0, IntegerField(object, "line"))),
                static_cast<std::size_t>(std::max(0, IntegerField(object, "character")))
            };
        }

        std::optional<std::pair<Position, Position>> ReadRange(const jsonxx::Object& object) {
            if (!object.has<jsonxx::Object>("start") || !object.has<jsonxx::Object>("end")) return std::nullopt;
            return std::make_pair(ReadPosition(object.get<jsonxx::Object>("start")),
                                  ReadPosition(object.get<jsonxx::Object>("end")));
        }

        bool IsIdentifier(const script_tokenizer::Token& token) {
            return !token.text.empty() && string_utils::IsIdentifierStart(token.text.front());
        }
    }

    std::string Formatting(const source_index::Index& index, const jsonxx::Object& params, const bool rangeOnly) {
        std::size_t firstLine = 0;
        std::size_t lastLine = index.lineStarts.empty() ? 0 : index.lineStarts.size() - 1;
        if (rangeOnly) {
            if (!params.has<jsonxx::Object>("range")) return "[]";
            const auto range = ReadRange(params.get<jsonxx::Object>("range"));
            if (!range) return "[]";
            firstLine = range->first.line;
            lastLine = range->second.line;
            if (firstLine > lastLine) std::swap(firstLine, lastLine);
        }
        const auto options = params.has<jsonxx::Object>("options")
                                 ? params.get<jsonxx::Object>("options")
                                 : jsonxx::Object();
        const auto tabSize = std::clamp(IntegerField(options, "tabSize", 4), 1, 16);
        const bool insertSpaces = BooleanField(options, "insertSpaces", true);
        const std::string indentUnit(static_cast<std::size_t>(insertSpaces ? tabSize : 1),
                                     insertSpaces ? ' ' : '\t');
        std::vector<std::optional<std::size_t>> firstTokens(index.lineStarts.size());
        std::vector<int> depths(index.lineStarts.size(), 0);
        int depth = 0;
        for (const auto& token : index.tokens) {
            const auto line = source_index::PositionAt(index, token.start).line;
            if (line >= firstTokens.size()) continue;
            const bool firstTokenOnLine = !firstTokens[line];
            if (firstTokenOnLine) {
                firstTokens[line] = token.start;
                depths[line] = std::max(0, depth - (token.text == "}" ? 1 : 0));
            }
            if (token.text == "}") depth = std::max(0, depth - 1);
            else if (token.text == "{") ++depth;
        }

        analysis_json::JsonArrayBuilder edits;
        for (std::size_t line = firstLine; line <= lastLine && line < index.lineStarts.size(); ++line) {
            if (!firstTokens[line]) continue;
            const auto lineStart = index.lineStarts[line];
            const auto tokenStart = *firstTokens[line];
            std::string replacement;
            replacement.reserve(static_cast<std::size_t>(depths[line]) * indentUnit.size());
            for (int level = 0; level < depths[line]; ++level) replacement += indentUnit;
            if (tokenStart == lineStart && replacement.empty()) continue;
            if (tokenStart > lineStart && index.sourceText.substr(lineStart, tokenStart - lineStart) == replacement)
                continue;
            const auto start = source_index::PositionAt(index, lineStart);
            const auto end = source_index::PositionAt(index, tokenStart);
            edits.Raw(analysis_json::JsonObjectBuilder()
                .Raw("range", analysis_json::RangeJson(start, end))
                .String("newText", replacement)
                .Finish());
        }
        return edits.Finish();
    }

    std::string CodeActions(const source_index::Index& index, const std::string& documentUri,
                            const std::vector<ConversionHint>& hints, const jsonxx::Object& params) {
        if (!params.has<jsonxx::Object>("range")) return "[]";
        const auto range = ReadRange(params.get<jsonxx::Object>("range"));
        if (!range) return "[]";
        const auto start = source_index::OffsetAt(index, range->first);
        const auto end = source_index::OffsetAt(index, range->second);
        analysis_json::JsonArrayBuilder result;
        for (const auto& hint : hints) {
            if (hint.offset < start || hint.offset > end || hint.targetType.empty() ||
                (hint.targetType != "int" && hint.targetType != "uint" && hint.targetType != "float" &&
                 hint.targetType != "double"))
                continue;
            const auto token = std::lower_bound(index.tokens.begin(), index.tokens.end(), hint.offset,
                [](const script_tokenizer::Token& candidate, const std::size_t offset) {
                    return candidate.start < offset;
                });
            if (token == index.tokens.end()) continue;
            const auto tokenIndex = static_cast<std::size_t>(token - index.tokens.begin());
            if (token->start != hint.offset ||
                (tokenIndex > 0 && (index.tokens[tokenIndex - 1].text == "." ||
                                    index.tokens[tokenIndex - 1].text == "::")) ||
                (tokenIndex + 1 < index.tokens.size() &&
                 index.tokens[tokenIndex + 1].text != ";" &&
                 index.tokens[tokenIndex + 1].text != "," &&
                 index.tokens[tokenIndex + 1].text != ")") ||
                !(token->tokenClass == asTC_IDENTIFIER ? IsIdentifier(*token) :
                  token->tokenClass == asTC_VALUE && !token->text.empty() &&
                      std::isdigit(static_cast<unsigned char>(token->text.front()))))
                continue;
            const auto tokenStart = source_index::PositionAt(index, token->start);
            const auto tokenEnd = source_index::PositionAt(index, token->end);
            const auto edits = analysis_json::JsonArrayBuilder()
                .Raw(analysis_json::JsonObjectBuilder()
                    .Raw("range", analysis_json::RangeJson(tokenStart, tokenEnd))
                    .String("newText", "cast<" + hint.targetType + ">( " + token->text + ")")
                    .Finish())
                .Finish();
            const auto changes = analysis_json::JsonObjectBuilder().Raw(documentUri, edits).Finish();
            const auto edit = analysis_json::JsonObjectBuilder().Raw("changes", changes).Finish();
            result.Raw(analysis_json::JsonObjectBuilder()
                .String("title", "Cast expression to " + hint.targetType)
                .String("kind", "quickfix")
                .Boolean("isPreferred", true)
                .Raw("edit", edit)
                .Finish());
        }
        return result.Finish();
    }

    std::string DocumentLinks(const source_index::Index& index, const std::string& documentPath) {
        analysis_json::JsonArrayBuilder result;
        for (const auto& link : document_links::Compute(index, documentPath)) {
            result.Raw(analysis_json::JsonObjectBuilder()
                .Raw("range", analysis_json::RangeJson(link.start, link.end))
                .String("target", path_utils::UriFromPath(link.targetPath))
                .Finish());
        }
        return result.Finish();
    }

    std::string DocumentSymbols(const source_index::Index& index, const std::string& documentPath,
                                const std::string& documentUri, const std::vector<const AnalysisSymbol*>& symbols,
                                const bool hierarchical) {
        return document_symbols::Compute(index, documentPath, documentUri, symbols, hierarchical);
    }

    std::string FoldingRanges(const source_index::Index& index) {
        analysis_json::JsonArrayBuilder result;
        for (const auto& range : folding_ranges::Compute(index)) {
            result.Raw(analysis_json::JsonObjectBuilder()
                .Number("startLine", range.startLine)
                .Number("endLine", range.endLine)
                .String("kind", "region")
                .Finish());
        }
        return result.Finish();
    }

    std::string SelectionRanges(const source_index::Index& index, const jsonxx::Object& params) {
        if (!params.has<jsonxx::Array>("positions")) return "[]";
        const auto& positions = params.get<jsonxx::Array>("positions");
        analysis_json::JsonArrayBuilder result;
        for (std::size_t indexInArray = 0; indexInArray < positions.size(); ++indexInArray) {
            const auto position = ReadPosition(positions.get<jsonxx::Object>(static_cast<unsigned int>(indexInArray)));
            const auto chain = selection_ranges::Compute(index, position);
            std::string parent = "null";
            for (auto range = chain.rbegin(); range != chain.rend(); ++range) {
                parent = analysis_json::JsonObjectBuilder()
                    .Raw("range", analysis_json::RangeJson(range->start, range->end))
                    .Raw("parent", parent)
                    .Finish();
            }
            result.Raw(parent);
        }
        return result.Finish();
    }
}