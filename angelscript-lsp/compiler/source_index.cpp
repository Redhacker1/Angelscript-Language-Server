#include "source_index.h"
#include "../string_utils.h"

#include <algorithm>

namespace angelscript_lsp::source_index {
    namespace {
        std::size_t Utf8CharacterSize(const unsigned char lead) {
            if ((lead & 0x80) == 0) return 1;
            if ((lead & 0xE0) == 0xC0) return 2;
            if ((lead & 0xF0) == 0xE0) return 3;
            if ((lead & 0xF8) == 0xF0) return 4;
            return 1;
        }

        void MatchDelimiters(Index& index) {
            index.matchingDelimiters.resize(index.tokens.size(), index.tokens.size());
            std::vector<std::size_t> delimiterStack;
            for (std::size_t tokenIndex = 0; tokenIndex < index.tokens.size(); ++tokenIndex) {
                const auto& text = index.tokens[tokenIndex].text;
                if (text == "(" || text == "[" || text == "{")
                    delimiterStack.push_back(tokenIndex);
                else if (text == ")" || text == "]" || text == "}") {
                    if (delimiterStack.empty()) continue;
                    const auto openIndex = delimiterStack.back();
                    const auto& open = index.tokens[openIndex].text;
                    if ((open == "(" && text == ")") || (open == "[" && text == "]") ||
                        (open == "{" && text == "}")) {
                        index.matchingDelimiters[openIndex] = tokenIndex;
                        index.matchingDelimiters[tokenIndex] = openIndex;
                        delimiterStack.pop_back();
                    }
                }
            }
        }

        bool IsIdentifier(const script_tokenizer::Token& token) {
            return string_utils::HasIdentifierStart(token.text);
        }

        std::size_t FunctionNameBeforeBody(const std::vector<script_tokenizer::Token>& tokens,
                                           const std::size_t brace) {
            if (!brace) return tokens.size();
            auto close = brace;
            if (tokens[close - 1].text == "const") --close;
            if (!close || tokens[close - 1].text != ")") return tokens.size();
            int depth = 1;
            auto open = close - 1;
            while (open && depth) {
                --open;
                if (tokens[open].text == ")") ++depth;
                else if (tokens[open].text == "(") --depth;
            }
            if (depth || !open || !IsIdentifier(tokens[open - 1])) return tokens.size();
            const auto& name = tokens[open - 1].text;
            if (name == "if" || name == "while" || name == "for" || name == "switch" || name == "catch")
                return tokens.size();
            return open - 1;
        }

        void BuildScopeFacts(Index& index) {
            index.functionNameTokens.resize(index.tokens.size(), index.tokens.size());
            for (std::size_t tokenIndex = 0; tokenIndex < index.tokens.size(); ++tokenIndex)
                if (index.tokens[tokenIndex].text == "{")
                    index.functionNameTokens[tokenIndex] = FunctionNameBeforeBody(index.tokens, tokenIndex);

            for (std::size_t tokenIndex = 0; tokenIndex + 2 < index.tokens.size(); ++tokenIndex) {
                const auto& keyword = index.tokens[tokenIndex].text;
                if ((keyword != "class" && keyword != "interface" && keyword != "struct") ||
                    !IsIdentifier(index.tokens[tokenIndex + 1]))
                    continue;
                auto openToken = tokenIndex + 2;
                while (openToken < index.tokens.size() && index.tokens[openToken].text != "{" &&
                       index.tokens[openToken].text != ";" && index.tokens[openToken].text != "}")
                    ++openToken;
                if (openToken == index.tokens.size() || index.tokens[openToken].text != "{") continue;
                const auto& name = index.tokens[tokenIndex + 1];
                const auto closeToken = openToken < index.matchingDelimiters.size()
                                            ? index.matchingDelimiters[openToken]
                                            : index.tokens.size();
                index.typeScopes.push_back({name.text, tokenIndex, tokenIndex + 1, openToken,
                                            index.tokens[openToken].end,
                                            closeToken < index.tokens.size() && closeToken > openToken
                                                ? index.tokens[closeToken].end
                                                : index.sourceText.size()});
            }
        }
    }

    namespace {
        struct CharacterPosition {
            std::size_t byteOffset = 0;
            std::size_t character = 0;
        };

        CharacterPosition PositionAtCharacter(const std::string_view text, const std::size_t character,
                                              const bool utf8Positions) {
            if (utf8Positions) {
                const auto offset = std::min(character, text.size());
                return {.byteOffset = offset, .character = offset};
            }

            CharacterPosition position;
            while (position.byteOffset < text.size() && position.character < character) {
                const auto size = std::min(Utf8CharacterSize(static_cast<unsigned char>(text[position.byteOffset])),
                                           text.size() - position.byteOffset);
                const std::size_t characterSize = size == 4 ? 2 : 1;
                if (characterSize > character - position.character) break;
                position.byteOffset += size;
                position.character += characterSize;
            }
            return position;
        }
    }

