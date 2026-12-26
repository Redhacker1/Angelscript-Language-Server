#ifndef ANGELSCRIPT_LSP_SOURCE_INDEX_H
#define ANGELSCRIPT_LSP_SOURCE_INDEX_H

#include "source_structure.h"

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace angelscript_lsp::source_index {
    struct Position {
        std::size_t line = 0;
        std::size_t character = 0;
    };

    enum class ParserMode {
        EnginePreferred,
        TokenOnly,
        None
    };

    struct BuildOptions {
        std::string sectionName = "<source>";
        ParserMode parserMode = ParserMode::EnginePreferred;
        bool maskQuotedValues = true;
        bool matchDelimiters = true;
        bool buildScopeFacts = true;
        bool buildIdentifierIndex = true;
        bool utf8Positions = false;
    };

    struct TypeScope {
        std::string name;
        std::size_t keywordToken = 0;
        std::size_t nameToken = 0;
        std::size_t openToken = 0;
        std::size_t bodyStart = 0;
        std::size_t bodyEnd = 0;
    };

    struct Index {
        std::string sourceText;
        std::string maskedCode;
        bool utf8Positions = false;
        std::vector<script_tokenizer::Token> tokens;
        std::map<std::string, std::vector<std::size_t>> identifierTokens;
        std::vector<std::size_t> lineStarts;
        std::vector<std::size_t> matchingDelimiters;
        std::vector<std::size_t> functionNameTokens;
        std::vector<TypeScope> typeScopes;
        source_structure::Document structure;
    };

    Index Build(const asIScriptEngine& engine, const std::string& source, const BuildOptions& options = {});
    std::size_t CharacterLength(std::string_view text, bool utf8Positions);
    std::size_t OffsetAt(std::string_view source, const Position& position, bool utf8Positions);
    Position PositionAt(const Index& index, std::size_t offset);
    std::pair<Position, Position> PositionsAt(const Index& index, std::size_t start, std::size_t end);
    std::size_t OffsetAt(const Index& index, const Position& position);
    std::size_t LineStart(const Index& index, std::size_t line);
    std::size_t LineEnd(const Index& index, std::size_t start);
    std::string LineText(const Index& index, std::size_t line);
    const TypeScope* EnclosingTypeAt(const Index& index, std::size_t offset);
}

#endif