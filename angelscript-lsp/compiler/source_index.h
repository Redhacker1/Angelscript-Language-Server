#ifndef ANGELSCRIPT_LSP_SOURCE_INDEX_H
#define ANGELSCRIPT_LSP_SOURCE_INDEX_H

#include "source_structure.h"

#include <cstddef>
#include <map>
#include <string>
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
        std::vector<script_tokenizer::Token> tokens;
        std::map<std::string, std::vector<std::size_t>> identifierTokens;
        std::vector<std::size_t> lineStarts;
        std::vector<std::size_t> matchingDelimiters;
        std::vector<std::size_t> braceEndOffsets;
        std::vector<std::size_t> functionNameTokens;
        std::vector<TypeScope> typeScopes;
        source_structure::Document structure;
    };

    Index Build(const asIScriptEngine& engine, const std::string& source, const BuildOptions& options = {});
    Position PositionAt(const Index& index, std::size_t offset);
    std::size_t OffsetAt(const Index& index, const Position& position);
    std::size_t LineStart(const Index& index, std::size_t line);
    std::size_t LineEnd(const Index& index, std::size_t start);
    std::string LineText(const Index& index, std::size_t line);
    const TypeScope* EnclosingTypeAt(const Index& index, std::size_t offset);
}

#endif