    std::size_t CharacterLength(const std::string_view text, const bool utf8Positions) {
        return PositionAtCharacter(text, text.size(), utf8Positions).character;
    }

    std::size_t OffsetAt(const std::string_view source, const Position& position, const bool utf8Positions) {
        std::size_t start = 0;
        for (std::size_t line = 0; line < position.line; ++line) {
            const auto newline = source.find('\n', start);
            if (newline == std::string_view::npos) break;
            start = newline + 1;
        }
        auto end = source.find('\n', start);
        if (end == std::string_view::npos) end = source.size();
        if (end > start && source[end - 1] == '\r') --end;
        const auto text = source.substr(start, end - start);
        return start + PositionAtCharacter(text, position.character, utf8Positions).byteOffset;
    }

    Index Build(const asIScriptEngine& engine, const std::string& source, const BuildOptions& options) {
        Index index;
        index.sourceText = source;
        index.utf8Positions = options.utf8Positions;
        index.tokens = script_tokenizer::Tokenize(engine, source, &index.maskedCode, options.maskQuotedValues);
        if (options.buildIdentifierIndex)
            for (std::size_t tokenIndex = 0; tokenIndex < index.tokens.size(); ++tokenIndex)
                if (index.tokens[tokenIndex].tokenClass == asTC_IDENTIFIER)
                    index.identifierTokens[index.tokens[tokenIndex].text].push_back(tokenIndex);

        index.lineStarts.push_back(0);
        for (std::size_t offset = 0; offset < source.size(); ++offset)
            if (source[offset] == '\n') index.lineStarts.push_back(offset + 1);

        if (options.matchDelimiters)
            MatchDelimiters(index);
        if (options.buildScopeFacts)
            BuildScopeFacts(index);

        if (options.parserMode != ParserMode::None) {
            const source_structure::ParseRequest request{
                &engine, index.sourceText, options.sectionName, index.tokens, index.maskedCode,
                index.matchingDelimiters};
            if (options.parserMode == ParserMode::TokenOnly)
                index.structure = source_structure::ParseTokens(index.sourceText, index.tokens,
                                                                 index.matchingDelimiters);
            else
                index.structure = source_structure::ParseDocument(request);
        }
        return index;
    }

    std::size_t LineStart(const Index& index, const std::size_t line) {
        return line < index.lineStarts.size() ? index.lineStarts[line] : index.sourceText.size();
    }

    std::size_t LineEnd(const Index& index, const std::size_t start) {
        auto end = index.sourceText.find('\n', start);
        if (end == std::string::npos)
            end = index.sourceText.size();
        if (end > start && index.sourceText[end - 1] == '\r')
            --end;
        return end;
    }

    std::size_t OffsetAt(const Index& index, const Position& position) {
        const auto line = std::min(position.line, index.lineStarts.size() - 1);
        const auto start = index.lineStarts[line];
        const auto end = LineEnd(index, start);
        const auto text = std::string_view(index.sourceText).substr(start, end - start);
        return start + PositionAtCharacter(text, position.character, index.utf8Positions).byteOffset;
    }

    Position PositionAt(const Index& index, std::size_t offset) {
        offset = std::min(offset, index.sourceText.size());
        const auto lineIterator = std::upper_bound(index.lineStarts.begin(), index.lineStarts.end(), offset);
        const auto line = static_cast<std::size_t>(lineIterator - index.lineStarts.begin() - 1);
        const auto start = index.lineStarts[line];
        const auto end = LineEnd(index, start);
        const auto characterEnd = std::min(offset, end);
        const auto text = std::string_view(index.sourceText).substr(start, characterEnd - start);
        return {.line = line, .character = CharacterLength(text, index.utf8Positions)};
    }

    std::pair<Position, Position> PositionsAt(const Index& index, const std::size_t start,
                                              const std::size_t end) {
        return {PositionAt(index, start), PositionAt(index, end)};
    }

    std::string LineText(const Index& index, const std::size_t line) {
        const auto start = LineStart(index, line);
        if (start >= index.sourceText.size()) return {};
        return index.sourceText.substr(start, LineEnd(index, start) - start);
    }

    const TypeScope* EnclosingTypeAt(const Index& index, const std::size_t offset) {
        const TypeScope* enclosing = nullptr;
        std::size_t smallestRegion = index.sourceText.size() + 1;
        for (const auto& scope : index.typeScopes) {
            if (scope.bodyStart > offset || offset > scope.bodyEnd) continue;
            if (const auto regionSize = scope.bodyEnd - scope.bodyStart; regionSize < smallestRegion) {
                smallestRegion = regionSize;
                enclosing = &scope;
            }
        }
        return enclosing;
    }
}