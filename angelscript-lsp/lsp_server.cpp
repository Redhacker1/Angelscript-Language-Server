#include "lsp_server.h"

#include "analysis.h"
#include "analysis_engine.h"
#include "analysis_json.h"
#include "jsonxx.h"
#include "compiler/source_index.h"
#include "compiler/source_structure.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
    namespace fs = std::filesystem;
    using script_tokenizer::Token;
    using script_tokenizer::Tokenize;

    bool TraceEnabled() {
        static const bool enabled = std::getenv("ANGELSCRIPT_LSP_TRACE") != nullptr;
        return enabled;
    }

    void Trace(const std::string &message) {
        if (TraceEnabled())
            std::cerr << "[AngelScript LSP] " << message << '\n' << std::flush;
    }

    constexpr std::size_t MaximumMessageSize = 64 * 1024 * 1024;

    using Position = angelscript_lsp::source_index::Position;

    struct DocumentSourceIndex;

    struct Document {
        std::string uri;
        std::string path;
        std::string text;
        int version = 0;
        bool analysisCurrent = false;
        mutable std::shared_ptr<const DocumentSourceIndex> sourceIndex;
    };

    struct ConversionHint {
        std::string path;
        std::size_t offset = 0;
        std::string targetType;
    };

    struct Symbol : AnalysisSymbol {
        bool sourceIndexed = false;

        Symbol() = default;
        Symbol(AnalysisSymbol&& analysis, const bool isSourceIndexed)
            : AnalysisSymbol(std::move(analysis)), sourceIndexed(isSourceIndexed) {
        }
    };

    struct ReflectedFunctionSnapshot {
        Symbol function;
        std::shared_ptr<const DocumentSourceIndex> sourceIndex;
    };

    std::string JsonQuote(const std::string &value) {
        return analysis_json::Quote(value);
    }

    template<typename Object>
    std::string StringField(const Object &object, const std::string &key, const std::string &fallback = {}) {
        return object.template has<jsonxx::String>(key) ? object.template get<jsonxx::String>(key) : fallback;
    }

    template<typename Object>
    int IntegerField(const Object &object, const std::string &key, int fallback = 0) {
        return object.template has<jsonxx::Number>(key)
                   ? static_cast<int>(object.template get<jsonxx::Number>(key))
                   : fallback;
    }

    template<typename Object>
    bool BooleanField(const Object &object, const std::string &key, bool fallback) {
        return object.template has<jsonxx::Boolean>(key) ? object.template get<jsonxx::Boolean>(key) : fallback;
    }

    std::string Lower(std::string value) {
        std::ranges::transform(value, value.begin(), [](const unsigned char character) {
            return static_cast<char>(std::tolower(character));
        });
        return value;
    }

    std::string PercentDecode(const std::string &value) {
        std::string result;
        result.reserve(value.size());
        for (std::size_t index = 0; index < value.size(); ++index) {
            if (value[index] == '%' && index + 2 < value.size()) {
                auto hex = [](const char character) -> int {
                    if (character >= '0' && character <= '9') return character - '0';
                    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
                    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
                    return -1;
                };
                const int high = hex(value[index + 1]);
                const int low = hex(value[index + 2]);
                if (high >= 0 && low >= 0) {
                    result.push_back(static_cast<char>((high << 4) | low));
                    index += 2;
                    continue;
                }
            }
            result.push_back(value[index]);
        }
        return result;
    }

    std::string PathFromUri(std::string uri) {
        constexpr char prefix[] = "file://";
        if (uri.compare(0, sizeof(prefix) - 1, prefix) == 0)
            uri.erase(0, sizeof(prefix) - 1);
        uri = PercentDecode(uri);
#ifdef _WIN32
        std::replace(uri.begin(), uri.end(), '/', '\\');
        if (uri.size() >= 3 && uri[0] == '\\' && std::isalpha(static_cast<unsigned char>(uri[1])) && uri[2] == ':')
            uri.erase(uri.begin());
#else
        if (uri.empty() || uri.front() != '/')
            uri.insert(uri.begin(), '/');
#endif
        return fs::path(uri).lexically_normal().string();
    }

    std::string UriFromPath(std::string path) {
        std::ranges::replace(path, '\\', '/');
#ifdef _WIN32
        if (path.size() >= 2 && path[1] == ':')
            path.insert(path.begin(), '/');
#else
        if (path.empty() || path.front() != '/')
            path.insert(path.begin(), '/');
#endif
        std::ostringstream uri;
        uri << "file://";
        constexpr char hex[] = "0123456789ABCDEF";
        for (const unsigned char character: path) {
            if (std::isalnum(character) || character == '/' || character == ':' || character == '-' || character == '_'
                ||
                character == '.' || character == '~')
                uri << static_cast<char>(character);
            else
                uri << '%' << hex[character >> 4] << hex[character & 15];
        }
        return uri.str();
    }

    std::size_t Utf8CharacterSize(const unsigned char lead) {
        if ((lead & 0x80) == 0) return 1;
        if ((lead & 0xE0) == 0xC0) return 2;
        if ((lead & 0xF0) == 0xE0) return 3;
        if ((lead & 0xF8) == 0xF0) return 4;
        return 1;
    }

    std::size_t Utf16Length(const std::string &text, const std::size_t begin, const std::size_t end) {
        std::size_t length = 0;
        for (std::size_t index = begin; index < end;) {
            const auto size = std::min(Utf8CharacterSize(static_cast<unsigned char>(text[index])), end - index);
            length += size == 4 ? 2 : 1;
            index += size;
        }
        return length;
    }

    std::size_t Utf16LengthForByteColumn(const std::string &text, std::size_t byteColumn) {
        byteColumn = std::min(byteColumn, text.size());
        std::size_t length = 0;
        for (std::size_t index = 0; index < byteColumn;) {
            const auto size = Utf8CharacterSize(static_cast<unsigned char>(text[index]));
            if (index + size > byteColumn) break;
            length += size == 4 ? 2 : 1;
            index += size;
        }
        return length;
    }

    std::size_t LineStart(const std::string &text, std::size_t line) {
        std::size_t start = 0;
        while (line-- > 0) {
            const auto newline = text.find('\n', start);
            if (newline == std::string::npos)
                return text.size();
            start = newline + 1;
        }
        return start;
    }

    std::size_t LineEnd(const std::string &text, const std::size_t start) {
        auto end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        if (end > start && text[end - 1] == '\r')
            --end;
        return end;
    }

    std::size_t OffsetAt(const std::string &text, const Position &position) {
        const auto start = LineStart(text, position.line);
        const auto end = LineEnd(text, start);
        std::size_t offset = start;
        std::size_t units = 0;
        while (offset < end && units < position.character) {
            const auto size = std::min(Utf8CharacterSize(static_cast<unsigned char>(text[offset])), end - offset);
            const std::size_t nextUnits = size == 4 ? 2 : 1;
            if (units + nextUnits > position.character)
                break;
            units += nextUnits;
            offset += size;
        }
        return offset;
    }

    Position PositionAt(const std::string &text, std::size_t offset) {
        offset = std::min(offset, text.size());
        const auto line = static_cast<std::size_t>(std::count(text.begin(), text.begin() + offset, '\n'));
        const auto start = LineStart(text, line);
        return {.line = line, .character = Utf16Length(text, start, offset)};
    }

    Position ReadPosition(const jsonxx::Object &object) {
        return {
            static_cast<std::size_t>(std::max(0, IntegerField(object, "line"))),
            static_cast<std::size_t>(std::max(0, IntegerField(object, "character")))
        };
    }

    std::size_t OffsetAt(const DocumentSourceIndex &sourceIndex, const Position &position);
    std::size_t IdentifierTokenAt(const DocumentSourceIndex &sourceIndex, std::size_t offset);

    std::size_t ClosingBrace(const std::string &code, const std::size_t open) {
        int depth = 1;
        for (std::size_t index = open + 1; index < code.size(); ++index) {
            if (code[index] == '{') ++depth;
            else if (code[index] == '}' && --depth == 0) return index + 1;
        }
        return code.size();
    }

    bool IdentifierStart(const unsigned char ch) {
        return std::isalpha(ch) || ch == '_';
    }

    bool IdentifierPart(const unsigned char ch) {
        return std::isalnum(ch) || ch == '_';
    }

    bool IsIdentifier(const Token &token) {
        return !token.text.empty() && IdentifierStart(static_cast<unsigned char>(token.text[0]));
    }

    // This deliberately recognizes only a declaration's type prefix. It is a
    // tolerant fallback for broken buffers, not a replacement for the compiler.
    std::size_t EndOfType(const std::vector<Token> &tokens, std::size_t index) {
        while (index < tokens.size() && (tokens[index].text == "const" || tokens[index].text == "shared" ||
                                         tokens[index].text == "external" || tokens[index].text == "private" || tokens[
                                             index].text == "protected" ||
                                         tokens[index].text == "final" || tokens[index].text == "abstract"))
            ++index;
        if (index >= tokens.size() || !IsIdentifier(tokens[index])) return index;
        ++index;
        while (index + 1 < tokens.size() && tokens[index].text == "::" && IsIdentifier(tokens[index + 1])) index += 2;
        if (index < tokens.size() && tokens[index].text == "<") {
            int depth = 1;
            ++index;
            while (index < tokens.size() && depth > 0) {
                if (tokens[index].text == "<") ++depth;
                else if (tokens[index].text == ">") --depth;
                else if (tokens[index].text == ";" || tokens[index].text == "{" || tokens[index].text == "}") return
                        tokens.size();
                ++index;
            }
            if (depth) return tokens.size();
        }
        while (index < tokens.size()) {
            if (tokens[index].text == "@" || tokens[index].text == "const") ++index;
            else if (tokens[index].text == "&") {
                ++index;
                if (index < tokens.size() && (tokens[index].text == "in" || tokens[index].text == "out" ||
                    tokens[index].text == "inout"))
                    ++index;
            }
            else if (index + 1 < tokens.size() && tokens[index].text == "[" && tokens[index + 1].text == "]")
                index += 2;
            else break;
        }
        return index;
    }

    std::string DeclaredType(const std::vector<Token> &tokens, std::size_t begin, const std::size_t end,
                             const bool unwrapArray) {
        while (begin < end && (tokens[begin].text == "const" || tokens[begin].text == "shared" ||
                               tokens[begin].text == "external" || tokens[begin].text == "private" ||
                               tokens[begin].text == "protected" || tokens[begin].text == "final" ||
                               tokens[begin].text == "abstract"))
            ++begin;
        if (begin >= end) return {};
        if (unwrapArray) {
            if (tokens[begin].text == "array" && begin + 1 < end && tokens[begin + 1].text == "<")
                begin += 2;
            else {
                bool array = false;
                for (std::size_t index = begin; index + 1 < end; ++index)
                    if (tokens[index].text == "[" && tokens[index + 1].text == "]") array = true;
                if (!array) return {};
            }
        }
        if (begin >= end || !IsIdentifier(tokens[begin])) return {};
        std::string name = tokens[begin++].text;
        while (begin + 1 < end && tokens[begin].text == "::" && IsIdentifier(tokens[begin + 1])) {
            name += "::" + tokens[begin + 1].text;
            begin += 2;
        }
        return name;
    }

    std::string TypeNameOf(const asIScriptEngine &engine, const std::string &declaration,
                           const bool unwrapArray = false) {
        const auto tokens = Tokenize(engine, declaration);
        return DeclaredType(tokens, 0, tokens.size(), unwrapArray);
    }

    struct ArgumentTokenRanges {
        std::vector<std::pair<std::size_t, std::size_t>> ranges;
        std::size_t closingIndex = 0;
        std::size_t separators = 0;
        bool closed = false;
    };

    template<typename IsTemplateOpen>
    ArgumentTokenRanges SplitArguments(const std::vector<Token>& tokens, const std::size_t openIndex,
                                       const std::size_t end, IsTemplateOpen isTemplateOpen) {
        ArgumentTokenRanges result;
        result.closingIndex = std::min(end, tokens.size());
        if (openIndex >= result.closingIndex || tokens[openIndex].text != "(") return result;
        int outerParentheses = 1;
        for (auto index = openIndex + 1; index < result.closingIndex; ++index) {
            if (tokens[index].text == "(") ++outerParentheses;
            else if (tokens[index].text == ")" && --outerParentheses == 0) {
                result.closingIndex = index;
                result.closed = true;
                break;
            }
        }
        auto argumentStart = openIndex + 1;
        int parentheses = 0;
        int brackets = 0;
        int braces = 0;
        int angles = 0;
        for (auto index = argumentStart; index < result.closingIndex; ++index) {
            const auto& text = tokens[index].text;
            if (text == "," && parentheses == 0 && brackets == 0 && braces == 0 && angles == 0) {
                result.ranges.emplace_back(argumentStart, index);
                ++result.separators;
                argumentStart = index + 1;
                continue;
            }
            if (text == "(") ++parentheses;
            else if (text == ")") --parentheses;
            else if (text == "[") ++brackets;
            else if (text == "]") --brackets;
            else if (text == "{") ++braces;
            else if (text == "}") --braces;
            else if (text == "<" && isTemplateOpen(tokens, index, result.closingIndex)) ++angles;
            else if (text == ">" && angles > 0) --angles;
            else if (text == ">>" && angles > 0) angles = std::max(0, angles - 2);
        }
        if (argumentStart < result.closingIndex)
            result.ranges.emplace_back(argumentStart, result.closingIndex);
        return result;
    }

    struct ReceiverDeclaration {
        std::string name;
        std::string type;
        std::string elementType;
        std::string displayType;
        std::size_t start;
        std::size_t scopeEnd;
        int functionRow;
        std::string functionName;
    };

    std::vector<ReceiverDeclaration> ReceiverDeclarations(const std::vector<Token> &tokens,
                                                           const std::vector<std::size_t> &functionNameTokens,
                                                           const std::vector<std::size_t> &braceEndOffsets,
                                                           const std::string &source) {
        const auto sourceEnd = source.size();
        std::vector<std::size_t> stack;
        std::vector<ReceiverDeclaration> result;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].text == "return" || tokens[index].text == "throw") continue;
            if (tokens[index].text == "{") stack.push_back(index);
            else if (tokens[index].text == "}" && !stack.empty()) stack.pop_back();
            if (index && tokens[index - 1].text != ";" && tokens[index - 1].text != "{" &&
                tokens[index - 1].text != "}" && tokens[index - 1].text != "(" &&
                tokens[index - 1].text != ",")
                continue;
            const auto nameIndex = EndOfType(tokens, index);
            if (nameIndex <= index || nameIndex + 1 >= tokens.size() || !IsIdentifier(tokens[nameIndex])) continue;
            const auto &following = tokens[nameIndex + 1].text;
            if (following != "=" && following != ";" && following != "," && following != ")") continue;
            auto scopeEnd = stack.empty() ? sourceEnd : braceEndOffsets[stack.back()];
            int functionRow = 0;
            std::string functionName;
            for (auto scope = stack.rbegin(); scope != stack.rend(); ++scope) {
                const auto name = functionNameTokens[*scope];
                if (name == tokens.size()) continue;
                functionRow = static_cast<int>(PositionAt(source, tokens[name].start).line + 1);
                functionName = tokens[name].text;
                break;
            }
            for (auto open = index; open > 0; --open) {
                if (tokens[open - 1].text == ";" || tokens[open - 1].text == "{" || tokens[open - 1].text == "}") break;
                if (tokens[open - 1].text != "(" || open < 2 || !IsIdentifier(tokens[open - 2])) continue;
                std::size_t close = open;
                int depth = 1;
                while (close < tokens.size() && depth) {
                    if (tokens[close].text == "(") ++depth;
                    else if (tokens[close].text == ")") --depth;
                    ++close;
                }
                if (close < tokens.size() && tokens[close].text == "const") ++close;
                if (!depth && close < tokens.size() && tokens[close].text == "{") {
                    scopeEnd = braceEndOffsets[close];
                    functionRow = static_cast<int>(PositionAt(source, tokens[open - 2].start).line + 1);
                    functionName = tokens[open - 2].text;
                }
                break;
            }
            const auto type = DeclaredType(tokens, index, nameIndex, false);
            if (!type.empty())
                result.push_back({
                    tokens[nameIndex].text, type, DeclaredType(tokens, index, nameIndex, true),
                    source.substr(tokens[index].start, tokens[nameIndex].start - tokens[index].start),
                    tokens[nameIndex].start, scopeEnd, functionRow, functionName
                });
        }
        return result;
    }

    struct DocumentSourceIndex : angelscript_lsp::source_index::Index {
        std::vector<ReceiverDeclaration> declarations;
    };

    std::size_t MatchingOpenDelimiter(const std::vector<Token>& tokens, const std::size_t closingIndex,
                                      const std::string& opening, const std::string& closing,
                                      const std::vector<std::size_t>& matchingDelimiters) {
        if (closingIndex >= tokens.size()) return tokens.size();
        if (matchingDelimiters.size() == tokens.size()) {
            const auto matching = matchingDelimiters[closingIndex];
            if (matching < closingIndex && tokens[matching].text == opening &&
                tokens[closingIndex].text == closing)
                return matching;
        }
        std::size_t depth = 1;
        for (auto index = closingIndex; index > 0;) {
            --index;
            if (tokens[index].text == closing) ++depth;
            else if (tokens[index].text == opening && --depth == 0) return index;
        }
        return tokens.size();
    }

    std::size_t MatchingCloseDelimiter(const std::vector<Token>& tokens, const std::size_t openingIndex,
                                       const std::string& opening, const std::string& closing,
                                       const std::vector<std::size_t>& matchingDelimiters) {
        if (openingIndex >= tokens.size()) return tokens.size();
        if (matchingDelimiters.size() == tokens.size()) {
            const auto matching = matchingDelimiters[openingIndex];
            if (matching > openingIndex && matching < tokens.size() &&
                tokens[openingIndex].text == opening && tokens[matching].text == closing)
                return matching;
        }
        std::size_t depth = 1;
        for (auto index = openingIndex + 1; index < tokens.size(); ++index) {
            if (tokens[index].text == opening) ++depth;
            else if (tokens[index].text == closing && --depth == 0) return index;
        }
        return tokens.size();
    }

    std::size_t ClosingDelimiterEnd(const std::string& code, const std::vector<Token>& tokens,
                                   const std::size_t openingIndex, const std::string& opening,
                                   const std::string& closing,
                                   const std::vector<std::size_t>& matchingDelimiters) {
        if (openingIndex >= tokens.size()) return code.size();
        const auto matching = MatchingCloseDelimiter(tokens, openingIndex, opening, closing, matchingDelimiters);
        return matching < tokens.size() ? tokens[matching].end : ClosingBrace(code, tokens[openingIndex].start);
    }

    DocumentSourceIndex BuildDocumentSourceIndex(const asIScriptEngine &engine, const std::string &source) {
        DocumentSourceIndex index;
        static_cast<angelscript_lsp::source_index::Index&>(index) = angelscript_lsp::source_index::Build(
            engine, source, {.sectionName = "<lsp-document>",
                             .parserMode = angelscript_lsp::source_index::ParserMode::EnginePreferred});
        index.declarations = ReceiverDeclarations(index.tokens, index.functionNameTokens,
                                                  index.braceEndOffsets, source);
        for (const auto* local : angelscript_lsp::source_structure::LocalDeclarations(index.structure)) {
            if (!local->hasScopeRange || local->name.empty() || local->type.empty()) continue;
            const auto existing = std::find_if(index.declarations.begin(), index.declarations.end(), [&](const auto& item) {
                return item.start == local->nameStart;
            });
            const auto functionRow = existing != index.declarations.end() ? existing->functionRow :
                (local->ownerFunction.empty() ? 0 :
                    static_cast<int>(PositionAt(source, local->ownerFunctionStart).line + 1));
            ReceiverDeclaration declaration{
                local->name, TypeNameOf(engine, local->type), TypeNameOf(engine, local->type, true),
                local->type, local->nameStart,
                local->scopeRange.end, functionRow,
                local->ownerFunction
            };
            if (declaration.type.empty()) continue;
            if (existing == index.declarations.end()) index.declarations.push_back(std::move(declaration));
            else *existing = std::move(declaration);
        }
        std::ranges::sort(index.declarations, [](const auto& left, const auto& right) {
            return left.start < right.start;
        });
        return index;
    }

    Position PositionAt(const DocumentSourceIndex &sourceIndex, const std::size_t byteOffset) {
        return angelscript_lsp::source_index::PositionAt(sourceIndex, byteOffset);
    }

    std::size_t OffsetAt(const DocumentSourceIndex &sourceIndex, const Position &position) {
        return angelscript_lsp::source_index::OffsetAt(sourceIndex, position);
    }

    std::size_t IdentifierTokenAt(const DocumentSourceIndex &sourceIndex, const std::size_t offset) {
        auto token = std::upper_bound(sourceIndex.tokens.begin(), sourceIndex.tokens.end(), offset,
                                      [](const std::size_t tokenOffset, const Token &candidate) {
                                          return tokenOffset < candidate.start;
                                      });
        if (token == sourceIndex.tokens.begin())
            return sourceIndex.tokens.size();
        --token;
        if (offset >= token->end || token->tokenClass != asTC_IDENTIFIER)
            return sourceIndex.tokens.size();
        return static_cast<std::size_t>(token - sourceIndex.tokens.begin());
    }

    std::string ReflectedFunctionHeader(const DocumentSourceIndex &sourceIndex,
                                        const std::string &functionName, const int functionRow) {
        const auto &tokens = sourceIndex.tokens;
        const auto &source = sourceIndex.sourceText;
        for (std::size_t body = 0; body < sourceIndex.functionNameTokens.size(); ++body) {
            const auto name = sourceIndex.functionNameTokens[body];
            if (name == tokens.size() || tokens[name].text != functionName ||
                static_cast<int>(PositionAt(sourceIndex, tokens[name].start).line + 1) != functionRow)
                continue;
            auto headerStart = name;
            while (headerStart && tokens[headerStart - 1].text != ";" && tokens[headerStart - 1].text != "{" &&
                   tokens[headerStart - 1].text != "}")
                --headerStart;
            return source.substr(tokens[headerStart].start, tokens[body].start - tokens[headerStart].start);
        }
        return {};
    }

    std::string DeclarationStatementText(const std::vector<Token> &tokens, const std::string &source,
                                         const ReceiverDeclaration &declaration) {
        if (declaration.functionName.empty()) return {};
        const auto name = std::lower_bound(tokens.begin(), tokens.end(), declaration.start,
                                           [](const Token &token, const std::size_t offset) {
                                               return token.start < offset;
                                           });
        if (name == tokens.end() || name->start != declaration.start || name->text != declaration.name) return {};
        auto begin = static_cast<std::size_t>(name - tokens.begin());
        while (begin && tokens[begin - 1].text != ";" && tokens[begin - 1].text != "{" &&
               tokens[begin - 1].text != "}" && tokens[begin - 1].text != "(" && tokens[begin - 1].text != ",")
            --begin;
        auto end = static_cast<std::size_t>(name - tokens.begin()) + 1;
        while (end < tokens.size() && tokens[end].text != ";" && tokens[end].text != "{" && tokens[end].text != "}") ++
                end;
        if (end == tokens.size() || tokens[end].text != ";") return {};
        return source.substr(tokens[begin].start, tokens[end].end - tokens[begin].start);
    }

    void AddLexicalSymbols(const Document &document, const DocumentSourceIndex &sourceIndex,
                           std::vector<Symbol> &symbols) {
        const auto &code = sourceIndex.maskedCode;
        const auto &tokens = sourceIndex.tokens;
        struct Region {
            std::string name;
            std::size_t start;
            std::size_t end;
        };
        std::vector<Region> classes;
        auto add = [&](const std::string &name, const std::string &kind, const std::string &detail,
                       const std::string &owner, const std::string &type, const std::string &returnType,
                       const std::size_t offset, const bool accessorProperty = false,
                       const bool objectMember = false) {
            if (accessorProperty && std::ranges::any_of(symbols, [&](const Symbol &symbol) {
                return symbol.accessorProperty && symbol.name == name && symbol.owner == owner &&
                       Lower(symbol.path) == Lower(document.path);
            }))
                return;
            const auto position = PositionAt(sourceIndex, offset);
            const auto column = offset - sourceIndex.lineStarts[position.line];
            if (std::ranges::any_of(symbols, [&](const Symbol &symbol) {
                return symbol.name == name && symbol.kind == kind && symbol.owner == owner &&
                       symbol.path == document.path && symbol.row == static_cast<int>(position.line + 1) &&
                       symbol.column == static_cast<int>(column + 1);
            }))
                return;
            symbols.emplace_back(AnalysisSymbol{
                name, kind, detail, owner, type, returnType, document.path,
                static_cast<int>(position.line + 1), static_cast<int>(column + 1), false, {}, {},
                accessorProperty, false, objectMember, {}
            }, true);
        };
        auto isFunctionParameter = [&](std::size_t declarationStart, const std::size_t nameIndex) {
            for (std::size_t open = nameIndex; open > 0; --open) {
                if (tokens[open - 1].text != "(") continue;
                open -= 1;
                if (open == 0 || !IsIdentifier(tokens[open - 1])) continue;
                std::size_t close = open + 1;
                int parentheses = 1;
                while (close < tokens.size() && parentheses) {
                    if (tokens[close].text == "(") ++parentheses;
                    else if (tokens[close].text == ")" && --parentheses == 0) break;
                    ++close;
                }
                auto after = close + 1;
                while (after < tokens.size() && (tokens[after].text == "const" || tokens[after].text == "override" ||
                                                 tokens[after].text == "final" || tokens[after].text == "property"))
                    ++after;
                if (!parentheses && after < tokens.size() &&
                    (tokens[after].text == "{" || tokens[after].text == ";") &&
                    tokens[open - 1].start < tokens[nameIndex].start &&
                    tokens[nameIndex].start < tokens[close].start)
                    return true;
            }
            return false;
        };
        for (const auto& scope : sourceIndex.typeScopes) {
            const auto keyword = scope.keywordToken;
            const auto open = scope.openToken;
            const auto& name = tokens[scope.nameToken];
            classes.push_back({scope.name, scope.bodyStart, scope.bodyEnd});
            std::string baseType;
            if (keyword + 2 < open && tokens[keyword + 2].text == ":") {
                auto baseEnd = keyword + 3;
                while (baseEnd < open && tokens[baseEnd].text != ",") ++baseEnd;
                baseType = DeclaredType(tokens, keyword + 3, baseEnd, false);
            }
            add(name.text, tokens[keyword].text, tokens[keyword].text + " " + name.text, {}, name.text, {}, name.start);
            symbols.back().baseType = std::move(baseType);
        }
        std::map<std::size_t, const angelscript_lsp::source_structure::Node *> parsedVariables;
        for (const auto *variable: angelscript_lsp::source_structure::VariableDeclarations(sourceIndex.structure)) {
            if (!variable || variable->type.empty()) continue;
            const auto name = std::lower_bound(tokens.begin(), tokens.end(), variable->nameStart,
                                               [](const Token &token, const std::size_t offset) {
                                                   return token.start < offset;
                                               });
            if (name == tokens.end() || name->start != variable->nameStart ||
                (name != tokens.begin() && ((name - 1)->text == "." || (name - 1)->text == "::")))
                continue;
            parsedVariables.emplace(variable->nameStart, variable);
            std::string owner;
            for (const auto &region: classes)
                if (region.start <= variable->nameStart && variable->nameStart < region.end) owner = region.name;
            const auto kind = owner.empty() ? "global" : "property";
            add(variable->name, kind, variable->type + " " + variable->name, owner, variable->type, {},
                variable->nameStart, false, !owner.empty());
        }
        for (const auto *local: angelscript_lsp::source_structure::LocalDeclarations(sourceIndex.structure)) {
            if (!local || local->type.empty() || local->type.find('=') != std::string::npos) continue;
            const auto *function = angelscript_lsp::source_structure::FindFunction(
                sourceIndex.structure, local->ownerFunctionStart, local->ownerFunction);
            const bool parameter = function && function->hasBodyRange && local->nameStart < function->bodyRange.start;
            const auto kind = parameter ? "parameter" : "global";
            add(local->name, kind, local->type + " " + local->name, {}, local->type, {}, local->nameStart);
        }
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (angelscript_lsp::source_structure::FunctionAt(sourceIndex.structure, tokens[i].start)) continue;
            if (tokens[i].text == "return" || tokens[i].text == "throw") continue;
            if (i && tokens[i - 1].text != ";" && tokens[i - 1].text != "{" && tokens[i - 1].text != "}" &&
                tokens[i - 1].text != "(" && tokens[i - 1].text != ",")
                continue;
            const auto nameIndex = EndOfType(tokens, i);
            if (nameIndex <= i || nameIndex + 1 >= tokens.size() || !IsIdentifier(tokens[nameIndex])) continue;
            if (tokens[nameIndex - 1].text == "." || tokens[nameIndex - 1].text == "::") continue;
            const auto &name = tokens[nameIndex];
            if (parsedVariables.contains(name.start)) continue;
            const auto &following = tokens[nameIndex + 1].text;
            if (following != "(" && following != ";" && following != "=" && following != "," && following != ")" &&
                following != "{")
                continue;
            if (following == "(" &&
                (name.text == "if" || name.text == "else" || name.text == "for" || name.text == "while" ||
                 name.text == "switch" || name.text == "catch" || name.text == "with"))
                continue;
            const auto type = code.substr(tokens[i].start, tokens[nameIndex - 1].end - tokens[i].start);
            std::string owner;
            for (const auto &region: classes)
                if (region.start <= name.start && name.start < region.end) owner = region.name;
            if (following == "(") {
                std::size_t end = nameIndex + 2;
                int depth = 1;
                while (end < tokens.size() && depth) {
                    if (tokens[end].text == "(") ++depth;
                    else if (tokens[end].text == ")") --depth;
                    else if (tokens[end].text == "{" || tokens[end].text == "}") break;
                    ++end;
                }
                if (depth || end >= tokens.size()) continue;
                auto after = end;
                bool propertyAccessor = false;
                while (after < tokens.size() && (tokens[after].text == "const" || tokens[after].text == "override" ||
                                                 tokens[after].text == "final" || tokens[after].text == "property")) {
                    propertyAccessor = propertyAccessor || tokens[after].text == "property";
                    ++after;
                }
                if (after >= tokens.size() || (tokens[after].text != ";" && tokens[after].text != "{")) continue;
                if (propertyAccessor && (name.text.compare(0, 4, "get_") == 0 || name.text.compare(0, 4, "set_") == 0)
                    &&
                    name.text.size() > 4) {
                    auto propertyType = type;
                    if (name.text.compare(0, 4, "set_") == 0 && type == "void") {
                        std::size_t parameterStart = nameIndex + 2;
                        int nested = 0;
                        for (std::size_t parameter = parameterStart; parameter + 1 < end; ++parameter) {
                            if (tokens[parameter].text == "<" || tokens[parameter].text == "(" || tokens[parameter].text
                                == "[") ++nested;
                            else if (tokens[parameter].text == ">" || tokens[parameter].text == ")" || tokens[parameter]
                                     .text == "]") --nested;
                            else if (tokens[parameter].text == "," && nested == 0) parameterStart = parameter + 1;
                        }
                        const auto valueName = EndOfType(tokens, parameterStart);
                        if (valueName > parameterStart && valueName < tokens.size())
                            propertyType = code.substr(tokens[parameterStart].start,
                                                       tokens[valueName - 1].end - tokens[parameterStart].start);
                    }
                    const auto propertyName = name.text.substr(4);
                    const auto detail = (propertyType.empty() ? std::string{} : propertyType + " ") +
                                        (owner.empty() ? propertyName : owner + "::" + propertyName);
                    add(propertyName, "property", detail, owner, propertyType, propertyType, name.start + 4,
                        true, !owner.empty());
                } else
                    add(name.text, owner.empty() ? "function" : "method",
                        code.substr(tokens[i].start, tokens[end - 1].end - tokens[i].start), owner, type, type,
                        name.start);
            } else if (following == "{") {
                const auto open = nameIndex + 1;
                if (open + 1 >= tokens.size() || (tokens[open + 1].text != "get" && tokens[open + 1].text != "set"))
                    continue;
                add(name.text, "property", type + " " + name.text, owner, type, {}, name.start,
                    true, !owner.empty());
            } else {
                const auto kind = isFunctionParameter(i, nameIndex)
                                      ? "parameter"
                                      : (owner.empty() ? "global" : "property");
                add(name.text, kind, type + " " + name.text, owner, type, {}, name.start,
                    false, kind == "property");
            }
        }
    }

    std::string SymbolKey(const Symbol &symbol) {
        return symbol.name + '\n' + symbol.kind + '\n' + symbol.path + '\n' +
               std::to_string(symbol.row) + '\n' + std::to_string(symbol.column);
    }

    int LspSymbolKind(const std::string &kind);

    struct OutlineNode {
        std::string name;
        std::string kind;
        std::string detail;
        std::size_t start = 0;
        std::size_t end = 0;
        std::size_t selectionStart = 0;
        std::size_t selectionEnd = 0;
        std::size_t bodyStart = 0;
        std::size_t bodyEnd = 0;
        bool scope = false;
        std::vector<OutlineNode> children;
    };

    std::size_t OffsetForSymbol(const Document &document, const Symbol &symbol) {
        if (symbol.row <= 0) return document.text.size();
        const auto line = static_cast<std::size_t>(symbol.row - 1);
        const auto lineStart = LineStart(document.text, line);
        const auto lineEnd = LineEnd(document.text, lineStart);
        return std::min(lineStart + static_cast<std::size_t>(std::max(0, symbol.column - 1)), lineEnd);
    }

    std::size_t FindNameToken(const std::vector<Token> &tokens, const Symbol &symbol, const std::size_t offset) {
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            const auto &token = tokens[index];
            if (token.start == offset && token.text == symbol.name)
                return index;
            if (symbol.accessorProperty && token.start + 4 == offset && token.text.size() > 4 &&
                (token.text.compare(0, 4, "get_") == 0 || token.text.compare(0, 4, "set_") == 0) &&
                token.text.substr(4) == symbol.name)
                return index;
        }
        return tokens.size();
    }

    std::size_t DeclarationStart(const std::vector<Token> &tokens, const std::size_t nameIndex) {
        std::size_t start = nameIndex;
        while (start > 0 && tokens[start - 1].text != ";" && tokens[start - 1].text != "{" &&
               tokens[start - 1].text != "}")
            --start;
        return tokens[start].start;
    }

    bool FindTypeScope(const std::string &code, const std::vector<Token> &tokens,
                       const std::vector<std::size_t> &matchingDelimiters, const std::size_t nameIndex,
                       OutlineNode &node) {
        if (nameIndex >= tokens.size()) return false;
        std::size_t keyword = nameIndex;
        while (keyword > 0) {
            const auto &text = tokens[keyword - 1].text;
            if (text == "class" || text == "interface" || text == "struct" || text == "enum") {
                --keyword;
                break;
            }
            if (text == ";" || text == "{" || text == "}") return false;
            --keyword;
        }
        if (keyword == nameIndex) return false;
        auto open = nameIndex + 1;
        while (open < tokens.size() && tokens[open].text != "{" && tokens[open].text != ";" && tokens[open].text != "}")
            ++open;
        node.start = tokens[keyword].start;
        node.end = open < tokens.size() && tokens[open].text == "{"
                       ? ClosingDelimiterEnd(code, tokens, open, "{", "}", matchingDelimiters)
                       : tokens[nameIndex].end;
        node.bodyStart = open < tokens.size() && tokens[open].text == "{" ? tokens[open].end : node.end;
        node.bodyEnd = node.end;
        node.selectionStart = tokens[nameIndex].start;
        node.selectionEnd = tokens[nameIndex].end;
        node.scope = true;
        return true;
    }

    bool FindPropertyRange(const std::string &code, const std::vector<Token> &tokens,
                           const std::vector<std::size_t> &matchingDelimiters, const std::size_t nameIndex,
                           OutlineNode &node) {
        if (nameIndex + 2 < tokens.size() && tokens[nameIndex + 1].text == "{" &&
            (tokens[nameIndex + 2].text == "get" || tokens[nameIndex + 2].text == "set")) {
            node.start = DeclarationStart(tokens, nameIndex);
            node.end = ClosingDelimiterEnd(code, tokens, nameIndex + 1, "{", "}", matchingDelimiters);
            return true;
        }
        if (nameIndex + 1 >= tokens.size() || tokens[nameIndex + 1].text != "(") return false;
        const auto close = MatchingCloseDelimiter(tokens, nameIndex + 1, "(", ")", matchingDelimiters);
        if (close == tokens.size()) return false;
        auto after = close + 1;
        while (after < tokens.size() && (tokens[after].text == "const" || tokens[after].text == "override" ||
                                         tokens[after].text == "final" || tokens[after].text == "property"))
            ++after;
        if (after >= tokens.size() || (tokens[after].text != "{" && tokens[after].text != ";")) return false;
        node.start = DeclarationStart(tokens, nameIndex);
        node.end = tokens[after].text == "{"
                       ? ClosingDelimiterEnd(code, tokens, after, "{", "}", matchingDelimiters)
                       : tokens[after].end;
        return true;
    }

    const angelscript_lsp::source_structure::Node *FindStructureScope(
        const angelscript_lsp::source_structure::Document &structure,
        const angelscript_lsp::source_structure::NodeKind kind, const std::size_t nameStart) {
        for (const auto *scope : angelscript_lsp::source_structure::NodesOfKind(structure, kind))
            if (scope->hasName && scope->nameStart == nameStart && scope->hasRange) return scope;
        return nullptr;
    }

    void AddNamespaceScopes(const angelscript_lsp::source_structure::Document &structure,
                            std::vector<OutlineNode> &nodes) {
        for (const auto *scope : angelscript_lsp::source_structure::NodesOfKind(
                 structure, angelscript_lsp::source_structure::NodeKind::Namespace)) {
            if (!scope->hasName || !scope->hasRange) continue;
            OutlineNode node;
            node.name = scope->name;
            node.kind = "namespace";
            node.start = scope->range.start;
            node.end = scope->range.end;
            node.selectionStart = scope->nameStart;
            node.selectionEnd = scope->nameStart + scope->name.size();
            node.bodyStart = scope->hasBodyRange ? scope->bodyRange.start : scope->range.end;
            node.bodyEnd = scope->hasBodyRange ? scope->bodyRange.end : scope->range.end;
            node.scope = true;
            nodes.push_back(std::move(node));
        }
    }

    std::vector<OutlineNode> BuildDocumentOutline(const Document &document, const DocumentSourceIndex &sourceIndex,
                                                  const std::vector<Symbol> &symbols) {
        const auto &code = sourceIndex.maskedCode;
        const auto &tokens = sourceIndex.tokens;
        const auto &matchingDelimiters = sourceIndex.matchingDelimiters;
        std::vector<OutlineNode> items;
        AddNamespaceScopes(sourceIndex.structure, items);
        std::map<std::size_t, const angelscript_lsp::source_structure::Node *> variables;
        for (const auto *variable: angelscript_lsp::source_structure::VariableDeclarations(sourceIndex.structure))
            if (variable->hasDeclarationRange) variables.emplace(variable->nameStart, variable);
        const auto normalizedPath = Lower(fs::path(document.path).lexically_normal().string());
        std::set<std::string> seen;
        for (const auto &symbol: symbols) {
            if (symbol.path.empty() || Lower(fs::path(symbol.path).lexically_normal().string()) != normalizedPath ||
                symbol.kind == "parameter" || symbol.row <= 0)
                continue;
            const auto offset = OffsetForSymbol(document, symbol);
            const auto nameIndex = FindNameToken(tokens, symbol, offset);
            if (nameIndex == tokens.size()) continue;
            OutlineNode node;
            node.name = symbol.name;
            node.kind = symbol.kind == "property" && !symbol.accessorProperty ? "variable" : symbol.kind;
            node.detail = symbol.detail;
            node.start = offset;
            node.end = offset + symbol.name.size();
            node.selectionStart = offset;
            node.selectionEnd = node.end;
            if (symbol.kind == "class" || symbol.kind == "interface" || symbol.kind == "struct" || symbol.kind ==
                "enum") {
                auto scopeKind = angelscript_lsp::source_structure::NodeKind::Class;
                if (symbol.kind == "interface") scopeKind = angelscript_lsp::source_structure::NodeKind::Interface;
                else if (symbol.kind == "enum") scopeKind = angelscript_lsp::source_structure::NodeKind::Enum;
                if (const auto *scope = FindStructureScope(sourceIndex.structure, scopeKind, tokens[nameIndex].start)) {
                    node.start = scope->range.start;
                    node.end = scope->range.end;
                    if (scope->hasBodyRange) {
                        node.bodyStart = scope->bodyRange.start;
                        node.bodyEnd = scope->bodyRange.end;
                        node.scope = true;
                    }
                } else FindTypeScope(code, tokens, matchingDelimiters, nameIndex, node);
            }
            else if (symbol.accessorProperty)
                FindPropertyRange(code, tokens, matchingDelimiters, nameIndex, node);
            else if ((symbol.kind == "global" || symbol.kind == "property") && variables.contains(offset)) {
                node.start = variables.at(offset)->declarationRange.start;
                node.end = variables.at(offset)->declarationRange.end;
            }
            else if (symbol.kind == "function" || symbol.kind == "method") {
                const auto* function = angelscript_lsp::source_structure::FindFunction(
                    sourceIndex.structure, tokens[nameIndex].start, symbol.name);
                if (function && function->hasRange) {
                    node.start = function->range.start;
                    node.end = function->range.end;
                    if (function->hasBodyRange) {
                        node.bodyStart = function->bodyRange.start;
                        node.bodyEnd = function->bodyRange.end;
                        node.scope = true;
                    }
                }
            }
            const auto key = node.kind + '\n' + node.name + '\n' + std::to_string(node.selectionStart);
            if (seen.insert(key).second) items.push_back(std::move(node));
        }

        const auto rootIndex = items.size();
        std::vector<std::size_t> parents(items.size(), rootIndex);
        for (std::size_t index = 0; index < items.size(); ++index) {
            std::size_t smallestScope = document.text.size() + 1;
            for (std::size_t candidate = 0; candidate < items.size(); ++candidate) {
                if (candidate == index || !items[candidate].scope ||
                    items[candidate].bodyStart > items[index].selectionStart ||
                    items[index].selectionStart >= items[candidate].bodyEnd)
                    continue;
                const auto span = items[candidate].bodyEnd - items[candidate].bodyStart;
                if (span < smallestScope) {
                    smallestScope = span;
                    parents[index] = candidate;
                }
            }
        }
        for (std::size_t index = 0; index < items.size(); ++index) {
            auto parent = parents[index];
            while (parent != rootIndex) {
                if (items[parent].kind == "function" || items[parent].kind == "method") {
                    if (items[index].kind == "global" || items[index].kind == "property")
                        items[index].kind = "variable";
                    break;
                }
                parent = parents[parent];
            }
        }

        std::vector<std::vector<std::size_t> > children(items.size() + 1);
        for (std::size_t index = 0; index < items.size(); ++index)
            children[parents[index]].push_back(index);
        for (auto &siblings: children)
            std::ranges::sort(siblings, [&](const std::size_t left, const std::size_t right) {
                if (items[left].start != items[right].start) return items[left].start < items[right].start;
                return items[left].selectionStart < items[right].selectionStart;
            });
        std::function < OutlineNode(std::size_t) > makeTree = [&](const std::size_t index) {
            auto node = items[index];
            node.children.clear();
            for (const auto child: children[index]) node.children.push_back(makeTree(child));
            return node;
        };
        std::vector<OutlineNode> roots;
        for (const auto index: children[rootIndex]) roots.push_back(makeTree(index));
        return roots;
    }

    std::string JsonPositionRange(const DocumentSourceIndex &sourceIndex, const std::size_t start,
                                  const std::size_t end) {
        const auto first = PositionAt(sourceIndex, start);
        const auto last = PositionAt(sourceIndex, end);
        return "{\"start\":{\"line\":" + std::to_string(first.line) + ",\"character\":" +
               std::to_string(first.character) + "},\"end\":{\"line\":" + std::to_string(last.line) +
               ",\"character\":" + std::to_string(last.character) + "}}";
    }

    std::string DocumentSymbolJson(const OutlineNode &node, const DocumentSourceIndex &sourceIndex) {
        std::string result = "{\"name\":" + JsonQuote(node.name) + ",\"kind\":" +
                             std::to_string(LspSymbolKind(node.kind)) + ",\"detail\":" + JsonQuote(node.detail) +
                             ",\"range\":" + JsonPositionRange(sourceIndex, node.start, node.end) +
                             ",\"selectionRange\":" + JsonPositionRange(sourceIndex, node.selectionStart,
                                                                              node.selectionEnd);
        if (!node.children.empty()) {
            result += ",\"children\":[";
            for (std::size_t index = 0; index < node.children.size(); ++index) {
                if (index) result += ',';
                result += DocumentSymbolJson(node.children[index], sourceIndex);
            }
            result += ']';
        }
        return result + '}';
    }

    std::string FlatSymbolJson(const OutlineNode &node, const DocumentSourceIndex &sourceIndex, const std::string &uri,
                               const std::string &containerName) {
        std::string result = "{\"name\":" + JsonQuote(node.name) + ",\"kind\":" +
                             std::to_string(LspSymbolKind(node.kind)) + ",\"containerName\":" + JsonQuote(containerName)
                             +
                             ",\"location\":{\"uri\":" + JsonQuote(uri) + ",\"range\":" +
                             JsonPositionRange(sourceIndex, node.start, node.end) + "}}";
        return result;
    }

    void AppendFlatSymbols(const std::vector<OutlineNode> &nodes, const DocumentSourceIndex &sourceIndex,
                           const std::string &uri,
                           const std::string &containerName, std::string &output, bool &first) {
        for (const auto &node: nodes) {
            if (!first) output += ',';
            first = false;
            output += FlatSymbolJson(node, sourceIndex, uri, containerName);
            AppendFlatSymbols(node.children, sourceIndex, uri, node.name, output, first);
        }
    }

    std::string EnclosingClassAt(const DocumentSourceIndex &sourceIndex, const std::size_t offset) {
        const auto* enclosing = angelscript_lsp::source_index::EnclosingTypeAt(sourceIndex, offset);
        return enclosing ? enclosing->name : std::string{};
    }

    bool IsClassMember(const Symbol &symbol) {
        return symbol.kind == "method" ||
               (symbol.kind == "property" && (!symbol.accessorProperty || symbol.objectMember));
    }

    bool IsClassType(const Symbol &symbol) {
        return symbol.kind == "class" || symbol.kind == "interface" || symbol.kind == "struct";
    }

    bool OwnerMatchesClass(const std::string &owner, const std::string &className) {
        const auto normalizedOwner = Lower(owner);
        const auto normalizedClass = Lower(className);
        return normalizedOwner == normalizedClass ||
               (normalizedOwner.size() > normalizedClass.size() + 2 &&
                normalizedOwner.compare(normalizedOwner.size() - normalizedClass.size(), normalizedClass.size(),
                                        normalizedClass) == 0 &&
                normalizedOwner.compare(normalizedOwner.size() - normalizedClass.size() - 2, 2, "::") == 0);
    }

    std::string KindName(const jsonxx::Object &object) {
        return StringField(object, "kind");
    }

    int LspSymbolKind(const std::string &kind) {
        if (kind == "method") return 6;
        if (kind == "function") return 12;
        if (kind == "class") return 5;
        if (kind == "interface") return 11;
        if (kind == "struct") return 23;
        if (kind == "enum") return 10;
        if (kind == "enumValue") return 20;
        if (kind == "funcdef") return 25;
        if (kind == "namespace") return 3;
        if (kind == "property") return 7;
        return 13;
    }

    int LspCompletionKind(const std::string &kind) {
        if (kind == "method") return 2;
        if (kind == "function") return 3;
        if (kind == "class") return 7;
        if (kind == "interface") return 8;
        if (kind == "struct") return 22;
        if (kind == "enum") return 13;
        if (kind == "enumValue") return 20;
        if (kind == "property") return 10;
        if (kind == "funcdef") return 18;
        return 6;
    }

    std::vector<std::string> ReadStringArray(const jsonxx::Object &object, const std::string &key) {
        return analysis_json::ReadStringArray(object, key);
    }

    std::string ReadFile(const std::string &path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) return {};
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }

    class CoutToStderr {
    public:
        CoutToStderr() : old_(std::cout.rdbuf(std::cerr.rdbuf())) {
        }

        ~CoutToStderr() { std::cout.rdbuf(old_); }

    private:
        std::streambuf *old_;
    };

    class LspServer {
    public:
        LspServer(std::istream &input, std::ostream &output) : input_(input), output_(output),
                                                               root_(fs::current_path().string()) {
        }

        int Run() {
            Trace("stdio server started");
            while (running_) {
                std::string payload;
                if (!ReadMessage(payload)) {
                    Trace("input stream closed or framing read failed");
                    break;
                }
                jsonxx::Object message;
                if (!message.parse(payload)) {
                    SendError("null", -32700, "Invalid JSON-RPC message.");
                    continue;
                }
                HandleMessage(message);
            }
            return shutdownRequested_ && exitNotificationReceived_ ? 0 : 1;
        }

    private:
        std::istream &input_;
        std::ostream &output_;
        std::string root_;
        AnalysisEngine lexerEngine_;
        std::vector<std::string> apiDirectories_;
        std::vector<std::string> defaultApiDirectories_;
        bool apiDirectoriesConfigured_ = false;
        std::vector<AnalysisModuleRequest> modules_;
        bool analyzeOnChange_ = true;
        bool enableDiagnostics_ = true;
        int maxCompletionItems_ = 500;
        bool hierarchicalDocumentSymbols_ = false;
        std::map<std::string, Document> documents_;
        std::vector<Symbol> symbols_;
        std::vector<ConversionHint> conversionHints_;
        std::vector<ReflectedFunctionSnapshot> reflectedFunctionSnapshots_;
        struct CachedSourceIndex {
            fs::file_time_type writeTime;
            std::uintmax_t size;
            std::shared_ptr<const DocumentSourceIndex> index;
        };
        mutable std::map<std::string, CachedSourceIndex> sourceIndexCache_;
        std::set<std::string> diagnosticUris_;
        bool initialized_ = false;
        bool shutdownRequested_ = false;
        bool exitNotificationReceived_ = false;
        bool running_ = true;
        std::string configurationError_;
        bool initialAnalysisReported_ = false;
        bool engineEnvironmentNotificationShown_ = false;

        std::shared_ptr<const DocumentSourceIndex> SharedSourceIndex(const Document &document) const {
            if (!document.sourceIndex || document.sourceIndex->sourceText != document.text)
                document.sourceIndex = std::make_shared<DocumentSourceIndex>(
                    BuildDocumentSourceIndex(*lexerEngine_.engine, document.text));
            return document.sourceIndex;
        }

        const DocumentSourceIndex &SourceIndex(const Document &document) const {
            return *SharedSourceIndex(document);
        }

        std::shared_ptr<const DocumentSourceIndex> SourceIndexForPath(const std::string &path) const {
            const auto normalizedPath = Lower(fs::path(path).lexically_normal().string());
            for (const auto &entry: documents_)
                if (Lower(fs::path(entry.second.path).lexically_normal().string()) == normalizedPath)
                    return SharedSourceIndex(entry.second);

            std::error_code error;
            const auto writeTime = fs::last_write_time(path, error);
            if (error) return {};
            const auto size = fs::file_size(path, error);
            if (error) return {};
            if (const auto cached = sourceIndexCache_.find(normalizedPath); cached != sourceIndexCache_.end() &&
                cached->second.writeTime == writeTime && cached->second.size == size)
                return cached->second.index;

            auto source = ReadFile(path);
            if (source.size() != size) return {};
            auto index = std::make_shared<DocumentSourceIndex>(BuildDocumentSourceIndex(*lexerEngine_.engine, source));
            sourceIndexCache_[normalizedPath] = {writeTime, size, index};
            return index;
        }

        void MergeLexicalSymbols(const Document &document, const bool replaceDocumentSymbols) {
            if (replaceDocumentSymbols) {
                const auto documentPath = Lower(fs::path(document.path).lexically_normal().string());
                std::erase_if(symbols_, [&](const Symbol &symbol) {
                    return symbol.sourceIndexed &&
                           Lower(fs::path(symbol.path).lexically_normal().string()) == documentPath;
                });
            }
            std::unordered_set<std::string> symbolKeys;
            symbolKeys.reserve(symbols_.size());
            for (const auto &symbol: symbols_)
                symbolKeys.insert(SymbolKey(symbol));
            std::vector<Symbol> lexical;
            AddLexicalSymbols(document, SourceIndex(document), lexical);
            for (auto &symbol: lexical)
                if (symbolKeys.insert(SymbolKey(symbol)).second)
                    symbols_.push_back(std::move(symbol));
        }

        void RefreshLexicalSymbols(const Document &document) {
            MergeLexicalSymbols(document, true);
        }

        bool ReadMessage(std::string &payload) {
            std::string line;
            std::size_t length = 0;
            bool foundLength = false;
            while (std::getline(input_, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) break;
                const auto colon = line.find(':');
                if (colon == std::string::npos) continue;
                if (Lower(line.substr(0, colon)) == "content-length") {
                    try {
                        length = std::stoull(line.substr(colon + 1));
                        foundLength = true;
                    } catch (...) { return false; }
                }
            }
            if (input_.eof() || !foundLength || length > MaximumMessageSize) return false;
            payload.assign(length, '\0');
            input_.read(payload.data(), static_cast<std::streamsize>(length));
            return static_cast<std::size_t>(input_.gcount()) == length;
        }

        void Send(const std::string &message) {
            Trace("sending response (" + std::to_string(message.size()) + " bytes)");
            output_ << "Content-Length: " << message.size() << "\r\n\r\n" << message << std::flush;
        }

        void SendResponse(const std::string &id, const std::string &result) {
            Send("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + result + "}");
        }

        void SendError(const std::string &id, const int code, const std::string &message) {
            Send("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":" + std::to_string(code) +
                 ",\"message\":" + JsonQuote(message) + "}}");
        }

        void Notify(const std::string &method, const std::string &params) {
            Send("{\"jsonrpc\":\"2.0\",\"method\":" + JsonQuote(method) + ",\"params\":" + params + "}");
        }

        static std::string RequestId(const jsonxx::Object &message) {
            if (!message.has<jsonxx::Value>("id")) return "null";
            std::ostringstream output;
            output << message.get<jsonxx::Value>("id");
            return output.str();
        }

        void HandleMessage(const jsonxx::Object &message) {
            const auto method = StringField(message, "method");
            Trace("request: " + method);
            if (method.empty()) return;
            const auto id = RequestId(message);
            const bool hasId = message.has<jsonxx::Value>("id");
            const jsonxx::Object params = message.has<jsonxx::Object>("params")
                                              ? message.get<jsonxx::Object>("params")
                                              : jsonxx::Object();
            if (hasId) {
                if (shutdownRequested_ && method != "exit") {
                    SendError(id, -32600, "Server has shut down.");
                    return;
                }
                if (method == "initialize") Initialize(id, params);
                else if (method == "shutdown") {
                    shutdownRequested_ = true;
                    SendResponse(id, "null");
                } else if (!initialized_) SendError(id, -32002, "Server not initialized.");
                else HandleRequest(id, method, params);
                return;
            }
            if (method == "exit") {
                exitNotificationReceived_ = true;
                running_ = false;
                return;
            }
            if (shutdownRequested_) return;
            if (!initialized_) return;
            HandleNotification(method, params);
        }

        void Initialize(const std::string &id, const jsonxx::Object &params) {
            if (initialized_) {
                SendError(id, -32600, "Server already initialized.");
                return;
            }
            std::string rootUri = StringField(params, "rootUri");
            if (rootUri.empty() && params.has<jsonxx::Array>("workspaceFolders")) {
                const auto &folders = params.get<jsonxx::Array>("workspaceFolders");
                if (folders.size() > 0 && folders.has<jsonxx::Object>(0))
                    rootUri = StringField(folders.get<jsonxx::Object>(0), "uri");
            }
            if (!rootUri.empty()) root_ = PathFromUri(rootUri);
            if (params.has<jsonxx::String>("rootPath")) root_ = params.get<jsonxx::String>("rootPath");
            if (params.has<jsonxx::Object>("capabilities")) {
                const auto capabilities = params.get<jsonxx::Object>("capabilities");
                if (capabilities.has<jsonxx::Object>("textDocument")) {
                    const auto textDocument = capabilities.get<jsonxx::Object>("textDocument");
                    if (textDocument.has<jsonxx::Object>("documentSymbol")) {
                        const auto documentSymbol = textDocument.get<jsonxx::Object>("documentSymbol");
                        hierarchicalDocumentSymbols_ = BooleanField(documentSymbol, "hierarchicalDocumentSymbolSupport",
                                                                    false);
                    }
                }
            }
            LoadWorkspaceConfiguration();
            if (params.has<jsonxx::Object>("initializationOptions")) Configure(
                params.get<jsonxx::Object>("initializationOptions"));
            initialized_ = true;
            std::string triggers;
            for (char character = 'a'; character <= 'z'; ++character)
                triggers += (triggers.empty() ? "" : ",") + JsonQuote(std::string(1, character));
            for (char character = 'A'; character <= 'Z'; ++character) triggers += "," + JsonQuote(
                                                                          std::string(1, character));
            for (char character = '0'; character <= '9'; ++character) triggers += "," + JsonQuote(
                                                                          std::string(1, character));
            triggers += ",\"_\",\".\",\":\",\"@\"";
            SendResponse(id,
                         "{\"capabilities\":{\"textDocumentSync\":2,\"completionProvider\":{\"triggerCharacters\":[" +
                         triggers +
                         "]},\"hoverProvider\":true,\"definitionProvider\":true,\"referencesProvider\":true,\"renameProvider\":true,"
                         "\"documentHighlightProvider\":true,\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"],\"retriggerCharacters\":[\",\"]},"
                         "\"documentSymbolProvider\":true,\"workspaceSymbolProvider\":true,\"foldingRangeProvider\":true,"
                         "\"selectionRangeProvider\":true,\"inlayHintProvider\":true,"
                         "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[\"keyword\",\"type\",\"function\",\"variable\",\"property\",\"number\",\"string\",\"comment\",\"operator\",\"class\",\"interface\",\"struct\",\"enum\",\"enumMember\",\"parameter\",\"method\",\"namespace\"],\"tokenModifiers\":[\"nativeApi\"]},\"full\":true}},"
                         "\"serverInfo\":{\"name\":\"CopperCube AngelScript LSP Worker\"}}");
            if (!configurationError_.empty()) {
                Notify("window/logMessage", "{\"type\":1,\"message\":" + JsonQuote(configurationError_) + "}");
            }
        }

        void Configure(const jsonxx::Object &supplied) {
            const jsonxx::Object options = supplied.has<jsonxx::Object>("coppercubeAngelScript")
                                               ? supplied.get<jsonxx::Object>("coppercubeAngelScript")
                                               : supplied;
            if (options.has<jsonxx::Array>("apiDirectories")) {
                apiDirectories_ = ReadStringArray(options, "apiDirectories");
                apiDirectoriesConfigured_ = !apiDirectories_.empty();
            }
            if (options.has<jsonxx::Array>("defaultApiDirectories"))
                defaultApiDirectories_ = ReadStringArray(options, "defaultApiDirectories");
            if (options.has<jsonxx::Array>("modules")) {
                modules_.clear();
                const auto &modules = options.get<jsonxx::Array>("modules");
                for (unsigned int index = 0; index < modules.size(); ++index) {
                    AnalysisModuleRequest parsed;
                    if (!analysis_json::ReadModule(modules.get<jsonxx::Value>(index), false, parsed)) continue;
                    modules_.push_back(std::move(parsed));
                }
            }
            analyzeOnChange_ = BooleanField(options, "analyzeOnChange", analyzeOnChange_);
            enableDiagnostics_ = BooleanField(options, "enableDiagnostics", enableDiagnostics_);
            if (options.has<jsonxx::Number>("maxCompletionItems"))
                maxCompletionItems_ = std::clamp(IntegerField(options, "maxCompletionItems"), 1, 2000);
        }

        void LoadWorkspaceConfiguration() {
            const auto preferred = fs::path(root_) / ".angelscript-lsp.json";
            const auto alternate = fs::path(root_) / "angelscript-lsp.json";
            for (const auto &candidate: {preferred, alternate}) {
                if (!fs::is_regular_file(candidate)) continue;
                jsonxx::Object configuration;
                if (configuration.parse(ReadFile(candidate.string())))
                    Configure(configuration);
                else
                    configurationError_ = "Could not parse " + candidate.filename().string() +
                                          " workspace configuration.";
                return;
            }
        }

        void HandleNotification(const std::string &method, const jsonxx::Object &params) {
            if (method == "initialized") AnalyzeAndPublish();
            else if (method == "textDocument/didOpen") OpenDocument(params);
            else if (method == "textDocument/didChange") ChangeDocument(params);
            else if (method == "textDocument/didClose") CloseDocument(params);
            else if (method == "textDocument/didSave") AnalyzeAndPublish();
            else if (method == "workspace/didChangeConfiguration") {
                if (params.has<jsonxx::Object>("settings")) Configure(params.get<jsonxx::Object>("settings"));
                AnalyzeAndPublish();
            } else if (method == "workspace/didChangeWatchedFiles") {
                AnalyzeAndPublish();
            }
        }

        void OpenDocument(const jsonxx::Object &params) {
            if (!params.has<jsonxx::Object>("textDocument")) return;
            const auto textDocument = params.get<jsonxx::Object>("textDocument");
            const auto uri = StringField(textDocument, "uri");
            if (uri.empty()) return;
            documents_[uri] = {
                uri, PathFromUri(uri), StringField(textDocument, "text"), IntegerField(textDocument, "version")
            };
            AnalyzeAndPublish();
        }

        void ChangeDocument(const jsonxx::Object &params) {
            if (!params.has<jsonxx::Object>("textDocument") || !params.has<jsonxx::Array>("contentChanges")) return;
            const auto textDocument = params.get<jsonxx::Object>("textDocument");
            const auto uri = StringField(textDocument, "uri");
            auto found = documents_.find(uri);
            if (found == documents_.end()) return;
            found->second.version = IntegerField(textDocument, "version", found->second.version);
            const auto &changes = params.get<jsonxx::Array>("contentChanges");
            for (unsigned int index = 0; index < changes.size(); ++index) {
                if (!changes.has<jsonxx::Object>(index)) continue;
                const auto change = changes.get<jsonxx::Object>(index);
                const auto inserted = StringField(change, "text");
                if (!change.has<jsonxx::Object>("range")) {
                    found->second.text = inserted;
                    found->second.sourceIndex.reset();
                    continue;
                }
                const auto range = change.get<jsonxx::Object>("range");
                if (!range.has<jsonxx::Object>("start") || !range.has<jsonxx::Object>("end")) continue;
                const auto &sourceIndex = SourceIndex(found->second);
                const auto start = OffsetAt(sourceIndex, ReadPosition(range.get<jsonxx::Object>("start")));
                const auto end = OffsetAt(sourceIndex, ReadPosition(range.get<jsonxx::Object>("end")));
                found->second.text.replace(start, end >= start ? end - start : 0, inserted);
                found->second.sourceIndex.reset();
            }
            RefreshLexicalSymbols(found->second);
            for (auto &entry: documents_) entry.second.analysisCurrent = false;
            if (analyzeOnChange_) AnalyzeAndPublish();
        }

        void CloseDocument(const jsonxx::Object &params) {
            if (!params.has<jsonxx::Object>("textDocument")) return;
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            documents_.erase(uri);
            diagnosticUris_.erase(uri);
            Notify("textDocument/publishDiagnostics", "{\"uri\":" + JsonQuote(uri) + ",\"diagnostics\":[]}");
            AnalyzeAndPublish();
        }

        AnalysisRequest BuildAnalysisRequest() const {
            AnalysisRequest request;
            request.root = root_;
            request.apiDirectoriesProvided = apiDirectoriesConfigured_ || !apiDirectories_.empty();
            request.apiDirectories = apiDirectories_;
            request.defaultApiDirectories = defaultApiDirectories_;
            request.modules = modules_;
            for (const auto &entry: documents_)
                request.openDocuments.push_back({entry.second.path, entry.second.text});
            return request;
        }

        void AnalyzeAndPublish() {
            Trace("analysis started");
            AnalysisResult result;
            {
                CoutToStderr redirect;
                try {
                    AnalysisEngine engine;
                    result = AnalyzeAngelScriptRequest(BuildAnalysisRequest(), &engine);
                } catch (const std::exception &exception) {
                    Trace(std::string("analysis exception: ") + exception.what());
                    result.error = exception.what();
                } catch (...) {
                    Trace("analysis exception: unknown");
                    result.error = "Unknown analysis failure.";
                }
            }
            Trace("analysis completed");
            for (auto &entry: documents_) entry.second.analysisCurrent = true;
            if (!result.error.empty()) {
                Notify("window/logMessage", "{\"type\":1,\"message\":" + JsonQuote(result.error) + "}");
            }
            if (result.engineReady && !initialAnalysisReported_) {
                const auto apiFileCount = result.nativeApiFiles.size();
                const auto moduleCount = result.modules.size();
                Notify("window/logMessage", "{\"type\":3,\"message\":" + JsonQuote(
                                                "AngelScript analysis engine started successfully; registered " +
                                                std::to_string(apiFileCount) + " native API file(s) and analyzed " +
                                                std::to_string(moduleCount) + " module(s).") + "}");
                for (const auto &module: result.modules) {
                    const auto &name = module.name.empty() ? std::string("unnamed") : module.name;
                    std::string message = module.success
                                              ? "AngelScript module '" + name + "' compiled successfully."
                                              : "AngelScript module '" + name + "' failed to compile.";
                    if (!module.sources.empty()) {
                        message += " Sources: ";
                        for (std::size_t sourceIndex = 0; sourceIndex < module.sources.size(); ++sourceIndex) {
                            if (sourceIndex) message += ", ";
                            message += module.sources[sourceIndex];
                        }
                    }
                    for (const auto &diagnostic: module.diagnostics)
                        message += " Diagnostic: " + diagnostic;
                    Notify("window/logMessage", "{\"type\":" + std::to_string(module.success ? 3 : 1) +
                                                ",\"message\":" + JsonQuote(message) + "}");
                }
                initialAnalysisReported_ = true;
            }
            symbols_.clear();
            conversionHints_.clear();
            symbols_.reserve(result.symbols.size());
            for (auto &symbol: result.symbols)
                symbols_.emplace_back(std::move(symbol), false);
            for (const auto &conversion: result.conversions) {
                if (conversion.targetType.empty()) continue;
                conversionHints_.push_back({conversion.path, conversion.offset, conversion.targetType});
            }
            std::set<std::string> refreshedSnapshotPaths;
            for (const auto &symbol: symbols_) {
                if (symbol.sourceIndexed || (symbol.kind != "function" && symbol.kind != "method") ||
                    symbol.path.empty() || symbol.row <= 0)
                    continue;
                auto sourceIndex = SourceIndexForPath(symbol.path);
                if (!sourceIndex || sourceIndex->sourceText.empty()) continue;
                const auto normalizedPath = Lower(fs::path(symbol.path).lexically_normal().string());
                if (refreshedSnapshotPaths.insert(normalizedPath).second) {
                    std::erase_if(reflectedFunctionSnapshots_,
                                  [&](const ReflectedFunctionSnapshot &previous) {
                                      return Lower(fs::path(previous.function.path).
                                                 lexically_normal().string()) ==
                                             normalizedPath;
                                  });
                }
                reflectedFunctionSnapshots_.push_back({symbol, std::move(sourceIndex)});
            }
            for (const auto &entry: documents_)
                MergeLexicalSymbols(entry.second, false);
            if (!enableDiagnostics_) {
                if (!result.engineReady && !result.error.empty()) {
                    PublishFailureDiagnostic(result.error);
                    NotifyEngineEnvironmentError();
                } else if (!configurationError_.empty()) {
                    PublishFailureDiagnostic(configurationError_);
                    NotifyEngineEnvironmentError();
                } else
                    ClearDiagnostics();
                return;
            }
            PublishDiagnostics(result);
            if (!result.error.empty() && result.diagnostics.empty()) {
                PublishFailureDiagnostic(result.error);
                NotifyEngineEnvironmentError();
            } else if (result.error.empty() && !configurationError_.empty()) {
                PublishFailureDiagnostic(configurationError_);
                NotifyEngineEnvironmentError();
            }
        }

        void ClearDiagnostics() {
            std::set<std::string> uris = diagnosticUris_;
            for (const auto &document: documents_) uris.insert(document.first);
            for (const auto &uri: uris)
                Notify("textDocument/publishDiagnostics", "{\"uri\":" + JsonQuote(uri) + ",\"diagnostics\":[]}");
            diagnosticUris_.clear();
        }

        void PublishFailureDiagnostic(const std::string &message) {
            std::set<std::string> currentUris;
            for (const auto &entry: documents_) {
                const auto &uri = entry.first;
                const auto document = entry.second;
                constexpr int line = 0;
                const std::string item = "{\"range\":{\"start\":{\"line\":" + std::to_string(line) +
                                         ",\"character\":0},\"end\":{\"line\":" + std::to_string(line) +
                                         ",\"character\":1}},\"severity\":1,\"source\":\"AngelScript\",\"message\":" +
                                         JsonQuote(message) + "}";
                Notify("textDocument/publishDiagnostics", "{\"uri\":" + JsonQuote(uri) +
                                                          ",\"version\":" + std::to_string(document.version) +
                                                          ",\"diagnostics\":[" + item + "]}");
                currentUris.insert(uri);
            }
            diagnosticUris_ = std::move(currentUris);
        }

        void NotifyEngineEnvironmentError() {
            if (engineEnvironmentNotificationShown_)
                return;
            engineEnvironmentNotificationShown_ = true;
            Notify("window/showMessage",
                   "{\"type\":1,\"message\":\"AngelScript engine environment has errors. See the Problems window for more information.\"}");
        }

        void PublishDiagnostics(const AnalysisResult &result) {
            std::map<std::string, std::vector<std::string> > diagnosticsByUri;
            for (const auto &document: documents_) diagnosticsByUri[document.first];
            for (const auto &diagnostic: result.diagnostics) {
                const auto &path = diagnostic.path;
                if (path.empty()) continue;
                const auto uri = UriFromPath(path);
                const auto source = SourceForPath(path);
                const int line = std::max(0, diagnostic.row - 1);
                const int columnBytes = std::max(0, diagnostic.column - 1);
                const auto lineText = LineText(source, static_cast<std::size_t>(line));
                const auto character = Utf16LengthForByteColumn(lineText, static_cast<std::size_t>(columnBytes));
                std::size_t tokenEndBytes = std::min<std::size_t>(static_cast<std::size_t>(columnBytes),
                                                                  lineText.size());
                while (tokenEndBytes < lineText.size()) {
                    const auto value = static_cast<unsigned char>(lineText[tokenEndBytes]);
                    if (!(std::isalnum(value) || value == '_')) break;
                    ++tokenEndBytes;
                }
                const auto end = tokenEndBytes > static_cast<std::size_t>(columnBytes)
                                     ? Utf16LengthForByteColumn(lineText, tokenEndBytes)
                                     : character + (character < Utf16Length(lineText, 0, lineText.size()) ? 1 : 0);
                const auto severity = diagnostic.severity == 2 ? 2 : 1;
                const std::string item = "{\"range\":{\"start\":{\"line\":" + std::to_string(line) +
                                         ",\"character\":" + std::to_string(character) + "},\"end\":{\"line\":" +
                                         std::to_string(line) + ",\"character\":" + std::to_string(end) +
                                         "}},\"severity\":" +
                                         std::to_string(severity) + ",\"source\":\"AngelScript\",\"message\":" +
                                         JsonQuote(diagnostic.message.empty()
                                                       ? "AngelScript compiler diagnostic."
                                                       : diagnostic.message) + "}";
                diagnosticsByUri[uri].push_back(item);
            }
            std::set<std::string> currentUris;
            for (const auto &entry: diagnosticsByUri) {
                std::string diagnostics = "[";
                for (std::size_t index = 0; index < entry.second.size(); ++index) {
                    if (index) diagnostics += ',';
                    diagnostics += entry.second[index];
                }
                diagnostics += ']';
                const auto document = documents_.find(entry.first);
                const std::string version = document == documents_.end()
                                                ? ""
                                                : ",\"version\":" + std::to_string(document->second.version);
                Notify("textDocument/publishDiagnostics",
                       "{\"uri\":" + JsonQuote(entry.first) + version + ",\"diagnostics\":" + diagnostics + "}");
                currentUris.insert(entry.first);
            }
            for (const auto &uri: diagnosticUris_)
                if (!currentUris.contains(uri))
                    Notify("textDocument/publishDiagnostics", "{\"uri\":" + JsonQuote(uri) + ",\"diagnostics\":[]}");
            diagnosticUris_ = std::move(currentUris);
        }

        static std::string LineText(const std::string &text, const std::size_t line) {
            const auto start = LineStart(text, line);
            if (start >= text.size()) return {};
            return text.substr(start, LineEnd(text, start) - start);
        }

        std::string SourceForPath(const std::string &path) const {
            const auto normalized = Lower(fs::path(path).lexically_normal().string());
            for (const auto &entry: documents_)
                if (Lower(fs::path(entry.second.path).lexically_normal().string()) == normalized) return entry.second.
                        text;
            return ReadFile(path);
        }

        std::string UriForPath(const std::string &path) const {
            return path.empty() ? std::string() : UriFromPath(path);
        }

        struct AccessContext {
            bool qualified = false;
            bool namespaceAccess = false;
            std::string owner;
        };

        struct SymbolQuery {
            const Token *token = nullptr;
            const ReceiverDeclaration *local = nullptr;
            AccessContext access;
            std::string enclosingClass;
            std::vector<const Symbol *> candidates;
            bool ambiguousContext = false;
            bool allCandidatesCurrent = true;
        };

        std::string ReflectedLocalType(const Document &document, const DocumentSourceIndex &sourceIndex,
                                       const ReceiverDeclaration &declaration,
                                       const std::string &localName) const {
            if (!document.analysisCurrent || declaration.functionName.empty() || declaration.functionRow <= 0) return
                    {};
            const auto normalizedPath = Lower(fs::path(document.path).lexically_normal().string());
            std::string inferredType;
            bool ambiguousType = false;
            const auto addType = [&](const std::string &type) {
                if (type.empty()) return;
                if (!inferredType.empty() && inferredType != type) ambiguousType = true;
                inferredType = type;
            };
            bool foundCurrentLocal = false;
            std::set<std::string> currentFunctionDetails;
            for (const auto &function: symbols_) {
                if (function.sourceIndexed || (function.kind != "function" && function.kind != "method") ||
                    function.name != declaration.functionName || function.row != declaration.functionRow ||
                    function.path.empty() ||
                    Lower(fs::path(function.path).lexically_normal().string()) != normalizedPath)
                    continue;
                currentFunctionDetails.insert(function.detail);
                for (const auto &local: function.locals) {
                    if (local.first != localName) continue;
                    foundCurrentLocal = true;
                    addType(local.second);
                }
            }
            if (currentFunctionDetails.size() > 1) return {};
            if (foundCurrentLocal) return ambiguousType ? std::string{} : inferredType;

            const auto statement = DeclarationStatementText(sourceIndex.tokens, sourceIndex.sourceText, declaration);
            const auto header = ReflectedFunctionHeader(sourceIndex, declaration.functionName, declaration.functionRow);
            if (statement.empty() || header.empty()) return {};
            std::set<std::string> snapshotFunctionDetails;
            for (const auto &snapshot: reflectedFunctionSnapshots_) {
                const auto &function = snapshot.function;
                if ((function.kind != "function" && function.kind != "method") ||
                    function.name != declaration.functionName || function.row != declaration.functionRow ||
                    function.path.empty() ||
                    Lower(fs::path(function.path).lexically_normal().string()) != normalizedPath)
                    continue;
                if (!snapshot.sourceIndex ||
                    ReflectedFunctionHeader(*snapshot.sourceIndex, function.name, function.row) != header)
                    continue;
                const auto& oldIndex = *snapshot.sourceIndex;
                const bool declarationUnchanged = std::ranges::any_of(oldIndex.declarations,
                                                                      [&](const ReceiverDeclaration &oldDeclaration) {
                                                                          return oldDeclaration.name == declaration.name
                                                                              && oldDeclaration.functionName ==
                                                                              declaration.functionName &&
                                                                              oldDeclaration.functionRow == declaration.
                                                                              functionRow &&
                                                                              DeclarationStatementText(
                                                                                  oldIndex.tokens, oldIndex.sourceText,
                                                                                  oldDeclaration) == statement;
                                                                      });
                if (!declarationUnchanged) continue;
                snapshotFunctionDetails.insert(function.detail);
                for (const auto &local: function.locals)
                    if (local.first == localName) addType(local.second);
            }
            if (snapshotFunctionDetails.size() > 1) return {};
            return ambiguousType ? std::string{} : inferredType;
        }

        std::vector<const Symbol *> SymbolCandidates(const std::string &query,
                                                     const bool substring = false) const {
            std::vector<const Symbol *> candidates;
            const auto normalizedQuery = substring ? Lower(query) : query;
            for (const auto &symbol: symbols_) {
                if (substring ? Lower(symbol.name).find(normalizedQuery) == std::string::npos
                              : symbol.name != normalizedQuery)
                    continue;
                candidates.push_back(&symbol);
            }
            return candidates;
        }

        std::string ClassIdentity(const Symbol &symbol) const {
            if (!symbol.type.empty()) return symbol.type;
            return symbol.owner.empty() ? symbol.name : symbol.owner + "::" + symbol.name;
        }

        bool HasClassBody(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.row <= 0 || symbol.column <= 0) return false;
            const auto sourceIndex = SourceIndexForPath(symbol.path);
            if (!sourceIndex || sourceIndex->sourceText.empty()) return false;
            const auto line = static_cast<std::size_t>(symbol.row - 1);
            if (line >= sourceIndex->lineStarts.size()) return false;
            const auto lineStart = sourceIndex->lineStarts[line];
            if (lineStart >= sourceIndex->sourceText.size()) return false;
            const auto column = static_cast<std::size_t>(symbol.column - 1);
            if (column > sourceIndex->sourceText.size() - lineStart) return false;
            const auto offset = lineStart + column;
            return std::ranges::any_of(sourceIndex->typeScopes, [&](const auto& scope) {
                const auto& name = sourceIndex->tokens[scope.nameToken];
                return name.start == offset && scope.name == symbol.name;
            });
        }

        bool ClassResolutionAmbiguous(const std::string &query) const {
            const bool qualified = query.find("::") != std::string::npos;
            std::vector<const Symbol *> candidates;
            for (const auto &symbol: symbols_) {
                if (!IsClassType(symbol)) continue;
                const auto qualifiedName = symbol.owner.empty() ? symbol.name : symbol.owner + "::" + symbol.name;
                if (qualified ? (symbol.type != query && qualifiedName != query) : symbol.name != query)
                    continue;
                candidates.push_back(&symbol);
            }
            if (candidates.empty()) return false;
            std::set<std::string> reflectedIdentities;
            std::set<std::string> sourceDeclarations;
            for (const auto *candidate: candidates) {
                if (!candidate->sourceIndexed) reflectedIdentities.insert(ClassIdentity(*candidate));
                if (!candidate->sourceIndexed || candidate->path.empty() || !HasClassBody(*candidate)) continue;
                sourceDeclarations.insert(Lower(fs::path(candidate->path).lexically_normal().string()) + "\n" +
                                          std::to_string(candidate->row) + "\n" +
                                          std::to_string(candidate->column));
            }
            if (reflectedIdentities.size() > 1 || sourceDeclarations.size() > 1) return true;
            return false;
        }

        const Symbol *ResolveClassSymbol(const std::string &query, const std::string &currentPath) const {
            if (ClassResolutionAmbiguous(query)) return nullptr;
            const bool qualified = query.find("::") != std::string::npos;
            std::vector<const Symbol *> candidates;
            for (const auto &symbol: symbols_) {
                if (!IsClassType(symbol)) continue;
                const auto qualifiedName = symbol.owner.empty() ? symbol.name : symbol.owner + "::" + symbol.name;
                if (qualified ? (symbol.type != query && qualifiedName != query) : symbol.name != query)
                    continue;
                candidates.push_back(&symbol);
            }
            if (candidates.empty()) return nullptr;

            if (!currentPath.empty()) {
                const auto normalizedPath = Lower(fs::path(currentPath).lexically_normal().string());
                std::vector<const Symbol *> currentDocument;
                std::ranges::copy_if(candidates, std::back_inserter(currentDocument),
                                     [&](const Symbol *symbol) {
                                         return symbol->sourceIndexed &&
                                                Lower(fs::path(symbol->path).lexically_normal().string()) == normalizedPath;
                                     });
                if (!currentDocument.empty()) candidates = std::move(currentDocument);
            }

            std::vector<const Symbol *> sourceDefinitions;
            std::ranges::copy_if(candidates, std::back_inserter(sourceDefinitions), [&](const Symbol *symbol) {
                return symbol->sourceIndexed && HasClassBody(*symbol);
            });
            if (!sourceDefinitions.empty()) candidates = std::move(sourceDefinitions);

            std::map<std::string, const Symbol *> identities;
            for (const auto *candidate: candidates) {
                const auto identity = ClassIdentity(*candidate);
                if (const auto found = identities.find(identity); found == identities.end() ||
                                                                  (candidate->baseType.size() > found->second->baseType.size()) ||
                                                                  (candidate->sourceIndexed && !found->second->sourceIndexed))
                    identities[identity] = candidate;
            }
            return identities.size() == 1 ? identities.begin()->second : nullptr;
        }

        std::vector<std::string> ClassHierarchy(const std::string &className,
                                                const std::string &currentPath) const {
            std::vector<std::string> hierarchy;
            std::set<std::string> visited;
            const Symbol *current = ResolveClassSymbol(className, currentPath);
            while (current && hierarchy.size() < symbols_.size()) {
                const auto identity = ClassIdentity(*current);
                if (!visited.insert(Lower(identity)).second) break;
                hierarchy.push_back(identity);
                if (current->baseType.empty()) break;
                current = ResolveClassSymbol(current->baseType, currentPath);
            }
            return hierarchy;
        }

        std::size_t ClassMemberDepth(const Symbol &symbol, const std::vector<std::string> &hierarchy) const {
            if (!IsClassMember(symbol)) return hierarchy.size();
            for (std::size_t depth = 0; depth < hierarchy.size(); ++depth)
                if (symbol.owner == hierarchy[depth]) return depth;
            return hierarchy.size();
        }

        bool IsSourceLocal(const Symbol &symbol) const {
            if (!symbol.sourceIndexed || symbol.row <= 0 || symbol.column <= 0) return false;
            const auto symbolPath = Lower(fs::path(symbol.path).lexically_normal().string());
            for (const auto &entry: documents_) {
                if (Lower(fs::path(entry.second.path).lexically_normal().string()) != symbolPath) continue;
                const auto &sourceIndex = SourceIndex(entry.second);
                const auto line = static_cast<std::size_t>(symbol.row - 1);
                if (line >= sourceIndex.lineStarts.size()) return false;
                const auto offset = std::min(sourceIndex.lineStarts[line] + static_cast<std::size_t>(symbol.column - 1),
                                             sourceIndex.sourceText.size());
                for (std::size_t index = 0; index < sourceIndex.tokens.size(); ++index) {
                    if (sourceIndex.tokens[index].text != "{" ||
                        sourceIndex.functionNameTokens[index] == sourceIndex.tokens.size())
                        continue;
                    const auto end = sourceIndex.matchingDelimiters[index];
                    if (sourceIndex.tokens[index].start < offset &&
                        (end == sourceIndex.tokens.size() || offset < sourceIndex.tokens[end].start))
                        return true;
                }
                return false;
            }
            return false;
        }

        AccessContext ReceiverAt(const Document &document, const std::vector<Token> &tokens,
                                 std::size_t memberIndex, const std::vector<ReceiverDeclaration> &declarations,
                                 const std::vector<std::size_t> &matchingDelimiters = {}) const {
            AccessContext result;
            if (memberIndex == 0 || (tokens[memberIndex - 1].text != "." && tokens[memberIndex - 1].text != "::"))
                return result;
            result.qualified = true;
            result.namespaceAccess = tokens[memberIndex - 1].text == "::";
            auto receiverEnd = memberIndex - 1;
            bool indexed = false;
            if (receiverEnd && tokens[receiverEnd - 1].text == "]") {
                const auto bracket = MatchingOpenDelimiter(tokens, receiverEnd - 1, "[", "]",
                                                           matchingDelimiters);
                if (bracket == tokens.size()) return result;
                receiverEnd = bracket;
                indexed = true;
            }
            if (receiverEnd && tokens[receiverEnd - 1].text == ")") {
                const auto callOpen = MatchingOpenDelimiter(tokens, receiverEnd - 1, "(", ")",
                                                            matchingDelimiters);
                if (callOpen < tokens.size() && callOpen > 0 && tokens[callOpen - 1].text == ">") {
                    std::size_t angleDepth = 0;
                    std::size_t typeOpen = tokens.size();
                    for (auto index = callOpen; index > 0;) {
                        --index;
                        if (tokens[index].text == ">") ++angleDepth;
                        else if (tokens[index].text == "<") {
                            if (!angleDepth) break;
                            if (--angleDepth == 0) {
                                typeOpen = index;
                                break;
                            }
                        }
                    }
                    if (typeOpen > 0 && typeOpen < tokens.size() && tokens[typeOpen - 1].text == "cast") {
                        result.owner = DeclaredType(tokens, typeOpen + 1, callOpen - 1, indexed);
                        return result;
                    }
                }
                if (callOpen + 3 == receiverEnd && IsIdentifier(tokens[callOpen + 1]) &&
                    (callOpen == 0 || (!IsIdentifier(tokens[callOpen - 1]) && tokens[callOpen - 1].text != ">")))
                    receiverEnd = callOpen + 2;
            }
            if (!receiverEnd || !IsIdentifier(tokens[receiverEnd - 1])) return result;
            auto receiverStart = receiverEnd - 1;
            while (receiverStart >= 2 && tokens[receiverStart - 1].text == "::" &&
                   IsIdentifier(tokens[receiverStart - 2]))
                receiverStart -= 2;
            if (receiverStart && tokens[receiverStart - 1].text == ".") return result;
            std::string receiver;
            for (auto index = receiverStart; index < receiverEnd; ++index) receiver += tokens[index].text;
            if (result.namespaceAccess) {
                if (!indexed) result.owner = receiver;
                return result;
            }
            if (receiver == "this") {
                result.owner = EnclosingClassAt(SourceIndex(document), tokens[memberIndex].start);
                return result;
            }
            if (receiverStart + 1 == receiverEnd) {
                for (auto declaration = declarations.rbegin(); declaration != declarations.rend(); ++declaration) {
                    if (declaration->name != receiver || declaration->start >= tokens[memberIndex].start ||
                        declaration->scopeEnd <= tokens[memberIndex].start)
                        continue;
                    const auto reflectedType = ReflectedLocalType(document, SourceIndex(document), *declaration, receiver);
                    if (!reflectedType.empty()) {
                        result.owner = TypeNameOf(*lexerEngine_.engine, reflectedType, indexed);
                    }
                    if (result.owner.empty())
                        result.owner = indexed ? declaration->elementType : declaration->type;
                    if (result.owner == "auto") result.owner.clear();
                    return result;
                }
            }
            const auto enclosingClass = EnclosingClassAt(SourceIndex(document), tokens[memberIndex].start);
            for (const auto &classOwner: ClassHierarchy(enclosingClass, document.path)) {
                std::vector<const Symbol *> fields;
                for (const auto *symbol: SymbolCandidates(receiver))
                    if (symbol->kind == "property" && IsClassMember(*symbol) && symbol->owner == classOwner &&
                        !symbol->type.empty() && !IsSourceLocal(*symbol))
                        fields.push_back(symbol);
                const auto normalizedPath = Lower(fs::path(document.path).lexically_normal().string());
                const bool hasCurrentDeclaration = std::ranges::any_of(fields, [&](const Symbol *symbol) {
                    return symbol->sourceIndexed &&
                        Lower(fs::path(symbol->path).lexically_normal().string()) == normalizedPath;
                });
                std::set<std::string> fieldTypes;
                for (const auto *field: fields) {
                    if (hasCurrentDeclaration && (!field->sourceIndexed ||
                        Lower(fs::path(field->path).lexically_normal().string()) != normalizedPath))
                        continue;
                    fieldTypes.insert(field->type);
                }
                if (fieldTypes.size() > 1) return {true, false, {}};
                if (fieldTypes.empty()) continue;
                result.owner = TypeNameOf(*lexerEngine_.engine, *fieldTypes.begin(), indexed);
                if (result.owner.empty()) return {true, false, {}};
                return result;
            }
            const auto separator = receiver.rfind("::");
            const auto name = separator == std::string::npos ? receiver : receiver.substr(separator + 2);
            const auto owner = separator == std::string::npos ? std::string() : receiver.substr(0, separator);
            for (const auto *symbol: SymbolCandidates(name)) {
                if ((symbol->kind != "global" && symbol->kind != "variable") ||
                    symbol->sourceIndexed || (!owner.empty() && symbol->owner != owner))
                    continue;
                const auto type = TypeNameOf(*lexerEngine_.engine, symbol->type, indexed);
                if (type.empty()) continue;
                if (!result.owner.empty() && result.owner != type) return {true, false, {}};
                result.owner = type;
            }
            return result;
        }

        std::vector<const Symbol *> QualifiedSymbols(const std::string &name, const AccessContext &access,
                                                     const std::string &currentPath) const {
            std::vector<const Symbol *> exact;
            std::vector<const Symbol *> suffix;
            std::set<std::string> suffixOwners;
            if (access.owner.empty()) return exact;
            if (!access.namespaceAccess && ClassResolutionAmbiguous(access.owner)) return exact;
            for (const auto *symbol: SymbolCandidates(name)) {
                if (symbol->owner.empty()) continue;
                if (!access.namespaceAccess && !IsClassMember(*symbol)) continue;
                if (symbol->owner == access.owner) exact.push_back(symbol);
                else if (access.owner.find("::") == std::string::npos &&
                         OwnerMatchesClass(symbol->owner, access.owner)) {
                    suffix.push_back(symbol);
                    suffixOwners.insert(symbol->owner);
                }
            }
            if (!exact.empty()) return exact;
            if (!access.namespaceAccess) {
                const auto hierarchy = ClassHierarchy(access.owner, currentPath);
                for (const auto &owner: hierarchy) {
                    std::vector<const Symbol *> inherited;
                    for (const auto *symbol: SymbolCandidates(name))
                        if (IsClassMember(*symbol) && symbol->owner == owner) inherited.push_back(symbol);
                    if (!inherited.empty()) return inherited;
                }
            }
            return suffixOwners.size() == 1 ? suffix : std::vector<const Symbol *>{};
        }

        const ReceiverDeclaration *LocalDeclarationAt(const DocumentSourceIndex &sourceIndex,
                                                      const std::size_t tokenIndex) const {
            if (tokenIndex >= sourceIndex.tokens.size()) return nullptr;
            const auto &token = sourceIndex.tokens[tokenIndex];
            if (token.tokenClass != asTC_IDENTIFIER ||
                (tokenIndex && (sourceIndex.tokens[tokenIndex - 1].text == "." ||
                                sourceIndex.tokens[tokenIndex - 1].text == "::")))
                return nullptr;
            const ReceiverDeclaration *local = nullptr;
            for (const auto &declaration: sourceIndex.declarations) {
                if (declaration.name != token.text || declaration.functionName.empty() ||
                    declaration.start > token.start || token.start >= declaration.scopeEnd)
                    continue;
                if (!local || declaration.start > local->start ||
                    (declaration.start == local->start && declaration.scopeEnd < local->scopeEnd))
                    local = &declaration;
            }
            return local;
        }

        SymbolQuery QueryAt(const Document &document, const DocumentSourceIndex &sourceIndex,
                            const std::size_t tokenIndex, const std::size_t contextOffset,
                            const bool resolveCandidates = true,
                            const bool useIndexedDelimiters = true) const {
            SymbolQuery query;
            if (tokenIndex >= sourceIndex.tokens.size()) return query;
            query.token = &sourceIndex.tokens[tokenIndex];
            if (query.token->tokenClass != asTC_IDENTIFIER) return query;
            query.local = LocalDeclarationAt(sourceIndex, tokenIndex);
            query.access = useIndexedDelimiters
                               ? ReceiverAt(document, sourceIndex.tokens, tokenIndex, sourceIndex.declarations,
                                            sourceIndex.matchingDelimiters)
                               : ReceiverAt(document, sourceIndex.tokens, tokenIndex, sourceIndex.declarations);
            query.enclosingClass = EnclosingClassAt(sourceIndex, contextOffset);
            if (!resolveCandidates) return query;
            query.ambiguousContext = query.access.qualified
                                         ? (!query.access.namespaceAccess &&
                                            ClassResolutionAmbiguous(query.access.owner))
                                         : (!query.enclosingClass.empty() &&
                                            ClassResolutionAmbiguous(query.enclosingClass));
            query.candidates = query.access.qualified
                                   ? QualifiedSymbols(query.token->text, query.access, document.path)
                                   : FindSymbols(query.token->text, document.path, query.enclosingClass, false);
            query.allCandidatesCurrent = std::ranges::all_of(query.candidates, [&](const Symbol *candidate) {
                return SymbolIsCurrent(*candidate);
            });
            return query;
        }

        std::string InlayHints(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument") || !params.has<jsonxx::Object>("range")) return "[]";
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto document = documents_.find(uri);
            if (document == documents_.end() || !document->second.analysisCurrent) return "[]";
            const auto range = params.get<jsonxx::Object>("range");
            if (!range.has<jsonxx::Object>("start") || !range.has<jsonxx::Object>("end")) return "[]";
            const auto rangeStart = ReadPosition(range.get<jsonxx::Object>("start"));
            const auto rangeEnd = ReadPosition(range.get<jsonxx::Object>("end"));
            const auto before = [](const Position &left, const Position &right) {
                return left.line < right.line || (left.line == right.line && left.character < right.character);
            };
            const auto inRange = [&](const Position &position) {
                return !before(position, rangeStart) && before(position, rangeEnd);
            };

            const auto &sourceIndex = SourceIndex(document->second);
            const auto &tokens = sourceIndex.tokens;
            const auto &declarations = sourceIndex.declarations;
            const auto normalizedPath = Lower(fs::path(document->second.path).lexically_normal().string());
            std::string result = "[";
            bool first = true;
            for (const auto &declaration: declarations) {
                if (declaration.type != "auto" || declaration.functionName.empty() || declaration.functionRow <= 0)
                    continue;
                const auto position = PositionAt(sourceIndex, declaration.start + declaration.name.size());
                if (!inRange(position)) continue;

                const Symbol *function = nullptr;
                bool ambiguousFunction = false;
                for (const auto *symbol: SymbolCandidates(declaration.functionName)) {
                    if (symbol->sourceIndexed || (symbol->kind != "function" && symbol->kind != "method") ||
                        symbol->row != declaration.functionRow || symbol->path.empty() ||
                        Lower(fs::path(symbol->path).lexically_normal().string()) !=
                        normalizedPath)
                        continue;
                    if (function) {
                        ambiguousFunction = true;
                        break;
                    }
                    function = symbol;
                }
                if (!function || ambiguousFunction) continue;

                std::string inferredType;
                bool ambiguousType = false;
                for (const auto &local: function->locals) {
                    if (local.first != declaration.name || local.second.empty()) continue;
                    if (!inferredType.empty() && inferredType != local.second) ambiguousType = true;
                    inferredType = local.second;
                }
                if (inferredType.empty() || ambiguousType) continue;

                if (!first) result += ',';
                first = false;
                result += "{\"position\":{\"line\":" + std::to_string(position.line) +
                        ",\"character\":" + std::to_string(position.character) + "},\"label\":" +
                        JsonQuote(": " + inferredType) + ",\"kind\":1}";
            }
            std::set<std::tuple<std::size_t, std::size_t, std::string> > emittedConversions;
            for (const auto &conversion: conversionHints_) {
                if (conversion.offset >= document->second.text.size() || conversion.targetType.empty() ||
                    conversion.path.empty() ||
                    Lower(fs::path(conversion.path).lexically_normal().string()) != normalizedPath)
                    continue;
                const auto position = PositionAt(sourceIndex, conversion.offset);
                if (!inRange(position) ||
                    !emittedConversions.emplace(position.line, position.character, conversion.targetType).second)
                    continue;
                if (!first) result += ',';
                first = false;
                result += "{\"position\":{\"line\":" + std::to_string(position.line) +
                        ",\"character\":" + std::to_string(position.character) + "},\"label\":" +
                        JsonQuote("(" + conversion.targetType + ")") + ",\"kind\":1,\"paddingRight\":true}";
            }
            return result + ']';
        }

        std::string SemanticTokens(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument")) return "{\"data\":[]}";
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto document = documents_.find(uri);
            if (document == documents_.end()) return "{\"data\":[]}";

            static const std::set<std::string> contextualKeywords = {
                "private", "protected", "shared", "external", "final", "abstract", "override", "explicit",
                "property", "in", "out", "inout", "get", "set", "namespace", "using", "mixin"
            };
            const auto &sourceIndex = SourceIndex(document->second);
            const auto &tokens = sourceIndex.tokens;
            const auto &declarations = sourceIndex.declarations;
            struct SemanticToken {
                std::size_t line;
                std::size_t character;
                std::size_t length;
                int type;
                int modifiers;
            };
            std::vector<SemanticToken> result;
            std::set<std::string> namespaces;
            for (const auto &symbol: symbols_) {
                if (symbol.kind != "class" && symbol.kind != "interface" && symbol.kind != "struct" &&
                    symbol.kind != "enum" && symbol.kind != "funcdef" && symbol.kind != "function" &&
                    symbol.kind != "global")
                    continue;
                auto end = symbol.owner.find("::");
                while (end != std::string::npos) {
                    namespaces.insert(symbol.owner.substr(0, end));
                    end = symbol.owner.find("::", end + 2);
                }
                if (!symbol.owner.empty()) namespaces.insert(symbol.owner);
            }
            const auto samePath = [&](const Symbol &symbol) {
                return symbol.path.empty() ||
                       Lower(fs::path(symbol.path).lexically_normal().string()) ==
                       Lower(fs::path(document->second.path).lexically_normal().string());
            };
            std::map<std::size_t, const angelscript_lsp::source_structure::Node *> syntaxDeclarations;
            std::vector<const angelscript_lsp::source_structure::Node *> localDeclarations;
            for (const auto *function : angelscript_lsp::source_structure::NodesOfKind(
                     sourceIndex.structure, angelscript_lsp::source_structure::NodeKind::Function))
                if (function->hasName) syntaxDeclarations.emplace(function->nameStart, function);
            for (const auto *variable : angelscript_lsp::source_structure::LocalDeclarations(sourceIndex.structure))
                if (variable->hasName) {
                    syntaxDeclarations.emplace(variable->nameStart, variable);
                    if (variable->hasScopeRange) localDeclarations.push_back(variable);
                }
            for (const auto *variable : angelscript_lsp::source_structure::VariableDeclarations(sourceIndex.structure))
                if (variable->hasName) syntaxDeclarations.emplace(variable->nameStart, variable);
            std::set<std::size_t> syntaxCalls;
            for (const auto *call : angelscript_lsp::source_structure::NodesOfKind(
                     sourceIndex.structure, angelscript_lsp::source_structure::NodeKind::Call))
                if (call->hasName) syntaxCalls.insert(call->nameStart);
            const auto tokenTypeForKind = [](const std::string &kind) {
                if (kind == "class") return 9;
                if (kind == "interface") return 10;
                if (kind == "struct") return 11;
                if (kind == "enum") return 12;
                if (kind == "enumValue") return 13;
                if (kind == "parameter") return 14;
                if (kind == "function") return 2;
                if (kind == "method") return 15;
                if (kind == "property") return 4;
                if (kind == "global" || kind == "variable") return 3;
                if (kind == "typedef" || kind == "funcdef") return 1;
                return -1;
            };
            bool namespaceDeclaration = false;
            for (std::size_t tokenIndex = 0; tokenIndex < tokens.size(); ++tokenIndex) {
                const auto &token = tokens[tokenIndex];
                if (token.text == ";" || token.text == "{" || token.text == "}") namespaceDeclaration = false;
                const bool keyword = token.tokenClass == asTC_KEYWORD || contextualKeywords.contains(token.text);
                if (!keyword && token.tokenClass != asTC_IDENTIFIER) continue;
                int type = -1;
                const Symbol *selected = nullptr;
                bool qualifiedAccess = false;
                if (keyword) {
                    type = 0;
                    if (token.text == "namespace") namespaceDeclaration = true;
                } else if (namespaceDeclaration)
                    type = 16;
                else {
                    const auto previous = tokenIndex > 0 ? tokens[tokenIndex - 1].text : std::string{};
                    const auto next = tokenIndex + 1 < tokens.size() ? tokens[tokenIndex + 1].text : std::string{};
                    const auto access = ReceiverAt(document->second, tokens, tokenIndex, declarations,
                                                   sourceIndex.matchingDelimiters);
                    qualifiedAccess = access.qualified;
                    const auto qualifiedName = access.namespaceAccess && !access.owner.empty()
                                                   ? access.owner + "::" + token.text
                                                   : token.text;
                    if (next == "::" && namespaces.contains(qualifiedName))
                        type = 16;
                    else if (access.qualified) {
                        const auto matches = QualifiedSymbols(token.text, access, document->second.path);
                        if (!matches.empty()) selected = matches.front();
                        if (selected) type = tokenTypeForKind(selected->kind);
                    } else {
                        if (previous == "class" || previous == "interface" || previous == "struct" ||
                            previous == "enum" || previous == "funcdef") {
                            type = tokenTypeForKind(previous);
                        }
                        auto matches = FindSymbols(token.text, document->second.path,
                                                   EnclosingClassAt(sourceIndex, token.start), false);
                        const auto tokenPosition = PositionAt(sourceIndex, token.start);
                        const auto lineStart = sourceIndex.lineStarts[tokenPosition.line];
                        const auto exactDeclaration = std::ranges::find_if(matches, [&](const Symbol *candidate) {
                            return candidate->sourceIndexed && samePath(*candidate) &&
                                   candidate->row == static_cast<int>(tokenPosition.line + 1) &&
                                   candidate->column == static_cast<int>(token.start - lineStart + 1);
                        });
                        if (type < 0 && exactDeclaration != matches.end())
                            selected = *exactDeclaration;
                        if (type < 0) {
                            selected = ResolveClassSymbol(token.text, document->second.path);
                        }
                        if (type < 0 && !selected) {
                            const auto reflectedType = std::ranges::find_if(matches, [](const Symbol *candidate) {
                                return candidate->kind == "class" || candidate->kind == "interface" ||
                                       candidate->kind == "struct" || candidate->kind == "enum" ||
                                       candidate->kind == "typedef" || candidate->kind == "funcdef";
                            });
                            if (reflectedType != matches.end()) selected = *reflectedType;
                        }
                        if (type < 0 && !selected && next == "(") {
                            const auto function = std::ranges::find_if(matches, [](const Symbol *candidate) {
                                return candidate->kind == "function" || candidate->kind == "method";
                            });
                            if (function != matches.end()) selected = *function;
                        }
                        if (type < 0 && !selected && !matches.empty()) selected = matches.front();
                        if (const auto declaration = syntaxDeclarations.find(token.start);
                            declaration != syntaxDeclarations.end()) {
                            const auto *node = declaration->second;
                            if (node->kind == angelscript_lsp::source_structure::NodeKind::Function) {
                                type = selected && selected->kind == "method" ? 15 : 2;
                            } else if (node->kind == angelscript_lsp::source_structure::NodeKind::Variable &&
                                       !node->ownerFunction.empty()) {
                                const auto *function = angelscript_lsp::source_structure::FindFunction(
                                    sourceIndex.structure, node->ownerFunctionStart, node->ownerFunction);
                                const bool parameter = function && function->hasBodyRange &&
                                                       node->nameStart < function->bodyRange.start;
                                type = parameter ? 14 : 3;
                                selected = nullptr;
                            } else if (node->kind == angelscript_lsp::source_structure::NodeKind::Variable && type < 0)
                                type = 3;
                        }
                        if (type < 0 && selected) type = tokenTypeForKind(selected->kind);
                        if (type < 0 && syntaxCalls.contains(token.start)) type = 2;
                        if (type < 0 && next == "(" && token.text != "if" && token.text != "for" &&
                            token.text != "while" && token.text != "switch" && token.text != "catch")
                            type = 2;
                    }
                }
                if (!qualifiedAccess) {
                    const angelscript_lsp::source_structure::Node *visibleLocal = nullptr;
                    for (const auto *local : localDeclarations) {
                        if (local->name != token.text || local->nameStart >= token.start ||
                            token.start < local->scopeRange.start || token.start >= local->scopeRange.end)
                            continue;
                        if (!visibleLocal || local->nameStart > visibleLocal->nameStart) visibleLocal = local;
                    }
                    if (visibleLocal) {
                        const auto *function = angelscript_lsp::source_structure::FindFunction(
                            sourceIndex.structure, visibleLocal->ownerFunctionStart, visibleLocal->ownerFunction);
                        const bool parameter = function && function->hasBodyRange &&
                                               visibleLocal->nameStart < function->bodyRange.start;
                        type = parameter ? 14 : 3;
                        selected = nullptr;
                    }
                }
                if (type < 0) continue;
                const auto position = PositionAt(document->second.text, token.start);
                result.push_back({
                    position.line, position.character,
                    Utf16Length(document->second.text, token.start, token.end), type,
                    selected && selected->nativeApi && selected->kind != "namespace" ? 1 : 0
                });
            }

            std::ranges::sort(result, [](const SemanticToken &left, const SemanticToken &right) {
                return std::tie(left.line, left.character) < std::tie(right.line, right.character);
            });
            std::ostringstream data;
            data << "{\"data\":[";
            std::size_t previousLine = 0;
            std::size_t previousCharacter = 0;
            for (std::size_t index = 0; index < result.size(); ++index) {
                if (index) data << ',';
                const auto &token = result[index];
                const auto lineDelta = token.line - previousLine;
                const auto characterDelta = lineDelta == 0 ? token.character - previousCharacter : token.character;
                data << lineDelta << ',' << characterDelta << ',' << token.length << ',' << token.type << ',' << token.
                        modifiers;
                previousLine = token.line;
                previousCharacter = token.character;
            }
            data << "]}";
            return data.str();
        }

        void HandleRequest(const std::string &id, const std::string &method, const jsonxx::Object &params) {
            if (method == "textDocument/completion") SendResponse(id, Completion(params));
            else if (method == "textDocument/hover") SendResponse(id, Hover(params));
            else if (method == "textDocument/definition") SendResponse(id, Definition(params));
            else if (method == "textDocument/references") SendResponse(id, References(params));
            else if (method == "textDocument/rename") SendResponse(id, Rename(params));
            else if (method == "textDocument/documentHighlight") SendResponse(id, DocumentHighlights(params));
            else if (method == "textDocument/signatureHelp") SendResponse(id, SignatureHelp(params));
            else if (method == "textDocument/inlayHint") SendResponse(id, InlayHints(params));
            else if (method == "textDocument/semanticTokens/full") SendResponse(id, SemanticTokens(params));
            else if (method == "textDocument/documentSymbol") SendResponse(id, DocumentSymbols(params));
            else if (method == "textDocument/foldingRange") SendResponse(id, FoldingRanges(params));
            else if (method == "textDocument/selectionRange") SendResponse(id, SelectionRanges(params));
            else if (method == "workspace/symbol") SendResponse(id, WorkspaceSymbols(params));
            else SendError(id, -32601, "Method not found: " + method);
        }

        bool ReadDocumentPosition(const jsonxx::Object &params, const Document *&document, Position &position) const {
            if (!params.has<jsonxx::Object>("textDocument") || !params.has<jsonxx::Object>("position")) return false;
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto found = documents_.find(uri);
            if (found == documents_.end()) return false;
            document = &found->second;
            position = ReadPosition(params.get<jsonxx::Object>("position"));
            return true;
        }

        struct Word {
            std::string text;
            std::size_t start = 0;
            std::size_t end = 0;
        };

        struct ResolvedOccurrence {
            std::string identity;
            bool declaration = false;
        };

        static bool IsIdentifierByte(const unsigned char character) {
            return std::isalnum(character) || character == '_';
        }

        static Word WordAt(const DocumentSourceIndex &sourceIndex, const Position &position) {
            const auto &text = sourceIndex.sourceText;
            const auto offset = OffsetAt(sourceIndex, position);
            const auto startLine = position.line < sourceIndex.lineStarts.size()
                                       ? sourceIndex.lineStarts[position.line]
                                       : text.size();
            const auto endLine = LineEnd(text, startLine);
            std::size_t start = offset;
            std::size_t end = offset;
            while (start > startLine && IsIdentifierByte(static_cast<unsigned char>(text[start - 1]))) --start;
            while (end < endLine && IsIdentifierByte(static_cast<unsigned char>(text[end]))) ++end;
            return {text.substr(start, end - start), start, end};
        }

        Word IdentifierAt(const Document &document, const Position &position) const {
            const auto &sourceIndex = SourceIndex(document);
            const auto tokenIndex = IdentifierTokenAt(sourceIndex, OffsetAt(sourceIndex, position));
            if (tokenIndex >= sourceIndex.tokens.size()) return {};
            const auto &token = sourceIndex.tokens[tokenIndex];
            return {token.text, token.start, token.end};
        }

        std::vector<const Symbol *> FindSymbols(const std::string &word, const std::string &currentPath,
                                                const std::string &enclosingClass, const bool qualified) const {
            auto matches = SymbolCandidates(word);
            const auto hierarchy = !qualified && !enclosingClass.empty()
                                       ? ClassHierarchy(enclosingClass, currentPath)
                                       : std::vector<std::string>{};
            const bool ambiguousClass = !qualified && !enclosingClass.empty() &&
                ClassResolutionAmbiguous(enclosingClass);
            auto memberDepth = [&](const Symbol *symbol) {
                return hierarchy.empty() ? hierarchy.size() : ClassMemberDepth(*symbol, hierarchy);
            };
            std::size_t nearestMemberDepth = hierarchy.size();
            for (const auto *symbol: matches)
                if (IsClassMember(*symbol))
                    nearestMemberDepth = std::min(nearestMemberDepth, memberDepth(symbol));
            std::erase_if(matches, [&](const Symbol *symbol) {
                if (qualified || !IsClassMember(*symbol)) return false;
                if (hierarchy.empty()) {
                    if (ambiguousClass) return true;
                    return enclosingClass.empty() || !OwnerMatchesClass(symbol->owner, enclosingClass);
                }
                const auto depth = memberDepth(symbol);
                return depth >= hierarchy.size() || depth > nearestMemberDepth;
            });
            std::ranges::stable_sort(matches, [&](const Symbol *left, const Symbol *right) {
                const auto leftDepth = !qualified && !hierarchy.empty() && IsClassMember(*left)
                                           ? memberDepth(left)
                                           : hierarchy.size();
                const auto rightDepth = !qualified && !hierarchy.empty() && IsClassMember(*right)
                                            ? memberDepth(right)
                                            : hierarchy.size();
                const bool leftCurrentMember = !qualified && !enclosingClass.empty() && IsClassMember(*left) &&
                    (hierarchy.empty() ? OwnerMatchesClass(left->owner, enclosingClass)
                                       : leftDepth < hierarchy.size());
                const bool rightCurrentMember = !qualified && !enclosingClass.empty() && IsClassMember(*right) &&
                    (hierarchy.empty() ? OwnerMatchesClass(right->owner, enclosingClass)
                                       : rightDepth < hierarchy.size());
                if (leftCurrentMember != rightCurrentMember) return leftCurrentMember;
                if (leftCurrentMember && rightCurrentMember && leftDepth != rightDepth)
                    return leftDepth < rightDepth;
                const bool leftSourceDeclaration = IsClassMember(*left) && left->sourceIndexed;
                const bool rightSourceDeclaration = IsClassMember(*right) && right->sourceIndexed;
                if (leftSourceDeclaration != rightSourceDeclaration) return leftSourceDeclaration;
                const bool leftLocal = !currentPath.empty() && Lower(left->path) == Lower(currentPath);
                const bool rightLocal = !currentPath.empty() && Lower(right->path) == Lower(currentPath);
                if (leftLocal != rightLocal) return leftLocal;
                return left->row > right->row;
            });
            return matches;
        }

        std::string Completion(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "{\"isIncomplete\":false,\"items\":[]}";
            const auto &sourceIndex = SourceIndex(*document);
            const auto word = WordAt(sourceIndex, position);
            const auto offset = OffsetAt(sourceIndex, position);
            const auto enclosingClass = EnclosingClassAt(sourceIndex, offset);
            const auto lineStart = position.line < sourceIndex.lineStarts.size()
                                       ? sourceIndex.lineStarts[position.line]
                                       : document->text.size();
            std::string linePrefix = document->text.substr(lineStart, offset - lineStart);
            const auto lineTokens = Tokenize(*lexerEngine_.engine, linePrefix);
            const auto &declarations = sourceIndex.declarations;
            const auto cursor = std::lower_bound(sourceIndex.tokens.begin(), sourceIndex.tokens.end(), word.start,
                                                 [](const Token &token, const std::size_t position) {
                                                     return token.start < position;
                                                 });
            AccessContext access;
            if (cursor != sourceIndex.tokens.end() && cursor->start == word.start && IsIdentifier(*cursor)) {
                access = QueryAt(*document, sourceIndex,
                                 static_cast<std::size_t>(cursor - sourceIndex.tokens.begin()), word.start,
                                 false, false).access;
            } else {
                auto completionTokens = sourceIndex.tokens;
                auto completionCursor = std::lower_bound(completionTokens.begin(), completionTokens.end(), word.start,
                                                         [](const Token &token, const std::size_t tokenStart) {
                                                             return token.start < tokenStart;
                                                         });
                completionCursor = completionTokens.insert(completionCursor, Token{"", word.start, word.start});
                access = ReceiverAt(*document, completionTokens,
                                    static_cast<std::size_t>(completionCursor - completionTokens.begin()), declarations);
            }
            const bool hasReceiver = access.qualified;
            const bool namespaceAccess = access.namespaceAccess;
            const auto &receiver = access.owner;
            const auto &receiverType = access.owner;
            std::string expectedType;
            for (std::size_t index = 0; index < lineTokens.size(); ++index) {
                if (index && lineTokens[index - 1].text != ";" && lineTokens[index - 1].text != "{" &&
                    lineTokens[index - 1].text != "}" && lineTokens[index - 1].text != "(" &&
                    lineTokens[index - 1].text != ",")
                    continue;
                const auto nameIndex = EndOfType(lineTokens, index);
                if (nameIndex <= index || nameIndex + 1 >= lineTokens.size() ||
                    !IsIdentifier(lineTokens[nameIndex]) || lineTokens[nameIndex + 1].text != "=")
                    continue;
                expectedType = DeclaredType(lineTokens, index, nameIndex, false);
            }
            struct Candidate {
                const Symbol *symbol;
                int rank;
            };
            std::vector<Candidate> candidates;
            const auto prefix = Lower(word.text);
            for (const auto *symbolPointer: SymbolCandidates(prefix, true)) {
                const auto &symbol = *symbolPointer;
                const auto name = Lower(symbol.name);
                const auto match = name.find(prefix);
                if (hasReceiver) {
                    if (namespaceAccess) {
                        const auto owner = Lower(symbol.owner);
                        const auto namespaceName = Lower(receiver);
                        if (owner != namespaceName && owner.find(namespaceName + "::") != 0) continue;
                    } else if (receiverType.empty() || (symbol.kind != "method" && symbol.kind != "property") ||
                               !OwnerMatchesClass(symbol.owner, receiverType))
                        continue;
                } else if (IsClassMember(symbol) &&
                           (enclosingClass.empty() || !OwnerMatchesClass(symbol.owner, enclosingClass)))
                    continue;
                int rank = (match == 0 ? 0 : 100) + static_cast<int>(match) + static_cast<int>(symbol.name.size() / 4);
                if (!expectedType.empty() && !symbol.returnType.empty()) {
                    if (Lower(symbol.returnType) == Lower(expectedType)) rank -= 30;
                    else if ((Lower(symbol.returnType) == "int" || Lower(symbol.returnType) == "uint") &&
                             (Lower(expectedType) == "float" || Lower(expectedType) == "double"))
                        rank -= 10;
                }
                candidates.push_back({&symbol, rank});
            }
            std::ranges::stable_sort(candidates, [](const Candidate &left, const Candidate &right) {
                if (left.rank != right.rank) return left.rank < right.rank;
                return left.symbol->name < right.symbol->name;
            });
            std::string items = "[";
            std::set<std::string> seen;
            std::size_t emitted = 0;
            for (const auto &candidate: candidates) {
                const auto &symbol = *candidate.symbol;
                const auto key = symbol.name + "\n" + symbol.detail;
                if (!seen.insert(key).second) continue;
                if (emitted) items += ',';
                std::ostringstream sortKey;
                sortKey << std::setw(5) << std::setfill('0') << std::max(0, candidate.rank + 1000);
                const auto sortText = sortKey.str();
                items += "{\"label\":" + JsonQuote(symbol.name) + ",\"kind\":" + std::to_string(
                            LspCompletionKind(symbol.kind)) +
                        ",\"detail\":" + JsonQuote(symbol.detail) + ",\"sortText\":" + JsonQuote(sortText) +
                        ",\"textEdit\":{\"range\":{\"start\":{\"line\":" + std::to_string(position.line) +
                        ",\"character\":" + std::to_string(PositionAt(sourceIndex, word.start).character) +
                        "},\"end\":{\"line\":" + std::to_string(position.line) + ",\"character\":" +
                        std::to_string(position.character) + "}},\"newText\":" + JsonQuote(symbol.name) + "}}";
                if (++emitted >= static_cast<std::size_t>(maxCompletionItems_)) break;
            }
            items += ']';
            return "{\"isIncomplete\":false,\"items\":" + items + "}";
        }

        std::string Hover(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "null";
            const auto &sourceIndex = SourceIndex(*document);
            const auto word = WordAt(sourceIndex, position);
            const auto &tokens = sourceIndex.tokens;
            const auto found = std::lower_bound(tokens.begin(), tokens.end(), word.start,
                                                [](const Token &token, const std::size_t offset) {
                                                    return token.start < offset;
                                                });
            SymbolQuery query;
            if (found != tokens.end() && found->start == word.start && found->tokenClass == asTC_IDENTIFIER) {
                const auto tokenIndex = static_cast<std::size_t>(found - tokens.begin());
                query = QueryAt(*document, sourceIndex, tokenIndex, word.start);
                if (const auto *declaration = query.local) {
                    auto type = ReflectedLocalType(*document, sourceIndex, *declaration, declaration->name);
                    if (type.empty()) type = declaration->displayType;
                    while (!type.empty() && std::isspace(static_cast<unsigned char>(type.back()))) type.pop_back();
                    if (type.empty()) type = declaration->name;
                    const auto start = PositionAt(sourceIndex, word.start);
                    const auto end = PositionAt(sourceIndex, word.end);
                    const auto markdown = "```angelscript\n" + type + " " + declaration->name + "\n```";
                    return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + JsonQuote(markdown) +
                           "},\"range\":{\"start\":{\"line\":" + std::to_string(start.line) +
                           ",\"character\":" + std::to_string(start.character) + "},\"end\":{\"line\":" +
                           std::to_string(end.line) + ",\"character\":" + std::to_string(end.character) + "}}}";
                }
            }
            const auto &matches = query.candidates;
            if (matches.empty()) return "null";
            const auto &symbol = *matches.front();
            const auto start = PositionAt(sourceIndex, word.start);
            const auto end = PositionAt(sourceIndex, word.end);
            const auto detail = symbol.detail.empty() ? symbol.name : symbol.detail;
            const auto owner = symbol.owner.empty()
                                   ? std::string()
                                   : "\n\n" + symbol.kind + " of `" + symbol.owner + "`";
            const auto markdown = "```angelscript\n" + detail + "\n```" +
                                  (owner.empty() ? std::string{} : owner);
            return "{\"contents\":{\"kind\":\"markdown\",\"value\":" + JsonQuote(markdown) +
                   "},\"range\":{\"start\":{\"line\":" +
                   std::to_string(start.line) + ",\"character\":" + std::to_string(start.character) +
                   "},\"end\":{\"line\":" + std::to_string(end.line) + ",\"character\":" + std::to_string(end.character)
                   + "}}}";
        }

        std::string Definition(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "[]";
            const auto &sourceIndex = SourceIndex(*document);
            const auto word = WordAt(sourceIndex, position);
            const auto token = std::lower_bound(sourceIndex.tokens.begin(), sourceIndex.tokens.end(), word.start,
                                                [](const Token &candidate, const std::size_t offset) {
                                                    return candidate.start < offset;
                                                });
            SymbolQuery query;
            if (token != sourceIndex.tokens.end() && token->start == word.start &&
                token->tokenClass == asTC_IDENTIFIER) {
                const auto tokenIndex = static_cast<std::size_t>(token - sourceIndex.tokens.begin());
                query = QueryAt(*document, sourceIndex, tokenIndex, word.start);
                if (const auto *local = query.local) {
                    const auto start = PositionAt(sourceIndex, local->start);
                    const auto end = PositionAt(sourceIndex, local->start + local->name.size());
                    return "[{\"uri\":" + JsonQuote(document->uri) + ",\"range\":{\"start\":{\"line\":" +
                           std::to_string(start.line) + ",\"character\":" + std::to_string(start.character) +
                           "},\"end\":{\"line\":" + std::to_string(end.line) + ",\"character\":" +
                           std::to_string(end.character) + "}}}]";
                }
            }
            for (const auto *symbol: query.candidates) {
                if (symbol->path.empty() || symbol->row <= 0) continue;
                const auto uri = UriForPath(symbol->path);
                const auto line = symbol->row - 1;
                const auto source = SourceForPath(symbol->path);
                const auto lineText = LineText(source, static_cast<std::size_t>(std::max(0, line)));
                const int character = static_cast<int>(Utf16LengthForByteColumn(lineText,
                    static_cast<std::size_t>(std::max(0, symbol->column - 1))));
                const auto end = character + (character < static_cast<int>(Utf16Length(lineText, 0, lineText.size()))
                                                  ? 1
                                                  : 0);
                return "[{\"uri\":" + JsonQuote(uri) + ",\"range\":{\"start\":{\"line\":" +
                       std::to_string(line) + ",\"character\":" + std::to_string(character) + "},\"end\":{\"line\":" +
                       std::to_string(line) + ",\"character\":" + std::to_string(end) + "}}}]";
            }
            return "[]";
        }

        std::vector<std::pair<Position, Position> > WordReferences(const Document &document,
                                                                   const std::string &name) const {
            std::vector<std::pair<Position, Position> > result;
            if (name.empty()) return result;
            const auto &sourceIndex = SourceIndex(document);
            const auto identifiers = sourceIndex.identifierTokens.find(name);
            if (identifiers == sourceIndex.identifierTokens.end()) return result;
            for (const auto tokenIndex: identifiers->second) {
                const auto &token = sourceIndex.tokens[tokenIndex];
                result.emplace_back(PositionAt(sourceIndex, token.start), PositionAt(sourceIndex, token.end));
            }
            return result;
        }

        std::string SymbolIdentity(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.row <= 0 || symbol.column <= 0) return {};
            const auto path = Lower(fs::path(symbol.path).lexically_normal().string());
            return "symbol\n" + path + "\n" + std::to_string(symbol.row) + "\n" +
                   std::to_string(symbol.column) + "\n" + symbol.name;
        }

        bool SymbolIsCurrent(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.sourceIndexed) return true;
            const auto path = Lower(fs::path(symbol.path).lexically_normal().string());
            for (const auto &entry: documents_)
                if (Lower(fs::path(entry.second.path).lexically_normal().string()) == path)
                    return entry.second.analysisCurrent;
            return true;
        }

        std::string SymbolDeclaredAt(const Document &document, const DocumentSourceIndex &sourceIndex,
                                     const Token &token) const {
            const auto position = PositionAt(sourceIndex, token.start);
            const auto column = token.start - sourceIndex.lineStarts[position.line] + 1;
            const auto path = Lower(fs::path(document.path).lexically_normal().string());
            std::set<std::string> identities;
            for (const auto *symbol: SymbolCandidates(token.text)) {
                if (!SymbolIsCurrent(*symbol) ||
                    Lower(fs::path(symbol->path).lexically_normal().string()) != path ||
                    symbol->row != static_cast<int>(position.line + 1) ||
                    symbol->column != static_cast<int>(column))
                    continue;
                const auto identity = SymbolIdentity(*symbol);
                if (!identity.empty()) identities.insert(identity);
            }
            return identities.size() == 1 ? *identities.begin() : std::string{};
        }

        ResolvedOccurrence ResolveOccurrence(const Document &document, const DocumentSourceIndex &sourceIndex,
                                             const std::size_t tokenIndex) const {
            if (tokenIndex >= sourceIndex.tokens.size()) return {};
            const auto &token = sourceIndex.tokens[tokenIndex];
            if (token.tokenClass != asTC_IDENTIFIER) return {};

            const bool memberAccess = tokenIndex &&
                                      (sourceIndex.tokens[tokenIndex - 1].text == "." ||
                                       sourceIndex.tokens[tokenIndex - 1].text == "::");
            const auto query = QueryAt(document, sourceIndex, tokenIndex, token.start);
            if (!query.allCandidatesCurrent) return {};
            if (!memberAccess) {
                if (const auto *local = query.local)
                    return {"local\n" + Lower(fs::path(document.path).lexically_normal().string()) + "\n" +
                            std::to_string(local->start), local->start == token.start};
            }

            if (const auto declaration = SymbolDeclaredAt(document, sourceIndex, token); !declaration.empty())
                return {declaration, true};

            const auto& candidates = query.candidates;
            const auto sameDeclaration = [](const Symbol &left, const Symbol &right) {
                if (left.path.empty() || left.name != right.name || left.kind != right.kind ||
                    left.owner != right.owner || left.type != right.type ||
                    Lower(fs::path(left.path).lexically_normal().string()) !=
                    Lower(fs::path(right.path).lexically_normal().string()))
                    return false;
                if (left.kind == "property") return true;
                if (left.returnType != right.returnType || left.accessorProperty != right.accessorProperty ||
                    left.propertyGetter != right.propertyGetter || left.parameters.size() != right.parameters.size())
                    return false;
                for (std::size_t index = 0; index < left.parameters.size(); ++index)
                    if (left.parameters[index].type != right.parameters[index].type ||
                        left.parameters[index].flags != right.parameters[index].flags)
                        return false;
                if (left.kind == "function" || left.kind == "method") return left.detail == right.detail;
                return true;
            };
            std::vector<const Symbol *> canonicalCandidates;
            for (const auto *symbol: candidates) {
                if (symbol->sourceIndexed) {
                    const auto duplicate = std::ranges::find_if(canonicalCandidates, [&](const Symbol *candidate) {
                        return !candidate->sourceIndexed && sameDeclaration(*candidate, *symbol);
                    });
                    if (duplicate != canonicalCandidates.end()) {
                        *duplicate = symbol;
                        continue;
                    }
                } else if (std::ranges::any_of(canonicalCandidates, [&](const Symbol *candidate) {
                               return candidate->sourceIndexed && sameDeclaration(*candidate, *symbol);
                           })) {
                    continue;
                }
                canonicalCandidates.push_back(symbol);
            }
            std::set<std::string> identities;
            for (const auto *symbol: canonicalCandidates) {
                const auto identity = SymbolIdentity(*symbol);
                if (identity.empty()) return {};
                identities.insert(identity);
            }
            return identities.size() == 1 ? ResolvedOccurrence{*identities.begin(), false} : ResolvedOccurrence{};
        }

        struct IdentityReference {
            Position start;
            Position end;
            bool declaration = false;
        };

        std::vector<IdentityReference> IdentityReferences(const Document &document, const std::string &name,
                                                          const std::string &identity) const {
            std::vector<IdentityReference> result;
            if (name.empty() || identity.empty()) return result;
            const auto &sourceIndex = SourceIndex(document);
            const auto identifiers = sourceIndex.identifierTokens.find(name);
            if (identifiers == sourceIndex.identifierTokens.end()) return result;
            std::set<std::size_t> includedOffsets;
            for (const auto tokenIndex: identifiers->second) {
                const auto occurrence = ResolveOccurrence(document, sourceIndex, tokenIndex);
                if (occurrence.identity != identity) continue;
                const auto &token = sourceIndex.tokens[tokenIndex];
                result.push_back({PositionAt(sourceIndex, token.start), PositionAt(sourceIndex, token.end),
                                  occurrence.declaration});
                includedOffsets.insert(token.start);
            }
            const auto normalizedPath = Lower(fs::path(document.path).lexically_normal().string());
            for (const auto *symbol: SymbolCandidates(name)) {
                if (SymbolIdentity(*symbol) != identity || !SymbolIsCurrent(*symbol) || symbol->row <= 0 ||
                    symbol->column <= 0 || Lower(fs::path(symbol->path).lexically_normal().string()) != normalizedPath)
                    continue;
                const auto offset = OffsetForSymbol(document, *symbol);
                if (!includedOffsets.insert(offset).second) continue;
                const auto token = std::lower_bound(sourceIndex.tokens.begin(), sourceIndex.tokens.end(), offset,
                    [](const Token &candidate, const std::size_t byteOffset) { return candidate.start < byteOffset; });
                if (token == sourceIndex.tokens.end() || token->start != offset || token->text != name) continue;
                result.push_back({PositionAt(sourceIndex, token->start), PositionAt(sourceIndex, token->end), true});
            }
            return result;
        }

        std::string References(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "[]";
            const auto word = IdentifierAt(*document, position);
            if (word.text.empty()) return "[]";
            const auto &sourceIndex = SourceIndex(*document);
            const auto tokenIndex = IdentifierTokenAt(sourceIndex, word.start);
            if (tokenIndex >= sourceIndex.tokens.size()) return "[]";
            const auto identity = ResolveOccurrence(*document, sourceIndex, tokenIndex);
            if (identity.identity.empty()) return "[]";
            bool includeDeclaration = true;
            if (params.has<jsonxx::Object>("context"))
                includeDeclaration = BooleanField(params.get<jsonxx::Object>("context"), "includeDeclaration", true);
            std::string result = "[";
            bool first = true;
            for (const auto &entry: documents_) {
                for (const auto &range: IdentityReferences(entry.second, word.text, identity.identity)) {
                    if (range.declaration && !includeDeclaration) continue;
                    if (!first) result += ',';
                    first = false;
                    result += "{\"uri\":" + JsonQuote(entry.second.uri) + ",\"range\":{\"start\":{\"line\":" +
                            std::to_string(range.start.line) + ",\"character\":" + std::to_string(range.start.character)
                            +
                            "},\"end\":{\"line\":" + std::to_string(range.end.line) + ",\"character\":" +
                            std::to_string(range.end.character) + "}}}";
                }
            }
            return result + ']';
        }

        std::string Rename(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "null";
            const auto newName = StringField(params, "newName");
            const auto newNameTokens = Tokenize(*lexerEngine_.engine, newName);
            if (newNameTokens.size() != 1 || newNameTokens.front().tokenClass != asTC_IDENTIFIER ||
                newNameTokens.front().start != 0 || newNameTokens.front().end != newName.size())
                return "null";
            const auto word = IdentifierAt(*document, position);
            if (word.text.empty()) return "null";
            const auto &sourceIndex = SourceIndex(*document);
            const auto tokenIndex = IdentifierTokenAt(sourceIndex, word.start);
            if (tokenIndex >= sourceIndex.tokens.size()) return "null";
            const auto identity = ResolveOccurrence(*document, sourceIndex, tokenIndex);
            if (identity.identity.empty()) return "null";
            std::string changes = "{";
            bool firstUri = true;
            for (const auto &entry: documents_) {
                const auto references = IdentityReferences(entry.second, word.text, identity.identity);
                if (references.empty()) continue;
                if (!firstUri) changes += ',';
                firstUri = false;
                changes += JsonQuote(entry.second.uri) + ":[";
                bool firstEdit = true;
                for (const auto &range: references) {
                    if (!firstEdit) changes += ',';
                    firstEdit = false;
                    changes += "{\"range\":{\"start\":{\"line\":" + std::to_string(range.start.line) +
                            ",\"character\":" + std::to_string(range.start.character) + "},\"end\":{\"line\":" +
                            std::to_string(range.end.line) + ",\"character\":" + std::to_string(
                                range.end.character) +
                            "}},\"newText\":" + JsonQuote(newName) + "}";
                }
                changes += ']';
            }
            changes += '}';
            return "{\"changes\":" + changes + "}";
        }

        std::string DocumentHighlights(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "[]";
            const auto word = IdentifierAt(*document, position);
            if (word.text.empty()) return "[]";
            const auto &sourceIndex = SourceIndex(*document);
            const auto tokenIndex = IdentifierTokenAt(sourceIndex, word.start);
            if (tokenIndex >= sourceIndex.tokens.size()) return "[]";
            const auto identity = ResolveOccurrence(*document, sourceIndex, tokenIndex);
            std::string result = "[";
            bool first = true;
            if (identity.identity.empty()) {
                for (const auto &range: WordReferences(*document, word.text)) {
                    if (!first) result += ',';
                    first = false;
                    result += "{\"range\":{\"start\":{\"line\":" + std::to_string(range.first.line) +
                            ",\"character\":" + std::to_string(range.first.character) + "},\"end\":{\"line\":" +
                            std::to_string(range.second.line) + ",\"character\":" +
                            std::to_string(range.second.character) + "}},\"kind\":1}";
                }
            } else {
                for (const auto &range: IdentityReferences(*document, word.text, identity.identity)) {
                    if (!first) result += ',';
                    first = false;
                    result += "{\"range\":{\"start\":{\"line\":" + std::to_string(range.start.line) +
                            ",\"character\":" + std::to_string(range.start.character) + "},\"end\":{\"line\":" +
                            std::to_string(range.end.line) + ",\"character\":" + std::to_string(range.end.character) +
                            "}},\"kind\":1}";
                }
            }
            return result + ']';
        }

        std::string SignatureHelp(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "null";
            const auto &sourceIndex = SourceIndex(*document);
            const auto offset = OffsetAt(sourceIndex, position);
            const auto &tokens = sourceIndex.tokens;
            const auto cursor = std::lower_bound(tokens.begin(), tokens.end(), offset,
                                                 [](const Token &token, const std::size_t byteOffset) {
                                                     return token.start < byteOffset;
                                                 });
            const auto cursorIndex = static_cast<std::size_t>(cursor - tokens.begin());
            const auto &matchingDelimiters = sourceIndex.matchingDelimiters;
            std::vector<std::pair<std::size_t, std::size_t> > callCandidates;
            std::size_t providerActiveArgument = 0;
            const auto *providerCall = angelscript_lsp::source_structure::FindCallAt(
                sourceIndex.structure, offset, &providerActiveArgument);
            if (providerCall) {
                const auto nameIndex = IdentifierTokenAt(sourceIndex, providerCall->nameStart);
                if (nameIndex + 1 < tokens.size() && tokens[nameIndex + 1].text == "(")
                    callCandidates.emplace_back(nameIndex + 1, cursorIndex);
            }
            if (callCandidates.empty()) {
                std::vector<std::size_t> openParentheses;
                std::vector<std::pair<std::size_t, std::size_t> > completedParentheses;
                for (std::size_t index = 0; index < cursorIndex; ++index) {
                    const auto matching = matchingDelimiters.size() == tokens.size()
                                              ? matchingDelimiters[index]
                                              : tokens.size();
                    if (tokens[index].text == "(") {
                        if (matching == tokens.size() || matching >= cursorIndex)
                            openParentheses.push_back(index);
                    } else if (tokens[index].text == ")") {
                        if (matching < index && tokens[matching].text == "(")
                            completedParentheses.emplace_back(matching, index);
                        else if (matching == tokens.size() && !openParentheses.empty()) {
                            completedParentheses.emplace_back(openParentheses.back(), index);
                            openParentheses.pop_back();
                        }
                    }
                }
                for (auto open = openParentheses.rbegin(); open != openParentheses.rend(); ++open)
                    callCandidates.emplace_back(*open, cursorIndex);
                const auto cursorLine = PositionAt(sourceIndex, offset).line;
                for (auto call = completedParentheses.rbegin(); call != completedParentheses.rend(); ++call) {
                    if (PositionAt(sourceIndex, tokens[call->first].start).line != cursorLine) continue;
                    const bool onlyStatementEnd = std::all_of(tokens.begin() + call->second + 1,
                                                              tokens.begin() + cursorIndex, [](const Token &token) {
                                                                  return token.text == ";" || token.text == "}";
                                                              });
                    if (onlyStatementEnd) callCandidates.push_back(*call);
                }
            }
            const auto templateClose = [](const std::vector<Token> &sourceTokens, const std::size_t start,
                                          const std::size_t end) {
                int depth = 0;
                for (auto index = start; index < end; ++index) {
                    if (sourceTokens[index].text == "<") ++depth;
                    else if (sourceTokens[index].text == ">") --depth;
                    else if (sourceTokens[index].text == ">>") depth -= 2;
                    if (depth <= 0 && index > start) return index;
                }
                return end;
            };
            const auto isTemplateOpen = [&](const std::vector<Token> &sourceTokens, const std::size_t index,
                                            const std::size_t end) {
                if (index == 0 || sourceTokens[index].text != "<" ||
                    (!IsIdentifier(sourceTokens[index - 1]) && sourceTokens[index - 1].text != ">" &&
                     sourceTokens[index - 1].text != ">>"))
                    return false;
                const auto close = templateClose(sourceTokens, index, end);
                if (close == end || close + 1 >= end) return close != end;
                const auto &following = sourceTokens[close + 1];
                return following.text == "(" || following.text == "@" || following.text == "&" ||
                       following.text == "::" || following.text == "." || following.text == "[" || IsIdentifier(
                           following);
            };
            const auto parameterLabels = [&](const std::string &detail) {
                std::vector<std::string> labels;
                const auto signatureTokens = Tokenize(*lexerEngine_.engine, detail);
                const auto open = std::ranges::find(signatureTokens, std::string("("), &Token::text);
                if (open == signatureTokens.end()) return labels;
                const auto openIndex = static_cast<std::size_t>(open - signatureTokens.begin());
                const auto arguments = SplitArguments(signatureTokens, openIndex, signatureTokens.size(),
                                                      isTemplateOpen);
                if (!arguments.closed) return labels;
                for (const auto& [start, end] : arguments.ranges) {
                    if (start >= end) continue;
                    auto label = detail.substr(signatureTokens[start].start,
                                               signatureTokens[end - 1].end - signatureTokens[start].start);
                    while (!label.empty() && std::isspace(static_cast<unsigned char>(label.front()))) label.erase(
                        label.begin());
                    while (!label.empty() && std::isspace(static_cast<unsigned char>(label.back()))) label.pop_back();
                    if (!label.empty()) labels.push_back(std::move(label));
                }
                return labels;
            };

            for (const auto &call: callCandidates) {
                const auto open = call.first;
                const auto argumentEnd = call.second;
                if (open == 0 || !IsIdentifier(tokens[open - 1])) continue;
                const auto calleeIndex = open - 1;
                auto nameStart = calleeIndex;
                while (nameStart >= 2 && tokens[nameStart - 1].text == "::" && IsIdentifier(tokens[nameStart - 2]))
                    nameStart -= 2;
                const auto simpleName = tokens[calleeIndex].text;
                const auto query = QueryAt(*document, sourceIndex, calleeIndex, tokens[nameStart].start);
                const auto& matches = query.candidates;
                const auto unqualifiedDetail = [&](const std::string &detail) {
                    const auto signatureTokens = Tokenize(*lexerEngine_.engine, detail);
                    const auto open = std::ranges::find(signatureTokens, std::string("("), &Token::text);
                    if (open == signatureTokens.end() || open == signatureTokens.begin()) return detail;
                    const auto functionIndex = static_cast<std::size_t>(open - signatureTokens.begin()) - 1;
                    auto ownerStart = functionIndex;
                    while (ownerStart >= 2 && signatureTokens[ownerStart - 1].text == "::" &&
                           IsIdentifier(signatureTokens[ownerStart - 2]))
                        ownerStart -= 2;
                    if (ownerStart == functionIndex) return detail;
                    return detail.substr(0, signatureTokens[ownerStart].start) +
                           detail.substr(signatureTokens[functionIndex].start);
                };
                std::vector<const Symbol *> callables;
                std::set<std::string> seen;
                for (const auto *match: matches) {
                    if (match->kind != "function" && match->kind != "method") continue;
                    const auto detail = match->detail.empty() ? match->name : match->detail;
                    if (seen.insert(unqualifiedDetail(detail)).second) callables.push_back(match);
                }
                if (callables.empty()) continue;

                std::size_t activeParameter = providerCall && providerCall->nameStart == tokens[calleeIndex].start
                                                  ? providerActiveArgument
                                                  : 0;
                const bool hasProviderArgument = providerCall &&
                                                 providerCall->nameStart == tokens[calleeIndex].start;
                if (!hasProviderArgument)
                    activeParameter += SplitArguments(tokens, open, argumentEnd, isTemplateOpen).separators;

                std::string signatures = "[";
                bool first = true;
                for (const auto *callable: callables) {
                    const auto detail = callable->detail.empty() ? callable->name : callable->detail;
                    if (!first) signatures += ',';
                    first = false;
                    std::string parameters = "[";
                    std::vector<std::string> labels;
                    if (!callable->parameters.empty()) {
                        labels.reserve(callable->parameters.size());
                        for (const auto &parameter: callable->parameters) {
                            std::string label = parameter.type;
                            if ((parameter.flags & asTM_CONST) && label.rfind("const ", 0) != 0)
                                label = "const " + label;
                            switch (parameter.flags & (asTM_INREF | asTM_OUTREF)) {
                                case asTM_INREF: label += " &in"; break;
                                case asTM_OUTREF: label += " &out"; break;
                                case asTM_INOUTREF: label += " &inout"; break;
                                default: break;
                            }
                            if (!parameter.name.empty())
                                label += (label.empty() ? "" : " ") + parameter.name;
                            if (!parameter.defaultArgument.empty())
                                label += " = " + parameter.defaultArgument;
                            labels.push_back(std::move(label));
                        }
                    } else
                        labels = parameterLabels(detail);
                    for (std::size_t index = 0; index < labels.size(); ++index) {
                        if (index) parameters += ',';
                        parameters += "{\"label\":" + JsonQuote(labels[index]) + "}";
                    }
                    parameters += ']';
                    signatures += "{\"label\":" + JsonQuote(detail) + ",\"documentation\":" +
                            JsonQuote(detail) + ",\"parameters\":" + parameters + "}";
                }
                return "{\"signatures\":" + signatures + "],\"activeSignature\":0,\"activeParameter\":" +
                       std::to_string(activeParameter) + "}";
            }
            return "null";
        }

        std::string DocumentSymbols(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument")) return "[]";
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto document = documents_.find(uri);
            if (document == documents_.end()) return "[]";
            const auto &sourceIndex = SourceIndex(document->second);
            const auto outline = BuildDocumentOutline(document->second, sourceIndex, symbols_);
            std::string result = "[";
            bool first = true;
            if (hierarchicalDocumentSymbols_) {
                for (const auto &node: outline) {
                    if (!first) result += ',';
                    first = false;
                    result += DocumentSymbolJson(node, sourceIndex);
                }
            } else AppendFlatSymbols(outline, sourceIndex, uri, {}, result, first);
            return result + ']';
        }

        std::string FoldingRanges(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument")) return "[]";
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto found = documents_.find(uri);
            if (found == documents_.end()) return "[]";
            const auto& sourceIndex = SourceIndex(found->second);
            std::string result = "[";
            bool first = true;
            for (const auto& range : angelscript_lsp::source_structure::FoldableRanges(sourceIndex.structure)) {
                const auto start = PositionAt(sourceIndex, range.start);
                const auto end = PositionAt(sourceIndex, range.end);
                auto endLine = end.line;
                if (end.character == 0 && endLine > start.line) --endLine;
                if (endLine <= start.line) continue;
                if (!first) result += ',';
                first = false;
                result += "{\"startLine\":" + std::to_string(start.line) + ",\"endLine\":" +
                          std::to_string(endLine) + ",\"kind\":\"region\"}";
            }
            return result + ']';
        }

        std::string SelectionRanges(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument") || !params.has<jsonxx::Array>("positions")) return "[]";
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto found = documents_.find(uri);
            if (found == documents_.end()) return "[]";
            const auto& sourceIndex = SourceIndex(found->second);
            const auto& positions = params.get<jsonxx::Array>("positions");
            std::string result = "[";
            for (std::size_t index = 0; index < positions.size(); ++index) {
                if (index) result += ',';
                const auto position = ReadPosition(positions.get<jsonxx::Object>(static_cast<unsigned int>(index)));
                const auto offset = OffsetAt(sourceIndex, position);
                const auto ranges = angelscript_lsp::source_structure::SelectionRangesAt(sourceIndex.structure, offset);
                std::vector<angelscript_lsp::source_structure::ByteRange> chain;
                for (const auto& range : ranges) {
                    if (chain.empty() || (range.start <= chain.back().start && range.end >= chain.back().end))
                        chain.push_back(range);
                }
                if (chain.empty()) chain.push_back({offset, offset});

                std::string parent = "null";
                for (auto range = chain.rbegin(); range != chain.rend(); ++range) {
                    const auto start = PositionAt(sourceIndex, range->start);
                    const auto end = PositionAt(sourceIndex, range->end);
                    parent = "{\"range\":{\"start\":{\"line\":" + std::to_string(start.line) +
                             ",\"character\":" + std::to_string(start.character) + "},\"end\":{\"line\":" +
                             std::to_string(end.line) + ",\"character\":" + std::to_string(end.character) +
                             "}},\"parent\":" + parent + "}";
                }
                result += parent;
            }
            return result + ']';
        }

        std::string WorkspaceSymbols(const jsonxx::Object &params) const {
            const auto query = Lower(StringField(params, "query"));
            std::string result = "[";
            bool first = true;
            std::set<std::string> seen;
            for (const auto *symbolPointer: SymbolCandidates(query, true)) {
                const auto &symbol = *symbolPointer;
                if (symbol.path.empty() || symbol.row <= 0)
                    continue;
                const auto key = symbol.name + "\n" + symbol.path + "\n" + std::to_string(symbol.row);
                if (!seen.insert(key).second) continue;
                if (!first) result += ',';
                first = false;
                const int line = symbol.row - 1;
                const auto sourceIndex = SourceIndexForPath(symbol.path);
                int character = 0;
                if (sourceIndex) {
                    const auto lineStart = angelscript_lsp::source_index::LineStart(
                        *sourceIndex, static_cast<std::size_t>(line));
                    const auto lineEnd = angelscript_lsp::source_index::LineEnd(*sourceIndex, lineStart);
                    const auto byteColumn = static_cast<std::size_t>(std::max(0, symbol.column - 1));
                    const auto offset = lineStart + std::min(byteColumn, lineEnd - lineStart);
                    character = static_cast<int>(PositionAt(*sourceIndex, offset).character);
                }
                result += "{\"name\":" + JsonQuote(symbol.name) + ",\"kind\":" + std::to_string(
                            LspSymbolKind(symbol.kind)) +
                        ",\"containerName\":" + JsonQuote(symbol.owner) + ",\"location\":{\"uri\":" + JsonQuote(
                            UriForPath(symbol.path)) +
                        ",\"range\":{\"start\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(
                            character) +
                        "},\"end\":{\"line\":" + std::to_string(line) + ",\"character\":" +
                        std::to_string(character + static_cast<int>(Utf16Length(symbol.name, 0, symbol.name.size()))) +
                        "}}}}";
            }
            return result + ']';
        }
    };
}

int RunAngelScriptLsp(std::istream &input, std::ostream &output) {
    return LspServer(input, output).Run();
}