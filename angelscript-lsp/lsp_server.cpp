#include "lsp_server.h"

#include "analysis.h"
#include "analysis_engine.h"
#include "analysis_json.h"
#include "jsonxx.h"
#include "lsp_document_store.h"
#include "lsp_protocol.h"
#include "lsp_symbol_index.h"
#include "path_utils.h"
#include "string_utils.h"
#include "compiler/lexical_symbols.h"
#include "compiler/source_index.h"
#include "compiler/source_structure.h"
#include "features/text_document.h"
#include "features/signature_help.h"
#include "features/semantic_tokens.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
    namespace fs = std::filesystem;
    namespace path_utils = angelscript_lsp::path_utils;
    using path_utils::PathFromUri;
    using path_utils::UriFromPath;
    using Document = angelscript_lsp::document_store::Document;
    using DocumentSourceIndex = angelscript_lsp::document_store::SourceIndex;
    using ReceiverDeclaration = angelscript_lsp::document_store::ReceiverDeclaration;
    using ConversionHint = angelscript_lsp::features::text_document::ConversionHint;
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


    using Position = angelscript_lsp::source_index::Position;

    bool IsCallable(const std::string_view kind) {
        return kind == "function" || kind == "method";
    }

    bool PositionInHalfOpenRange(const Position &position, const Position &start, const Position &end) {
        return std::tie(position.line, position.character) >= std::tie(start.line, start.character) &&
               std::tie(position.line, position.character) < std::tie(end.line, end.character);
    }

    struct TypeConsensus {
        std::string type;
        bool ambiguous = false;

        void Add(const std::string &candidate) {
            if (candidate.empty()) return;
            if (!type.empty() && type != candidate) ambiguous = true;
            type = candidate;
        }
    };


    struct Symbol : AnalysisSymbol {
        bool sourceIndexed = false;
        std::string pathKey;

        Symbol() = default;
        Symbol(AnalysisSymbol&& analysis, const bool isSourceIndexed)
            : AnalysisSymbol(std::move(analysis)), sourceIndexed(isSourceIndexed),
              pathKey(path_utils::Key(fs::path(path))) {
        }
    };

    struct ReflectedFunctionSnapshot {
        Symbol function;
        std::shared_ptr<const DocumentSourceIndex> sourceIndex;
    };

    std::string JsonQuote(const std::string &value) {
        return analysis_json::Quote(value);
    }

    using analysis_json::LocationJson;
    using analysis_json::PositionJson;
    using analysis_json::RangeJson;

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

    bool SupportsMarkdown(const jsonxx::Array &formats) {
        for (unsigned int index = 0; index < formats.size(); ++index)
            if (formats.has<jsonxx::String>(index) && formats.get<jsonxx::String>(index) == "markdown") return true;
        return false;
    }

    std::string Lower(std::string value) {
        return angelscript_lsp::string_utils::Lowered(std::move(value));
    }

    Position ReadPosition(const jsonxx::Object &object) {
        return {
            static_cast<std::size_t>(std::max(0, IntegerField(object, "line"))),
            static_cast<std::size_t>(std::max(0, IntegerField(object, "character")))
        };
    }

    std::optional<std::pair<Position, Position>> ReadRange(const jsonxx::Object &object) {
        if (!object.has<jsonxx::Object>("start") || !object.has<jsonxx::Object>("end")) return std::nullopt;
        return std::make_pair(ReadPosition(object.get<jsonxx::Object>("start")),
                              ReadPosition(object.get<jsonxx::Object>("end")));
    }

    using analysis_json::AppendArraySeparator;

    void AppendJsonArraySeparator(std::string &output, bool &first) {
        AppendArraySeparator(output, first);
    }

    std::size_t OffsetAt(const DocumentSourceIndex &sourceIndex, const Position &position);
    std::size_t IdentifierTokenAt(const DocumentSourceIndex &sourceIndex, std::size_t offset);

    bool IdentifierStart(const unsigned char ch) {
        return angelscript_lsp::string_utils::IsIdentifierStart(static_cast<char>(ch));
    }

    bool IdentifierPart(const unsigned char ch) {
        return angelscript_lsp::string_utils::IsIdentifierPart(static_cast<char>(ch));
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

    std::size_t DeclarationPrefixNameIndex(const std::vector<Token> &tokens, const std::size_t index) {
        if (index >= tokens.size() ||
            (index && tokens[index - 1].text != ";" && tokens[index - 1].text != "{" &&
             tokens[index - 1].text != "}" && tokens[index - 1].text != "(" && tokens[index - 1].text != ","))
            return tokens.size();
        const auto nameIndex = EndOfType(tokens, index);
        if (nameIndex <= index || nameIndex + 1 >= tokens.size() || !IsIdentifier(tokens[nameIndex]))
            return tokens.size();
        return nameIndex;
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

    std::vector<ReceiverDeclaration> ReceiverDeclarations(const angelscript_lsp::source_index::Index &sourceIndex) {
        const auto &tokens = sourceIndex.tokens;
        const auto &functionNameTokens = sourceIndex.functionNameTokens;
        const auto &source = sourceIndex.sourceText;
        const auto sourceEnd = source.size();
        const auto scopeEndForBrace = [&](const std::size_t open) {
            if (open < sourceIndex.matchingDelimiters.size()) {
                const auto close = sourceIndex.matchingDelimiters[open];
                if (close > open && close < tokens.size()) return tokens[close].end;
            }
            return sourceEnd;
        };
        std::vector<std::size_t> stack;
        std::vector<ReceiverDeclaration> result;
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            if (tokens[index].text == "return" || tokens[index].text == "throw") continue;
            if (tokens[index].text == "{") stack.push_back(index);
            else if (tokens[index].text == "}" && !stack.empty()) stack.pop_back();
            const auto nameIndex = DeclarationPrefixNameIndex(tokens, index);
            if (nameIndex == tokens.size()) continue;
            const auto &following = tokens[nameIndex + 1].text;
            if (following != "=" && following != ";" && following != "," && following != ")") continue;
            auto scopeEnd = stack.empty() ? sourceEnd : scopeEndForBrace(stack.back());
            int functionRow = 0;
            std::string functionName;
            for (auto scope = stack.rbegin(); scope != stack.rend(); ++scope) {
                const auto name = functionNameTokens[*scope];
                if (name == tokens.size()) continue;
                functionRow = static_cast<int>(angelscript_lsp::source_index::PositionAt(
                    sourceIndex, tokens[name].start).line + 1);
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
                    scopeEnd = scopeEndForBrace(close);
                    functionRow = static_cast<int>(angelscript_lsp::source_index::PositionAt(
                        sourceIndex, tokens[open - 2].start).line + 1);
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

    DocumentSourceIndex BuildDocumentSourceIndex(const asIScriptEngine &engine, const std::string &source,
                                                  const bool utf8Positions) {
        DocumentSourceIndex index;
        static_cast<angelscript_lsp::source_index::Index&>(index) = angelscript_lsp::source_index::Build(
            engine, source, {.sectionName = "<lsp-document>",
                             .parserMode = angelscript_lsp::source_index::ParserMode::EnginePreferred,
                             .utf8Positions = utf8Positions});
        index.declarations = ReceiverDeclarations(index);
        std::unordered_map<std::size_t, std::size_t> declarationsByStart;
        declarationsByStart.reserve(index.declarations.size());
        for (std::size_t declarationIndex = 0; declarationIndex < index.declarations.size(); ++declarationIndex)
            declarationsByStart.emplace(index.declarations[declarationIndex].start, declarationIndex);
        for (const auto* local : angelscript_lsp::source_structure::LocalDeclarations(index.structure)) {
            if (!local->hasScopeRange || local->name.empty() || local->type.empty()) continue;
            const auto existing = declarationsByStart.find(local->nameStart);
            const auto functionRow = existing != declarationsByStart.end()
                                         ? index.declarations[existing->second].functionRow :
                (local->ownerFunction.empty() ? 0 :
                    static_cast<int>(angelscript_lsp::source_index::PositionAt(
                        index, local->ownerFunctionStart).line + 1));
            const auto typeTokens = Tokenize(engine, local->type);
            ReceiverDeclaration declaration{
                local->name, DeclaredType(typeTokens, 0, typeTokens.size(), false),
                DeclaredType(typeTokens, 0, typeTokens.size(), true),
                local->type, local->nameStart,
                local->scopeRange.end, functionRow,
                local->ownerFunction
            };
            if (declaration.type.empty()) continue;
            if (existing == declarationsByStart.end()) {
                declarationsByStart.emplace(local->nameStart, index.declarations.size());
                index.declarations.push_back(std::move(declaration));
            } else index.declarations[existing->second] = std::move(declaration);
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
        const auto name = script_tokenizer::LowerBoundByStart(tokens, declaration.start);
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

    std::string SymbolKey(const Symbol &symbol) {
        return symbol.name + '\n' + symbol.kind + '\n' + symbol.pathKey + '\n' +
               std::to_string(symbol.row) + '\n' + std::to_string(symbol.column);
    }

    std::size_t OffsetForSymbol(const DocumentSourceIndex &sourceIndex, const Symbol &symbol) {
        if (symbol.row <= 0) return sourceIndex.sourceText.size();
        const auto line = static_cast<std::size_t>(symbol.row - 1);
        const auto lineStart = angelscript_lsp::source_index::LineStart(sourceIndex, line);
        const auto lineEnd = angelscript_lsp::source_index::LineEnd(sourceIndex, lineStart);
        return std::min(lineStart + static_cast<std::size_t>(std::max(0, symbol.column - 1)), lineEnd);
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
        LspServer(std::istream &input, std::ostream &output) : input_(input), output_(output.rdbuf()),
                                                               root_(fs::current_path().string()) {
        }

        int Run() {
            CoutToStderr redirect;
            Trace("stdio server started");
            readerThread_ = std::thread([this] { ReadMessages(); });
            analysisThread_ = std::thread([this] { RunAnalysisWorker(); });
            while (running_) {
                ProcessAnalysisCompletions();
                StartDueDebouncedAnalysis();
                IncomingMessage incoming;
                if (!WaitForMessage(incoming)) {
                    if (InputFinished()) break;
                    continue;
                }
                if (!incoming.parsed) {
                    SendError("null", -32700, "Invalid JSON-RPC message.");
                    continue;
                }
                const auto &message = incoming.message;
                if (incoming.hasId && RequiresCurrentAnalysis(incoming.method) &&
                    initialized_ && !WaitForCurrentAnalysis(incoming.requestId))
                    continue;
                HandleMessage(message, incoming.method, incoming.requestId, incoming.hasId);
            }
            StopBackgroundThreads();
            ProcessAnalysisCompletions();
            Trace("input stream closed or server exited");
            return shutdownRequested_ && exitNotificationReceived_ ? 0 : 1;
        }

    private:
        struct AnalysisJob {
            AnalysisRequest request;
            std::uint64_t revision = 0;
            std::shared_ptr<std::atomic_bool> cancelled;
        };

        struct AnalysisCompletion {
            AnalysisResult result;
            std::uint64_t revision = 0;
        };

        struct IncomingMessage {
            jsonxx::Object message;
            std::string method;
            std::string requestId = "null";
            std::string cancellationId;
            bool hasId = false;
            bool parsed = false;
        };

        struct ReferenceIdentity {
            bool local = false;
            std::string pathKey;
            int row = 0;
            int column = 0;
            std::size_t offset = 0;
            std::string name;

            bool empty() const { return pathKey.empty(); }
            bool operator==(const ReferenceIdentity &) const = default;
            bool operator<(const ReferenceIdentity &other) const {
                return std::tie(local, pathKey, row, column, offset, name) <
                       std::tie(other.local, other.pathKey, other.row, other.column, other.offset, other.name);
            }
        };

        using CompilerTargetKey = std::tuple<std::string, std::string, std::string, std::string,
                                             std::string, int, int>;

        struct CachedCompilerTargetIdentity {
            ReferenceIdentity identity;
            std::string declarationPath;
            std::size_t declarationStart = 0;
        };

        struct ClassResolutionFacts {
            std::vector<const Symbol *> candidates;
            std::unordered_map<const Symbol *, bool> classBodies;
            bool ambiguous = false;
        };

        std::istream &input_;
        std::ostream output_;
        std::string root_;
        AnalysisEngine lexerEngine_;
        std::vector<std::string> apiDirectories_;
        std::vector<std::string> defaultApiDirectories_;
        std::vector<AnalysisModuleRequest> modules_;
        bool analyzeOnChange_ = true;
        int analysisDebounceMs_ = 300;
        bool enableDiagnostics_ = true;
        int maxCompletionItems_ = 500;
        bool hierarchicalDocumentSymbols_ = false;
        bool completionSnippetSupport_ = false;
        bool completionMarkdownSupport_ = false;
        bool hoverMarkdownSupport_ = false;
        std::string positionEncoding_ = "utf-16";
        angelscript_lsp::document_store::Store documents_;
        std::vector<Symbol> symbols_;
        angelscript_lsp::symbol_index::Index symbolNameIndex_;
        mutable std::map<std::pair<std::string, std::string>, std::vector<std::string>> classHierarchyCache_;
        mutable std::map<std::string, ClassResolutionFacts> classResolutionCache_;
        std::map<std::string, std::vector<ConversionHint>> conversionHintsByPath_;
        std::map<std::string, std::vector<AnalysisStatementReferences>> compilerReferences_;
        mutable std::map<CompilerTargetKey, CachedCompilerTargetIdentity> compilerTargetIdentityCache_;
        mutable std::unordered_map<std::string, std::string> pathKeyCache_;
        std::unordered_map<std::string, bool> documentAnalysisCurrent_;
        std::set<std::string> symbolNamespaces_;
        mutable angelscript_lsp::features::semantic_tokens::SnapshotStore semanticTokenStore_;
        std::vector<ReflectedFunctionSnapshot> reflectedFunctionSnapshots_;
        mutable std::optional<std::vector<std::string>> nativeApiSourcePathsCache_;
        std::set<std::string> diagnosticUris_;
        std::map<std::string, std::string> analyzedSourcePaths_;
        bool initialized_ = false;
        bool shutdownRequested_ = false;
        bool exitNotificationReceived_ = false;
        bool running_ = true;
        std::string configurationError_;
        bool initialAnalysisReported_ = false;
        bool engineEnvironmentNotificationShown_ = false;
        std::uint64_t documentRevision_ = 0;
        std::uint64_t analysisRevision_ = 0;
        bool hasAnalysis_ = false;
        std::optional<std::chrono::steady_clock::time_point> analysisDebounceDeadline_;
        std::mutex asyncMutex_;
        std::condition_variable asyncCondition_;
        std::deque<IncomingMessage> incomingMessages_;
        std::unordered_set<std::string> pendingCancellationIds_;
        std::deque<AnalysisCompletion> completedAnalyses_;
        std::optional<AnalysisJob> pendingAnalysis_;
        std::shared_ptr<std::atomic_bool> activeAnalysisCancellation_;
        bool analysisBusy_ = false;
        std::uint64_t activeAnalysisRevision_ = 0;
        bool inputFinished_ = false;
        bool stopAnalysis_ = false;
        std::thread readerThread_;
        std::thread analysisThread_;

        void ReadMessages() {
            std::string payload;
            while (ReadMessage(payload)) {
                IncomingMessage incoming;
                incoming.parsed = incoming.message.parse(payload);
                if (incoming.parsed) {
                    incoming.method = StringField(incoming.message, "method");
                    incoming.hasId = incoming.message.has<jsonxx::Value>("id");
                    if (incoming.hasId)
                        incoming.requestId = IdString(incoming.message.get<jsonxx::Value>("id"));
                    if (incoming.method == "$/cancelRequest" &&
                        incoming.message.has<jsonxx::Object>("params")) {
                        const auto params = incoming.message.get<jsonxx::Object>("params");
                        if (params.has<jsonxx::Value>("id"))
                            incoming.cancellationId = IdString(params.get<jsonxx::Value>("id"));
                    }
                }
                const bool exitReceived = incoming.method == "exit";
                {
                    std::lock_guard lock(asyncMutex_);
                    if (!incoming.cancellationId.empty())
                        pendingCancellationIds_.insert(incoming.cancellationId);
                    incomingMessages_.push_back(std::move(incoming));
                }
                asyncCondition_.notify_all();
                if (exitReceived) break;
                payload.clear();
            }
            {
                std::lock_guard lock(asyncMutex_);
                inputFinished_ = true;
            }
            asyncCondition_.notify_all();
        }

        void RunAnalysisWorker() {
            AnalysisEngine engine;
            while (true) {
                AnalysisJob job;
                {
                    std::unique_lock lock(asyncMutex_);
                    asyncCondition_.wait(lock, [&] { return stopAnalysis_ || pendingAnalysis_.has_value(); });
                    if (stopAnalysis_ && !pendingAnalysis_) break;
                    job = std::move(*pendingAnalysis_);
                    pendingAnalysis_.reset();
                    activeAnalysisCancellation_ = job.cancelled;
                    analysisBusy_ = true;
                    activeAnalysisRevision_ = job.revision;
                }
                auto result = AnalyzeAngelScriptRequest(job.request, &engine);
                {
                    std::lock_guard lock(asyncMutex_);
                    completedAnalyses_.push_back({std::move(result), job.revision});
                    analysisBusy_ = false;
                    if (activeAnalysisCancellation_ == job.cancelled)
                        activeAnalysisCancellation_.reset();
                }
                asyncCondition_.notify_all();
            }
        }

        bool WaitForMessage(IncomingMessage &incoming) {
            std::unique_lock lock(asyncMutex_);
            asyncCondition_.wait_until(lock,
                                       analysisDebounceDeadline_.value_or(
                                           std::chrono::steady_clock::time_point::max()),
                                       [&] {
                                           return !incomingMessages_.empty() || !completedAnalyses_.empty() ||
                                                  inputFinished_;
                                       });
            if (incomingMessages_.empty()) return false;
            incoming = std::move(incomingMessages_.front());
            incomingMessages_.pop_front();
            if (!incoming.cancellationId.empty())
                pendingCancellationIds_.erase(incoming.cancellationId);
            return true;
        }

        void StopBackgroundThreads() {
            {
                std::lock_guard lock(asyncMutex_);
                stopAnalysis_ = true;
            }
            CancelOutstandingAnalysis();
            asyncCondition_.notify_all();
            if (readerThread_.joinable()) readerThread_.join();
            if (analysisThread_.joinable()) analysisThread_.join();
        }

        bool InputFinished() {
            std::lock_guard lock(asyncMutex_);
            return inputFinished_ && incomingMessages_.empty();
        }

        static bool RequiresCurrentAnalysis(const std::string &method) {
            static const std::unordered_set<std::string_view> methods = {
                "textDocument/completion", "completionItem/resolve", "textDocument/hover",
                "textDocument/definition", "textDocument/declaration", "textDocument/typeDefinition",
                "textDocument/implementation", "textDocument/references", "textDocument/prepareRename",
                "textDocument/rename", "textDocument/documentHighlight", "textDocument/signatureHelp",
                "textDocument/inlayHint", "textDocument/semanticTokens/full", "textDocument/semanticTokens/range",
                "textDocument/semanticTokens/full/delta", "textDocument/documentSymbol", "textDocument/codeAction",
                "typeHierarchy/prepare", "typeHierarchy/supertypes", "typeHierarchy/subtypes",
                "textDocument/prepareCallHierarchy", "callHierarchy/incomingCalls", "callHierarchy/outgoingCalls",
                "workspace/symbol"
            };
            return methods.contains(method);
        }

        bool HasCancellationLocked(const std::string &requestId) const {
            return pendingCancellationIds_.contains(requestId);
        }

        bool ConsumeCancellation(const std::string &requestId) {
            std::lock_guard lock(asyncMutex_);
            if (!pendingCancellationIds_.erase(requestId)) return false;
            for (auto message = incomingMessages_.begin(); message != incomingMessages_.end(); ++message) {
                if (message->method != "$/cancelRequest" || message->cancellationId != requestId) continue;
                incomingMessages_.erase(message);
                return true;
            }
            return false;
        }

        void CancelOutstandingAnalysis() {
            std::lock_guard lock(asyncMutex_);
            if (activeAnalysisCancellation_)
                activeAnalysisCancellation_->store(true, std::memory_order_relaxed);
            if (pendingAnalysis_) {
                pendingAnalysis_->cancelled->store(true, std::memory_order_relaxed);
                pendingAnalysis_.reset();
            }
        }

        bool HasAnalysisForRevision(const std::uint64_t revision) {
            std::lock_guard lock(asyncMutex_);
            if ((analysisBusy_ && activeAnalysisRevision_ == revision) ||
                (pendingAnalysis_ && pendingAnalysis_->revision == revision))
                return true;
            return std::ranges::any_of(completedAnalyses_, [&](const AnalysisCompletion &completion) {
                return completion.revision == revision;
            });
        }

        void DebounceAnalysis() {
            CancelOutstandingAnalysis();
            analysisDebounceDeadline_ = std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(analysisDebounceMs_);
        }

        void ScheduleAnalysis() {
            auto cancelled = std::make_shared<std::atomic_bool>(false);
            auto request = BuildAnalysisRequest();
            request.cancelled = [cancelled] { return cancelled->load(std::memory_order_relaxed); };
            AnalysisJob job{std::move(request), documentRevision_, std::move(cancelled)};
            CancelOutstandingAnalysis();
            {
                std::lock_guard lock(asyncMutex_);
                pendingAnalysis_ = std::move(job);
            }
            asyncCondition_.notify_all();
        }

        void ProcessAnalysisCompletions() {
            std::deque<AnalysisCompletion> completions;
            {
                std::lock_guard lock(asyncMutex_);
                completions.swap(completedAnalyses_);
            }
            for (auto &completion : completions) {
                if (completion.result.status == "cancelled" || completion.revision != documentRevision_)
                    continue;
                ApplyAnalysisResult(std::move(completion.result), completion.revision);
            }
        }

        void StartDueDebouncedAnalysis() {
            if (!analysisDebounceDeadline_ || std::chrono::steady_clock::now() < *analysisDebounceDeadline_)
                return;
            analysisDebounceDeadline_.reset();
            ScheduleAnalysis();
        }

        bool WaitForCurrentAnalysis(const std::string &requestId) {
            if (!analyzeOnChange_ && !analysisDebounceDeadline_ && hasAnalysis_ &&
                !HasAnalysisForRevision(documentRevision_))
                return true;
            if (analysisDebounceDeadline_) {
                analysisDebounceDeadline_.reset();
                CancelOutstandingAnalysis();
            }
            while (true) {
                ProcessAnalysisCompletions();
                if (ConsumeCancellation(requestId)) {
                    CancelOutstandingAnalysis();
                    SendError(requestId, -32800, "Request cancelled.");
                    return false;
                }
                if (hasAnalysis_ && analysisRevision_ == documentRevision_) return true;
                if (!HasAnalysisForRevision(documentRevision_)) ScheduleAnalysis();
                std::unique_lock lock(asyncMutex_);
                asyncCondition_.wait(lock, [&] {
                    return !completedAnalyses_.empty() || HasCancellationLocked(requestId);
                });
            }
        }

        angelscript_lsp::document_store::Store::IndexBuilder SourceIndexBuilder() const {
            return [this](const std::string& source) {
                return std::make_shared<DocumentSourceIndex>(
                    BuildDocumentSourceIndex(*lexerEngine_.engine, source, positionEncoding_ == "utf-8"));
            };
        }

        std::shared_ptr<const DocumentSourceIndex> SharedSourceIndex(const Document &document) const {
            return documents_.SharedSourceIndex(document, SourceIndexBuilder());
        }

        const DocumentSourceIndex &SourceIndex(const Document &document) const {
            return *SharedSourceIndex(document);
        }

        std::shared_ptr<const DocumentSourceIndex> SourceIndexForPath(const std::string &path) const {
            return documents_.SourceIndexForPath(path, SourceIndexBuilder());
        }

        const std::string &PathKey(const std::string &path) const {
            if (const auto found = pathKeyCache_.find(path); found != pathKeyCache_.end()) return found->second;
            return pathKeyCache_.emplace(path, path_utils::Key(fs::path(path))).first->second;
        }

        const std::string &DocumentPathKey(const Document &document) const {
            return document.pathKey.empty() ? PathKey(document.path) : document.pathKey;
        }

        void SetDocumentsAnalysisCurrent(const bool current) {
            documentAnalysisCurrent_.clear();
            for (auto &entry : documents_) {
                const auto &pathKey = DocumentPathKey(entry.second);
                const auto [found, inserted] = documentAnalysisCurrent_.emplace(pathKey, current);
                if (!inserted) found->second = found->second && current;
            }
        }

        bool IsDocumentAnalysisCurrent(const Document &document) const {
            const auto current = documentAnalysisCurrent_.find(DocumentPathKey(document));
            return current != documentAnalysisCurrent_.end() && current->second;
        }

        std::pair<Position, Position> CompilerLocationRange(const Symbol &symbol) const {
            const auto line = symbol.row > 0 ? static_cast<std::size_t>(symbol.row - 1) : 0;
            const auto sourceIndex = SourceIndexForPath(symbol.path);
            auto character = std::size_t{0};
            auto utf8Positions = positionEncoding_ == "utf-8";
            if (sourceIndex) {
                const auto lineStart = angelscript_lsp::source_index::LineStart(*sourceIndex, line);
                const auto lineEnd = angelscript_lsp::source_index::LineEnd(*sourceIndex, lineStart);
                const auto byteColumn = static_cast<std::size_t>(std::max(0, symbol.column - 1));
                const auto offset = lineStart + std::min(byteColumn, lineEnd - lineStart);
                character = PositionAt(*sourceIndex, offset).character;
                utf8Positions = sourceIndex->utf8Positions;
            }
            const auto endCharacter = character + angelscript_lsp::source_index::CharacterLength(
                symbol.name, utf8Positions);
            return {{line, character}, {line, endCharacter}};
        }

        void RebuildSymbolNameIndex() {
            std::vector<std::string> names;
            names.reserve(symbols_.size());
            classHierarchyCache_.clear();
            classResolutionCache_.clear();
            symbolNamespaces_.clear();
            for (const auto& symbol : symbols_) {
                names.push_back(symbol.name);
                if (symbol.kind != "class" && symbol.kind != "interface" && symbol.kind != "struct" &&
                    symbol.kind != "enum" && symbol.kind != "funcdef" && symbol.kind != "function" &&
                    symbol.kind != "global")
                    continue;
                auto end = symbol.owner.find("::");
                while (end != std::string::npos) {
                    symbolNamespaces_.insert(symbol.owner.substr(0, end));
                    end = symbol.owner.find("::", end + 2);
                }
                if (!symbol.owner.empty()) symbolNamespaces_.insert(symbol.owner);
            }
            symbolNameIndex_.Rebuild(names);
        }

        void MergeLexicalSymbols(const Document &document, const bool replaceDocumentSymbols,
                                 const bool rebuildNameIndex = true,
                                 std::unordered_set<std::string> *sharedSymbolKeys = nullptr) {
            bool symbolsChanged = false;
            if (replaceDocumentSymbols) {
                const auto &documentPath = DocumentPathKey(document);
                symbolsChanged = std::erase_if(symbols_, [&](const Symbol &symbol) {
                    return symbol.sourceIndexed && symbol.pathKey == documentPath;
                }) != 0;
            }
            std::unordered_set<std::string> localSymbolKeys;
            if (!sharedSymbolKeys) {
                localSymbolKeys.reserve(symbols_.size());
                for (const auto &symbol: symbols_)
                    localSymbolKeys.insert(SymbolKey(symbol));
                sharedSymbolKeys = &localSymbolKeys;
            }
            auto lexical = angelscript_lsp::compiler::lexical_symbols::Compute(SourceIndex(document), document.path);
            for (auto &analysisSymbol : lexical) {
                Symbol symbol(std::move(analysisSymbol), true);
                if (sharedSymbolKeys->insert(SymbolKey(symbol)).second) {
                    symbols_.push_back(std::move(symbol));
                    symbolsChanged = true;
                }
            }
            if (symbolsChanged && rebuildNameIndex) RebuildSymbolNameIndex();
        }

        void RefreshLexicalSymbols(const Document &document) {
            MergeLexicalSymbols(document, true);
        }

        bool ReadMessage(std::string &payload) {
            return angelscript_lsp::lsp_protocol::ReadMessage(input_, payload);
        }

        void Send(const std::string &message) {
            Trace("sending response (" + std::to_string(message.size()) + " bytes)");
            angelscript_lsp::lsp_protocol::WriteMessage(output_, message);
        }

        void SendResponse(const std::string &id, const std::string &result) {
            Send(angelscript_lsp::lsp_protocol::Response(id, result));
        }

        void SendError(const std::string &id, const int code, const std::string &message) {
            Send(angelscript_lsp::lsp_protocol::Error(id, code, message));
        }

        void Notify(const std::string &method, const std::string &params) {
            Send(angelscript_lsp::lsp_protocol::Notification(method, params));
        }

        static std::string IdString(const jsonxx::Value &value) {
            std::ostringstream output;
            output << value;
            return output.str();
        }

        void HandleMessage(const jsonxx::Object &message, const std::string &method,
                           const std::string &id, const bool hasId) {
            Trace("request: " + method);
            if (method.empty()) return;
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
                if (initialized_ && (!hasAnalysis_ || analysisRevision_ != documentRevision_ ||
                                     analysisDebounceDeadline_))
                    WaitForCurrentAnalysis("null");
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
            std::string rootUri;
            if (params.has<jsonxx::Array>("workspaceFolders")) {
                const auto &folders = params.get<jsonxx::Array>("workspaceFolders");
                if (folders.size() > 0 && folders.has<jsonxx::Object>(0))
                    rootUri = StringField(folders.get<jsonxx::Object>(0), "uri");
            }
            if (rootUri.empty()) rootUri = StringField(params, "rootUri");
            if (!rootUri.empty()) root_ = PathFromUri(rootUri);
            else if (params.has<jsonxx::String>("rootPath")) root_ = params.get<jsonxx::String>("rootPath");
            if (params.has<jsonxx::Object>("capabilities")) {
                const auto capabilities = params.get<jsonxx::Object>("capabilities");
                if (capabilities.has<jsonxx::Object>("general")) {
                    const auto general = capabilities.get<jsonxx::Object>("general");
                    if (general.has<jsonxx::Array>("positionEncodings")) {
                        const auto encodings = general.get<jsonxx::Array>("positionEncodings");
                        for (unsigned int index = 0; index < encodings.size(); ++index) {
                            if (!encodings.has<jsonxx::String>(index)) continue;
                            const auto encoding = encodings.get<jsonxx::String>(index);
                            if (encoding == "utf-8" || encoding == "utf-16") {
                                positionEncoding_ = encoding;
                                break;
                            }
                        }
                    }
                }
                if (capabilities.has<jsonxx::Object>("textDocument")) {
                    const auto textDocument = capabilities.get<jsonxx::Object>("textDocument");
                    if (textDocument.has<jsonxx::Object>("documentSymbol")) {
                        const auto documentSymbol = textDocument.get<jsonxx::Object>("documentSymbol");
                        hierarchicalDocumentSymbols_ = BooleanField(documentSymbol, "hierarchicalDocumentSymbolSupport",
                                                                    false);
                    }
                    if (textDocument.has<jsonxx::Object>("hover")) {
                        const auto hover = textDocument.get<jsonxx::Object>("hover");
                        if (hover.has<jsonxx::Array>("contentFormat"))
                            hoverMarkdownSupport_ = SupportsMarkdown(hover.get<jsonxx::Array>("contentFormat"));
                    }
                    if (textDocument.has<jsonxx::Object>("completion")) {
                        const auto completion = textDocument.get<jsonxx::Object>("completion");
                        if (completion.has<jsonxx::Object>("completionItem")) {
                            const auto completionItem = completion.get<jsonxx::Object>("completionItem");
                            completionSnippetSupport_ = BooleanField(completionItem, "snippetSupport", false);
                            if (completionItem.has<jsonxx::Array>("documentationFormat"))
                                completionMarkdownSupport_ = SupportsMarkdown(
                                    completionItem.get<jsonxx::Array>("documentationFormat"));
                        }
                    }
                }
            }
            LoadWorkspaceConfiguration();
            if (params.has<jsonxx::Object>("initializationOptions")) Configure(
                params.get<jsonxx::Object>("initializationOptions"));
            initialized_ = true;
            SendResponse(id, angelscript_lsp::lsp_protocol::InitializeResult(positionEncoding_));
            if (!configurationError_.empty()) {
                Notify("window/logMessage", analysis_json::LogMessageJson(1, configurationError_));
            }
        }

        void Configure(const jsonxx::Object &supplied) {
            const jsonxx::Object options = supplied.has<jsonxx::Object>("coppercubeAngelScript")
                                               ? supplied.get<jsonxx::Object>("coppercubeAngelScript")
                                               : supplied;
            if (options.has<jsonxx::Array>("apiDirectories")) {
                apiDirectories_ = ReadStringArray(options, "apiDirectories");
                nativeApiSourcePathsCache_.reset();
            }
            if (options.has<jsonxx::Array>("defaultApiDirectories")) {
                defaultApiDirectories_ = ReadStringArray(options, "defaultApiDirectories");
                nativeApiSourcePathsCache_.reset();
            }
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
            if (options.has<jsonxx::Number>("analysisDebounceMs"))
                analysisDebounceMs_ = std::clamp(IntegerField(options, "analysisDebounceMs"), 0, 5000);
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
                if (configuration.parse(path_utils::ReadFile(candidate)))
                    Configure(configuration);
                else
                    configurationError_ = "Could not parse " + candidate.filename().string() +
                                          " workspace configuration.";
                return;
            }
        }

        void HandleNotification(const std::string &method, const jsonxx::Object &params) {
            if (method == "initialized") DebounceAnalysis();
            else if (method == "textDocument/didOpen") OpenDocument(params);
            else if (method == "textDocument/didChange") ChangeDocument(params);
            else if (method == "textDocument/didClose") CloseDocument(params);
            else if (method == "textDocument/didSave") {
                SetDocumentsAnalysisCurrent(false);
                ++documentRevision_;
                DebounceAnalysis();
            }
            else if (method == "workspace/didChangeConfiguration") {
                if (params.has<jsonxx::Object>("settings")) Configure(params.get<jsonxx::Object>("settings"));
                SetDocumentsAnalysisCurrent(false);
                ++documentRevision_;
                DebounceAnalysis();
            } else if (method == "workspace/didChangeWatchedFiles") {
                nativeApiSourcePathsCache_.reset();
                SetDocumentsAnalysisCurrent(false);
                ++documentRevision_;
                DebounceAnalysis();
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
            documents_[uri].pathKey = PathKey(documents_[uri].path);
            SetDocumentsAnalysisCurrent(false);
            ++documentRevision_;
            DebounceAnalysis();
        }

        void ChangeDocument(const jsonxx::Object &params) {
            if (!params.has<jsonxx::Object>("textDocument") || !params.has<jsonxx::Array>("contentChanges")) return;
            const auto textDocument = params.get<jsonxx::Object>("textDocument");
            const auto uri = StringField(textDocument, "uri");
            auto found = documents_.find(uri);
            if (found == documents_.end()) return;
            found->second.version = IntegerField(textDocument, "version", found->second.version);
            bool changed = false;
            const auto &changes = params.get<jsonxx::Array>("contentChanges");
            for (unsigned int index = 0; index < changes.size(); ++index) {
                if (!changes.has<jsonxx::Object>(index)) continue;
                const auto change = changes.get<jsonxx::Object>(index);
                const auto inserted = StringField(change, "text");
                if (!change.has<jsonxx::Object>("range")) {
                    found->second.text = inserted;
                    changed = true;
                    continue;
                }
                const auto range = change.get<jsonxx::Object>("range");
                if (!range.has<jsonxx::Object>("start") || !range.has<jsonxx::Object>("end")) continue;
                const auto start = angelscript_lsp::source_index::OffsetAt(
                    found->second.text, ReadPosition(range.get<jsonxx::Object>("start")), positionEncoding_ == "utf-8");
                const auto end = angelscript_lsp::source_index::OffsetAt(
                    found->second.text, ReadPosition(range.get<jsonxx::Object>("end")), positionEncoding_ == "utf-8");
                found->second.text.replace(start, end >= start ? end - start : 0, inserted);
                changed = true;
            }
            if (changed) ++found->second.revision;
            if (!analyzeOnChange_) RefreshLexicalSymbols(found->second);
            SetDocumentsAnalysisCurrent(false);
            ++documentRevision_;
            if (analyzeOnChange_) DebounceAnalysis();
        }

        void CloseDocument(const jsonxx::Object &params) {
            if (!params.has<jsonxx::Object>("textDocument")) return;
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            documents_.erase(uri);
            SetDocumentsAnalysisCurrent(false);
            diagnosticUris_.erase(uri);
            Notify("textDocument/publishDiagnostics", "{\"uri\":" + JsonQuote(uri) + ",\"diagnostics\":[]}");
            ++documentRevision_;
            DebounceAnalysis();
        }

        AnalysisRequest BuildAnalysisRequest() const {
            AnalysisRequest request;
            request.root = root_;
            request.apiDirectoriesProvided = !apiDirectories_.empty();
            request.apiDirectories = apiDirectories_;
            request.defaultApiDirectories = defaultApiDirectories_;
            request.modules = modules_;
            for (const auto &entry: documents_)
                request.openDocuments.push_back({entry.second.path, entry.second.text});
            return request;
        }

        void ApplyAnalysisResult(AnalysisResult result, const std::uint64_t revision) {
            Trace("analysis completed");
            analysisRevision_ = revision;
            hasAnalysis_ = true;
            analyzedSourcePaths_.clear();
            for (const auto &module : result.modules)
                for (const auto &path : module.sources)
                    analyzedSourcePaths_.emplace(PathKey(path), path);
            SetDocumentsAnalysisCurrent(true);
            if (!result.error.empty()) {
                Notify("window/logMessage", analysis_json::LogMessageJson(1, result.error));
            }
            if (result.engineReady && !initialAnalysisReported_) {
                const auto apiFileCount = result.nativeApiFiles.size();
                const auto moduleCount = result.modules.size();
                const auto message = "AngelScript analysis engine started successfully; registered " +
                                     std::to_string(apiFileCount) + " native API file(s) and analyzed " +
                                     std::to_string(moduleCount) + " module(s).";
                Notify("window/logMessage", analysis_json::LogMessageJson(3, message));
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
                    Notify("window/logMessage", analysis_json::LogMessageJson(module.success ? 3 : 1, message));
                }
                initialAnalysisReported_ = true;
            }
            compilerReferences_.clear();
            compilerTargetIdentityCache_.clear();
            for (auto &reference : result.references)
            {
                const auto key = PathKey(reference.path);
                for (auto &target : reference.targets)
                    if (!target.path.empty()) target.pathKey = PathKey(target.path);
                compilerReferences_[key].push_back(std::move(reference));
            }
            for (auto &[path, references] : compilerReferences_)
            {
                static_cast<void>(path);
                std::ranges::sort(references, [](const AnalysisStatementReferences &left,
                                                  const AnalysisStatementReferences &right)
                {
                    return std::tie(left.row, left.column, left.endRow, left.endColumn) <
                           std::tie(right.row, right.column, right.endRow, right.endColumn);
                });
            }
            symbols_.clear();
            symbolNameIndex_.Rebuild({});
            conversionHintsByPath_.clear();
            symbols_.reserve(result.symbols.size());
            for (auto &symbol: result.symbols)
                symbols_.emplace_back(std::move(symbol), false);
            for (const auto &conversion: result.conversions) {
                if (conversion.path.empty() || conversion.targetType.empty()) continue;
                const auto &pathKey = PathKey(conversion.path);
                conversionHintsByPath_[pathKey].push_back(
                    {conversion.offset, conversion.targetType});
            }
            std::set<std::string> refreshedSnapshotPaths;
            for (const auto &symbol: symbols_) {
                if (symbol.sourceIndexed || (symbol.kind != "function" && symbol.kind != "method") ||
                    symbol.path.empty() || symbol.row <= 0)
                    continue;
                auto sourceIndex = SourceIndexForPath(symbol.path);
                if (!sourceIndex || sourceIndex->sourceText.empty()) continue;
                const auto &normalizedPath = symbol.pathKey;
                if (refreshedSnapshotPaths.insert(normalizedPath).second) {
                    std::erase_if(reflectedFunctionSnapshots_,
                                  [&](const ReflectedFunctionSnapshot &previous) {
                                      return previous.function.pathKey == normalizedPath;
                                  });
                }
                reflectedFunctionSnapshots_.push_back({symbol, std::move(sourceIndex)});
            }
            std::unordered_set<std::string> symbolKeys;
            symbolKeys.reserve(symbols_.size());
            for (const auto &symbol: symbols_)
                symbolKeys.insert(SymbolKey(symbol));
            for (const auto &entry: documents_)
                MergeLexicalSymbols(entry.second, false, false, &symbolKeys);
            RebuildSymbolNameIndex();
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
                Notify("textDocument/publishDiagnostics", analysis_json::PublishDiagnosticsJson(uri, "[]"));
            diagnosticUris_.clear();
        }

        void PublishFailureDiagnostic(const std::string &message) {
            std::set<std::string> currentUris;
            for (const auto &entry: documents_) {
                const auto &uri = entry.first;
                const auto &document = entry.second;
                const Position start{0, 0};
                const Position end{0, 1};
                const auto item = analysis_json::JsonObjectBuilder()
                    .Raw("range", RangeJson(start, end))
                    .Number("severity", 1)
                    .String("source", "AngelScript")
                    .String("message", message)
                    .Finish();
                const auto diagnostics = analysis_json::JsonArrayBuilder().Raw(item).Finish();
                Notify("textDocument/publishDiagnostics",
                       analysis_json::PublishDiagnosticsJson(uri, diagnostics, document.version));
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
                const auto sourceIndex = SourceIndexForPath(path);
                const int line = std::max(0, diagnostic.row - 1);
                const int columnBytes = std::max(0, diagnostic.column - 1);
                const auto lineText = sourceIndex
                                          ? angelscript_lsp::source_index::LineText(
                                                *sourceIndex, static_cast<std::size_t>(line))
                                          : std::string{};
                const auto positionAtByteColumn = [&](const std::size_t byteColumn) {
                    if (!sourceIndex) return std::size_t{0};
                    const auto lineStart = angelscript_lsp::source_index::LineStart(
                        *sourceIndex, static_cast<std::size_t>(line));
                    const auto offset = lineStart + std::min(byteColumn, lineText.size());
                    return PositionAt(*sourceIndex, offset).character;
                };
                const auto character = positionAtByteColumn(static_cast<std::size_t>(columnBytes));
                std::size_t tokenEndBytes = std::min<std::size_t>(static_cast<std::size_t>(columnBytes),
                                                                  lineText.size());
                while (tokenEndBytes < lineText.size()) {
                    const auto value = static_cast<unsigned char>(lineText[tokenEndBytes]);
                    if (!IdentifierPart(value)) break;
                    ++tokenEndBytes;
                }
                const auto end = tokenEndBytes > static_cast<std::size_t>(columnBytes)
                                     ? positionAtByteColumn(tokenEndBytes)
                                     : character + (character < (sourceIndex
                                         ? angelscript_lsp::source_index::CharacterLength(
                                               lineText, sourceIndex->utf8Positions)
                                         : 0) ? 1 : 0);
                const auto severity = diagnostic.severity == 2 ? 2 : 1;
                const Position start{static_cast<std::size_t>(line), static_cast<std::size_t>(character)};
                const Position finish{static_cast<std::size_t>(line), static_cast<std::size_t>(end)};
                const auto message = diagnostic.message.empty()
                                         ? std::string("AngelScript compiler diagnostic.")
                                         : diagnostic.message;
                const auto item = analysis_json::JsonObjectBuilder()
                    .Raw("range", RangeJson(start, finish))
                    .Number("severity", severity)
                    .String("source", "AngelScript")
                    .String("message", message)
                    .Finish();
                diagnosticsByUri[uri].push_back(item);
            }
            std::set<std::string> currentUris;
            for (const auto &entry: diagnosticsByUri) {
                analysis_json::JsonArrayBuilder diagnostics;
                for (const auto &diagnostic : entry.second) {
                    diagnostics.Raw(diagnostic);
                }
                const auto document = documents_.find(entry.first);
                const auto version = document == documents_.end()
                                         ? std::optional<int>{}
                                         : std::optional<int>{document->second.version};
                Notify("textDocument/publishDiagnostics",
                       analysis_json::PublishDiagnosticsJson(entry.first, diagnostics.Finish(), version));
                currentUris.insert(entry.first);
            }
            for (const auto &uri: diagnosticUris_)
                if (!currentUris.contains(uri))
                    Notify("textDocument/publishDiagnostics", analysis_json::PublishDiagnosticsJson(uri, "[]"));
            diagnosticUris_ = std::move(currentUris);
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
            std::vector<const AnalysisReferenceTarget *> compilerTargets;
            bool ambiguousContext = false;
            bool allCandidatesCurrent = true;
        };

        struct DeclarationLocation {
            std::string path;
            std::size_t start = 0;
            std::size_t end = 0;
        };

        std::string ReflectedLocalType(const Document &document, const DocumentSourceIndex &sourceIndex,
                                       const ReceiverDeclaration &declaration,
                                       const std::string &localName) const {
            if (!IsDocumentAnalysisCurrent(document) || declaration.functionName.empty() || declaration.functionRow <= 0) return
                    {};
            const auto &normalizedPath = DocumentPathKey(document);
            TypeConsensus typeConsensus;
            bool foundCurrentLocal = false;
            std::set<std::string> currentFunctionDetails;
            for (const auto &function: symbols_) {
                if (function.sourceIndexed || (function.kind != "function" && function.kind != "method") ||
                    function.name != declaration.functionName || function.row != declaration.functionRow ||
                    function.path.empty() ||
                    function.pathKey != normalizedPath)
                    continue;
                currentFunctionDetails.insert(function.detail);
                for (const auto &local: function.locals) {
                    if (local.first != localName) continue;
                    foundCurrentLocal = true;
                    typeConsensus.Add(local.second);
                }
            }
            if (currentFunctionDetails.size() > 1) return {};
            if (foundCurrentLocal) return typeConsensus.ambiguous ? std::string{} : typeConsensus.type;

            const auto statement = DeclarationStatementText(sourceIndex.tokens, sourceIndex.sourceText, declaration);
            const auto header = ReflectedFunctionHeader(sourceIndex, declaration.functionName, declaration.functionRow);
            if (statement.empty() || header.empty()) return {};
            std::set<std::string> snapshotFunctionDetails;
            for (const auto &snapshot: reflectedFunctionSnapshots_) {
                const auto &function = snapshot.function;
                if ((function.kind != "function" && function.kind != "method") ||
                    function.name != declaration.functionName || function.row != declaration.functionRow ||
                    function.path.empty() ||
                    function.pathKey != normalizedPath)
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
                    if (local.first == localName) typeConsensus.Add(local.second);
            }
            if (snapshotFunctionDetails.size() > 1) return {};
            return typeConsensus.ambiguous ? std::string{} : typeConsensus.type;
        }

        std::vector<const Symbol *> SymbolCandidates(const std::string &query,
                                                     const bool substring = false) const {
            std::vector<const Symbol *> candidates;
            for (const auto index : symbolNameIndex_.Candidates(query, substring))
                if (index < symbols_.size()) candidates.push_back(&symbols_[index]);
            return candidates;
        }

        std::string ClassIdentity(const Symbol &symbol) const {
            if (!symbol.type.empty()) return symbol.type;
            return symbol.owner.empty() ? symbol.name : symbol.owner + "::" + symbol.name;
        }

        using SymbolDeclarationKey = std::tuple<std::string, int, int>;

        SymbolDeclarationKey DeclarationKey(const Symbol &symbol) const {
            return {symbol.pathKey, symbol.row, symbol.column};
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

        const ClassResolutionFacts &ClassResolutionForQuery(const std::string &query) const {
            if (const auto cached = classResolutionCache_.find(query); cached != classResolutionCache_.end())
                return cached->second;
            const bool qualified = query.find("::") != std::string::npos;
            const auto name = qualified ? query.substr(query.rfind("::") + 2) : query;
            ClassResolutionFacts facts;
            for (const auto *symbolPointer: SymbolCandidates(name)) {
                const auto &symbol = *symbolPointer;
                if (!IsClassType(symbol)) continue;
                const auto qualifiedName = symbol.owner.empty() ? symbol.name : symbol.owner + "::" + symbol.name;
                if (qualified ? (symbol.type != query && qualifiedName != query) : symbol.name != query) continue;
                facts.candidates.push_back(symbolPointer);
            }
            facts.ambiguous = ClassResolutionAmbiguous(facts.candidates, &facts.classBodies);
            return classResolutionCache_.emplace(query, std::move(facts)).first->second;
        }

        bool ClassResolutionAmbiguous(const std::vector<const Symbol *> &candidates,
                                     std::unordered_map<const Symbol *, bool> *classBodies = nullptr) const {
            if (candidates.empty()) return false;
            std::set<std::string> reflectedIdentities;
            std::set<SymbolDeclarationKey> sourceDeclarations;
            for (const auto *candidate: candidates) {
                if (!candidate->sourceIndexed) reflectedIdentities.insert(ClassIdentity(*candidate));
                if (!candidate->sourceIndexed || candidate->path.empty()) continue;
                const bool hasBody = HasClassBody(*candidate);
                if (classBodies) classBodies->emplace(candidate, hasBody);
                if (hasBody) sourceDeclarations.insert(DeclarationKey(*candidate));
            }
            if (reflectedIdentities.size() > 1 || sourceDeclarations.size() > 1) return true;
            return false;
        }

        bool ClassResolutionAmbiguous(const std::string &query) const {
            return ClassResolutionForQuery(query).ambiguous;
        }

        const Symbol *ResolveClassSymbol(const std::string &query, const std::string &currentPath) const {
            const auto &resolution = ClassResolutionForQuery(query);
            auto candidates = resolution.candidates;
            if (candidates.empty() || resolution.ambiguous) return nullptr;

            if (!currentPath.empty()) {
                const auto &normalizedPath = PathKey(currentPath);
                std::vector<const Symbol *> currentDocument;
                std::ranges::copy_if(candidates, std::back_inserter(currentDocument),
                                     [&](const Symbol *symbol) {
                                         return symbol->sourceIndexed &&
                                                symbol->pathKey == normalizedPath;
                                     });
                if (!currentDocument.empty()) candidates = std::move(currentDocument);
            }

            std::vector<const Symbol *> sourceDefinitions;
            std::ranges::copy_if(candidates, std::back_inserter(sourceDefinitions), [&](const Symbol *symbol) {
                const auto body = resolution.classBodies.find(symbol);
                return symbol->sourceIndexed && body != resolution.classBodies.end() && body->second;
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
            const auto key = std::pair{className, PathKey(currentPath)};
            if (const auto cached = classHierarchyCache_.find(key); cached != classHierarchyCache_.end())
                return cached->second;
            std::vector<std::string> hierarchy;
            std::set<std::string> visited;
            const Symbol *current = ResolveClassSymbol(className, currentPath);
            while (current) {
                const auto identity = ClassIdentity(*current);
                if (!visited.insert(Lower(identity)).second) break;
                hierarchy.push_back(identity);
                if (current->baseType.empty()) break;
                current = ResolveClassSymbol(current->baseType, currentPath);
            }
            return classHierarchyCache_.emplace(key, std::move(hierarchy)).first->second;
        }

        std::size_t ClassMemberDepth(const Symbol &symbol, const std::vector<std::string> &hierarchy) const {
            if (!IsClassMember(symbol)) return hierarchy.size();
            for (std::size_t depth = 0; depth < hierarchy.size(); ++depth)
                if (symbol.owner == hierarchy[depth]) return depth;
            return hierarchy.size();
        }

        bool IsSourceLocal(const Symbol &symbol) const {
            if (!symbol.sourceIndexed || symbol.row <= 0 || symbol.column <= 0) return false;
            const auto &symbolPath = symbol.pathKey;
            for (const auto &entry: documents_) {
                if (DocumentPathKey(entry.second) != symbolPath) continue;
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
                                 const std::size_t memberIndex, const std::vector<ReceiverDeclaration> &declarations,
                                 const std::vector<std::size_t> &matchingDelimiters = {}) const {
            if (memberIndex > tokens.size()) return {};
            const auto memberOffset = memberIndex < tokens.size() ? tokens[memberIndex].start : document.text.size();
            return ReceiverAtAtOffset(document, tokens, memberIndex, memberOffset, declarations, matchingDelimiters);
        }

        AccessContext ReceiverAtAtOffset(const Document &document, const std::vector<Token> &tokens,
                                         const std::size_t memberIndex, const std::size_t memberOffset,
                                         const std::vector<ReceiverDeclaration> &declarations,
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
                result.owner = EnclosingClassAt(SourceIndex(document), memberOffset);
                return result;
            }
            if (receiverStart + 1 == receiverEnd) {
                for (auto declaration = declarations.rbegin(); declaration != declarations.rend(); ++declaration) {
                    if (declaration->name != receiver || declaration->start >= memberOffset ||
                        declaration->scopeEnd <= memberOffset)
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
            const auto enclosingClass = EnclosingClassAt(SourceIndex(document), memberOffset);
            for (const auto &classOwner: ClassHierarchy(enclosingClass, document.path)) {
                std::vector<const Symbol *> fields;
                for (const auto *symbol: SymbolCandidates(receiver))
                    if (symbol->kind == "property" && IsClassMember(*symbol) && symbol->owner == classOwner &&
                        !symbol->type.empty() && !IsSourceLocal(*symbol))
                        fields.push_back(symbol);
                const auto &normalizedPath = DocumentPathKey(document);
                const bool hasCurrentDeclaration = std::ranges::any_of(fields, [&](const Symbol *symbol) {
                    return symbol->sourceIndexed &&
                        symbol->pathKey == normalizedPath;
                });
                std::set<std::string> fieldTypes;
                for (const auto *field: fields) {
                    if (hasCurrentDeclaration && (!field->sourceIndexed ||
                        field->pathKey != normalizedPath))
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

        std::optional<std::size_t> CallArgumentCount(const DocumentSourceIndex &sourceIndex,
                                                     const std::size_t tokenIndex) const {
            const auto open = tokenIndex + 1;
            if (open >= sourceIndex.tokens.size() || sourceIndex.tokens[open].text != "(") return std::nullopt;
            if (sourceIndex.matchingDelimiters.size() != sourceIndex.tokens.size()) return std::nullopt;
            const auto close = sourceIndex.matchingDelimiters[open];
            if (close <= open || close >= sourceIndex.tokens.size()) return std::nullopt;
            if (close == open + 1) return 0;
            std::size_t count = 1;
            bool hasArgument = false;
            for (std::size_t index = open + 1; index < close; ++index) {
                const auto &text = sourceIndex.tokens[index].text;
                if (text == "(" || text == "[" || text == "{") {
                    const auto nested = sourceIndex.matchingDelimiters[index];
                    if (nested > index && nested < close) {
                        index = nested;
                        hasArgument = true;
                        continue;
                    }
                }
                if (text == ",") {
                    ++count;
                    continue;
                }
                hasArgument = true;
            }
            return hasArgument ? count : 0;
        }

        std::vector<const AnalysisReferenceTarget *> CompilerTargetsAt(
            const Document &document, const DocumentSourceIndex &sourceIndex, const std::size_t tokenIndex) const {
            std::vector<const AnalysisReferenceTarget *> result;
            if (tokenIndex >= sourceIndex.tokens.size()) return result;
            const auto current = documentAnalysisCurrent_.find(DocumentPathKey(document));
            if (current != documentAnalysisCurrent_.end() && !current->second) return result;

            const auto &token = sourceIndex.tokens[tokenIndex];
            const auto position = PositionAt(sourceIndex, token.start);
            const auto column = static_cast<int>(token.start - sourceIndex.lineStarts[position.line] + 1);
            const auto found = compilerReferences_.find(DocumentPathKey(document));
            if (found == compilerReferences_.end()) return result;

            const AnalysisStatementReferences *innermost = nullptr;
            for (const auto &reference : found->second) {
                const bool startsBefore = reference.row < static_cast<int>(position.line + 1) ||
                    (reference.row == static_cast<int>(position.line + 1) && reference.column <= column);
                const bool endsAfter = reference.endRow > static_cast<int>(position.line + 1) ||
                    (reference.endRow == static_cast<int>(position.line + 1) && reference.endColumn > column);
                if (!startsBefore || !endsAfter) continue;
                const bool endsEarlier = innermost &&
                    std::tie(reference.endRow, reference.endColumn) <
                    std::tie(innermost->endRow, innermost->endColumn);
                const bool sameEndStartsLater = innermost &&
                    std::tie(reference.endRow, reference.endColumn) ==
                    std::tie(innermost->endRow, innermost->endColumn) &&
                    std::tie(reference.row, reference.column) > std::tie(innermost->row, innermost->column);
                if (!innermost || endsEarlier || sameEndStartsLater)
                    innermost = &reference;
            }
            if (!innermost) return result;

            const auto argumentCount = CallArgumentCount(sourceIndex, tokenIndex);
            for (const auto &target : innermost->targets) {
                if (target.name != token.text) continue;
                if (argumentCount && IsCallable(target.kind) &&
                    (*argumentCount < static_cast<std::size_t>(std::max(0, target.requiredParams)) ||
                     *argumentCount > static_cast<std::size_t>(std::max(0, target.paramCount))))
                    continue;
                result.push_back(&target);
            }
            return result;
        }

        std::vector<const Symbol *> CompilerTargetSymbols(const AnalysisReferenceTarget &target) const {
            const auto &targetPathKey = target.path.empty()
                                            ? std::string{}
                                            : target.pathKey.empty() ? PathKey(target.path) : target.pathKey;
            const auto matchesKind = [&](const Symbol &symbol) {
                if (target.kind == "variable")
                    return symbol.kind == "global" || symbol.kind == "variable";
                return symbol.kind == target.kind;
            };
            std::vector<const Symbol *> broadMatches;
            std::vector<const Symbol *> locationMatches;
            for (const auto &symbol : symbols_) {
                if (symbol.name != target.name || !matchesKind(symbol)) continue;
                if (!target.owner.empty() && !symbol.owner.empty() &&
                    Lower(symbol.owner) != Lower(target.owner) && !OwnerMatchesClass(symbol.owner, target.owner) &&
                    !OwnerMatchesClass(target.owner, symbol.owner))
                    continue;
                if (IsCallable(target.kind) &&
                    target.paramCount != static_cast<int>(symbol.parameters.size()))
                    continue;
                if (!target.detail.empty() && !symbol.detail.empty() && !symbol.sourceIndexed &&
                    target.path.empty() && Lower(target.detail) != Lower(symbol.detail))
                    continue;
                broadMatches.push_back(&symbol);
                if (target.path.empty() || target.row <= 0 || symbol.path.empty() || symbol.row <= 0) continue;
                if (targetPathKey == symbol.pathKey && target.row == symbol.row)
                    locationMatches.push_back(&symbol);
            }
            return locationMatches.empty() ? broadMatches : locationMatches;
        }

        std::optional<DeclarationLocation> FindDeclarationToken(const std::string &path, const std::string &name,
                                                                const int row, const int column) const {
            const auto sourceIndex = SourceIndexForPath(path);
            if (!sourceIndex || name.empty()) return std::nullopt;
            const auto line = static_cast<std::size_t>(std::max(0, row - 1));
            if (line >= sourceIndex->lineStarts.size()) return std::nullopt;
            const auto anchor = sourceIndex->lineStarts[line] +
                                static_cast<std::size_t>(std::max(0, column - 1));
            std::set<std::string> names{name, "get_" + name, "set_" + name};
            for (const auto &token : sourceIndex->tokens) {
                if (token.start < anchor || token.tokenClass != asTC_IDENTIFIER || !names.contains(token.text))
                    continue;
                const auto position = PositionAt(*sourceIndex, token.start);
                if (position.line > line + 12) break;
                return DeclarationLocation{path, token.start, token.end};
            }
            return std::nullopt;
        }

        static std::string TrimWhitespace(std::string value) {
            return angelscript_lsp::string_utils::Trim(value);
        }

        static std::string ExtractDocBlock(const std::string &comment) {
            const auto opening = comment.find("/**") != std::string::npos
                                    ? comment.find("/**")
                                    : comment.find("/*!");
            if (opening == std::string::npos) return {};
            const auto closing = comment.find("*/", opening + 3);
            if (closing == std::string::npos) return {};
            std::istringstream lines(comment.substr(opening + 3, closing - opening - 3));
            std::string line;
            std::string result;
            while (std::getline(lines, line)) {
                line = TrimWhitespace(std::move(line));
                if (!line.empty() && line.front() == '*') {
                    line.erase(line.begin());
                    line = TrimWhitespace(std::move(line));
                }
                if (!result.empty()) result += '\n';
                result += line;
            }
            return TrimWhitespace(std::move(result));
        }

        static std::string DocumentationBefore(const DocumentSourceIndex &sourceIndex,
                                               const std::size_t declarationOffset) {
            const auto &source = sourceIndex.sourceText;
            if (sourceIndex.lineStarts.empty()) return {};
            auto line = PositionAt(sourceIndex, declarationOffset).line;
            if (line == 0) return {};
            --line;
            std::vector<std::string> documentation;
            while (line < sourceIndex.lineStarts.size()) {
                const auto text = TrimWhitespace(angelscript_lsp::source_index::LineText(sourceIndex, line));
                if (text.empty()) break;
                if (text.rfind("///", 0) == 0 || text.rfind("//!", 0) == 0) {
                    documentation.push_back(TrimWhitespace(text.substr(3)));
                    if (line == 0) break;
                    --line;
                    continue;
                }

                std::size_t blockStart = line;
                bool foundDocBlock = text.rfind("/**", 0) == 0 || text.rfind("/*!", 0) == 0;
                if (!foundDocBlock && text.find("*/") != std::string::npos) {
                    while (blockStart > 0) {
                        --blockStart;
                        const auto candidate = TrimWhitespace(
                            angelscript_lsp::source_index::LineText(sourceIndex, blockStart));
                        if (candidate.rfind("/**", 0) == 0 || candidate.rfind("/*!", 0) == 0) {
                            foundDocBlock = true;
                            break;
                        }
                        if (candidate.empty() || candidate.front() != '*') break;
                    }
                }
                if (!foundDocBlock) break;

                const auto blockOffset = angelscript_lsp::source_index::LineStart(sourceIndex, blockStart);
                const auto blockEnd = angelscript_lsp::source_index::LineEnd(
                    sourceIndex, angelscript_lsp::source_index::LineStart(sourceIndex, line));
                const auto block = ExtractDocBlock(source.substr(blockOffset, blockEnd - blockOffset));
                if (!block.empty()) documentation.push_back(block);
                if (blockStart == 0) break;
                line = blockStart - 1;
            }

            std::ranges::reverse(documentation);
            std::string result;
            for (const auto &comment : documentation) {
                if (!result.empty()) result += '\n';
                result += comment;
            }
            return TrimWhitespace(std::move(result));
        }

        std::string SymbolDocumentation(const Symbol &symbol) const {
            if (!symbol.path.empty() && symbol.row > 0) {
                const auto declaration = FindDeclarationToken(symbol.path, symbol.name, symbol.row, symbol.column);
                if (declaration) {
                    const auto sourceIndex = SourceIndexForPath(declaration->path);
                    if (sourceIndex) {
                        const auto documentation = DocumentationBefore(*sourceIndex, declaration->start);
                        if (!documentation.empty()) return documentation;
                    }
                }
            }
            if (!symbol.nativeApi) return {};

            const auto &paths = NativeApiSourcePaths();
            const std::set<std::string> declarationNames{symbol.name, "get_" + symbol.name, "set_" + symbol.name};
            for (const auto &path : paths) {
                const auto sourceIndex = SourceIndexForPath(path);
                if (!sourceIndex) continue;
                const auto &tokens = sourceIndex->tokens;
                for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
                    if (tokens[index].tokenClass != asTC_IDENTIFIER || !declarationNames.contains(tokens[index].text) ||
                        tokens[index + 1].text != "(")
                        continue;
                    const auto open = index + 1;
                    if (open >= sourceIndex->matchingDelimiters.size()) continue;
                    const auto close = sourceIndex->matchingDelimiters[open];
                    if (close >= tokens.size()) continue;
                    auto after = close + 1;
                    while (after < tokens.size() &&
                           (tokens[after].text == "const" || tokens[after].text == "override" ||
                            tokens[after].text == "final" || tokens[after].text == "property"))
                        ++after;
                    if (after >= tokens.size() || (tokens[after].text != ";" && tokens[after].text != "{")) continue;
                    if (!symbol.owner.empty()) {
                        const auto declarationOwner = EnclosingClassAt(*sourceIndex, tokens[index].start);
                        if (!declarationOwner.empty() && !OwnerMatchesClass(symbol.owner, declarationOwner)) continue;
                    }
                    if (IsCallable(symbol.kind) && !symbol.parameters.empty()) {
                        std::size_t parameterCount = 0;
                        for (auto parameter = open + 1; parameter < close; ++parameter) {
                            if (tokens[parameter].text == "(" || tokens[parameter].text == "[" ||
                                tokens[parameter].text == "<") {
                                const auto nested = sourceIndex->matchingDelimiters[parameter];
                                if (nested < close) parameter = nested;
                            } else if (tokens[parameter].text == ",")
                                ++parameterCount;
                        }
                        if (open + 1 < close) ++parameterCount;
                        if (parameterCount != symbol.parameters.size()) continue;
                    }
                    return DocumentationBefore(*sourceIndex, tokens[index].start);
                }
            }
            return {};
        }

        const std::vector<std::string> &NativeApiSourcePaths() const {
            if (nativeApiSourcePathsCache_) return *nativeApiSourcePathsCache_;
            nativeApiSourcePathsCache_.emplace();
            const auto &directories = apiDirectories_.empty() ? defaultApiDirectories_ : apiDirectories_;
            for (const auto &configuredDirectory : directories) {
                fs::path directory(configuredDirectory);
                if (directory.is_relative()) directory = fs::path(root_) / directory;
                std::error_code error;
                if (fs::is_regular_file(directory, error)) {
                    const auto extension = directory.extension().string();
                    if (extension == ".predefined" || extension == ".asapi" || extension == ".asconfig" ||
                        extension == ".as" || extension == ".asc")
                        nativeApiSourcePathsCache_->push_back(directory.lexically_normal().string());
                    continue;
                }
                error.clear();
                if (!fs::is_directory(directory, error)) continue;
                fs::recursive_directory_iterator current(directory, fs::directory_options::skip_permission_denied,
                                                         error);
                const fs::recursive_directory_iterator end;
                while (current != end) {
                    if (error) {
                        error.clear();
                        current.increment(error);
                        continue;
                    }
                    if (current->is_regular_file(error)) {
                        const auto extension = current->path().extension().string();
                        if (extension == ".predefined" || extension == ".asapi" || extension == ".asconfig" ||
                            extension == ".as" || extension == ".asc")
                            nativeApiSourcePathsCache_->push_back(current->path().lexically_normal().string());
                    }
                    current.increment(error);
                }
            }
            std::ranges::sort(*nativeApiSourcePathsCache_);
            std::set<std::string> seenPaths;
            std::erase_if(*nativeApiSourcePathsCache_, [&](const std::string &path) {
                return !seenPaths.insert(PathKey(path)).second;
            });
            return *nativeApiSourcePathsCache_;
        }

        bool IsCompletionPositionMasked(const DocumentSourceIndex &sourceIndex,
                                        const std::size_t offset) const {
            const auto &source = sourceIndex.sourceText;
            std::size_t current = 0;
            while (current < source.size() && current <= offset) {
                if (std::isspace(static_cast<unsigned char>(source[current]))) {
                    ++current;
                    continue;
                }
                asUINT tokenLength = 0;
                const auto tokenClass = lexerEngine_.engine->ParseToken(source.data() + current,
                                                                        source.size() - current, &tokenLength);
                if (!tokenLength) return false;
                const auto end = std::min(current + static_cast<std::size_t>(tokenLength), source.size());
                const bool lineComment = tokenClass == asTC_COMMENT && current + 1 < source.size() &&
                                         source[current] == '/' && source[current + 1] == '/';
                if (tokenClass == asTC_COMMENT && offset >= current &&
                    (offset < end || (lineComment && offset == end)))
                    return true;
                if (tokenClass == asTC_VALUE && (source[current] == '\'' || source[current] == '"') &&
                    offset >= current && offset < end)
                    return true;
                if (current >= offset || end <= current) break;
                current = end;
            }
            return false;
        }

        static std::string EscapeSnippetPlaceholder(std::string value) {
            std::string escaped;
            escaped.reserve(value.size());
            for (const auto character : value) {
                if (character == '$' || character == '}' || character == '\\') escaped += '\\';
                escaped += character;
            }
            return escaped;
        }

        std::vector<std::string> CompletionParameterNames(const Symbol &symbol) const {
            std::vector<std::string> names;
            if (!symbol.parameters.empty()) {
                names.reserve(symbol.parameters.size());
                for (std::size_t index = 0; index < symbol.parameters.size(); ++index)
                    names.push_back(symbol.parameters[index].name.empty()
                                        ? "arg" + std::to_string(index + 1)
                                        : symbol.parameters[index].name);
                return names;
            }

            const auto tokens = Tokenize(*lexerEngine_.engine, symbol.detail);
            const auto open = std::ranges::find(tokens, std::string("("), &Token::text);
            if (open == tokens.end()) return names;
            const auto openIndex = static_cast<std::size_t>(open - tokens.begin());
            std::size_t segmentStart = openIndex + 1;
            int nesting = 1;
            int angleNesting = 0;
            const auto addSegment = [&](const std::size_t end) {
                if (end <= segmentStart) return;
                std::string name;
                for (auto index = end; index > segmentStart;) {
                    --index;
                    if (tokens[index].tokenClass != asTC_IDENTIFIER || tokens[index].text == "in" ||
                        tokens[index].text == "out" || tokens[index].text == "inout")
                        continue;
                    name = tokens[index].text;
                    break;
                }
                names.push_back(name.empty() ? "arg" + std::to_string(names.size() + 1) : name);
            };
            for (std::size_t index = segmentStart; index < tokens.size(); ++index) {
                if (tokens[index].text == "<") ++angleNesting;
                else if (tokens[index].text == ">" && angleNesting > 0) --angleNesting;
                else if (tokens[index].text == "(") ++nesting;
                else if (tokens[index].text == ")") {
                    if (--nesting == 0) {
                        addSegment(index);
                        break;
                    }
                } else if (tokens[index].text == "," && nesting == 1 && angleNesting == 0) {
                    addSegment(index);
                    segmentStart = index + 1;
                }
            }
            return names;
        }

        std::optional<DeclarationLocation> CompilerTargetDeclaration(
            const AnalysisReferenceTarget &target) const {
            std::vector<std::tuple<std::string, int, int>> anchors;
            std::set<std::tuple<std::string, int, int>> seen;
            if (!target.path.empty() && target.row > 0) {
                anchors.emplace_back(target.path, target.row, target.column);
                seen.emplace(target.pathKey.empty() ? PathKey(target.path) : target.pathKey,
                             target.row, target.column);
            }
            for (const auto *symbol : CompilerTargetSymbols(target)) {
                if (symbol->path.empty() || symbol->row <= 0) continue;
                if (!seen.emplace(symbol->pathKey, symbol->row, symbol->column).second) continue;
                anchors.emplace_back(symbol->path, symbol->row, symbol->column);
            }
            for (const auto &[path, row, column] : anchors)
                if (const auto declaration = FindDeclarationToken(path, target.name, row, column))
                    return declaration;
            return std::nullopt;
        }

        SymbolQuery QueryAt(const Document &document, const DocumentSourceIndex &sourceIndex,
                            const std::size_t tokenIndex, const std::size_t contextOffset,
                            const bool resolveCandidates = true,
                            const bool useIndexedDelimiters = true,
                            const bool useCompilerTargets = true) const {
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
            if (useCompilerTargets)
                query.compilerTargets = CompilerTargetsAt(document, sourceIndex, tokenIndex);
            query.ambiguousContext = query.access.qualified
                                         ? (!query.access.namespaceAccess &&
                                            ClassResolutionAmbiguous(query.access.owner))
                                         : (!query.enclosingClass.empty() &&
                                            ClassResolutionAmbiguous(query.enclosingClass));
            query.candidates = query.access.qualified
                                   ? QualifiedSymbols(query.token->text, query.access, document.path)
                                   : FindSymbols(query.token->text, document.path, query.enclosingClass, false);
            if (!query.compilerTargets.empty()) {
                std::vector<const Symbol *> compilerCandidates;
                for (const auto *target : query.compilerTargets)
                    for (const auto *symbol : CompilerTargetSymbols(*target))
                        if (std::ranges::find(compilerCandidates, symbol) == compilerCandidates.end())
                            compilerCandidates.push_back(symbol);
                if (!compilerCandidates.empty()) query.candidates = std::move(compilerCandidates);
            }
            query.allCandidatesCurrent = std::ranges::all_of(query.candidates, [&](const Symbol *candidate) {
                return SymbolIsCurrent(*candidate);
            });
            return query;
        }

        std::string InlayHints(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("range")) return "[]";
            const auto *document = FindDocument(params);
            if (!document || !IsDocumentAnalysisCurrent(*document)) return "[]";
            const auto range = ReadRange(params.get<jsonxx::Object>("range"));
            if (!range) return "[]";
            const auto rangeStart = range->first;
            const auto rangeEnd = range->second;

            const auto &sourceIndex = SourceIndex(*document);
            const auto &tokens = sourceIndex.tokens;
            const auto &declarations = sourceIndex.declarations;
            const auto &normalizedPath = DocumentPathKey(*document);
            analysis_json::JsonArrayBuilder result;
            for (const auto &declaration: declarations) {
                if (declaration.type != "auto" || declaration.functionName.empty() || declaration.functionRow <= 0)
                    continue;
                const auto position = PositionAt(sourceIndex, declaration.start + declaration.name.size());
                if (!PositionInHalfOpenRange(position, rangeStart, rangeEnd)) continue;

                const Symbol *function = nullptr;
                bool ambiguousFunction = false;
                for (const auto *symbol: SymbolCandidates(declaration.functionName)) {
                    if (symbol->sourceIndexed || (symbol->kind != "function" && symbol->kind != "method") ||
                        symbol->row != declaration.functionRow || symbol->path.empty() ||
                        symbol->pathKey != normalizedPath)
                        continue;
                    if (function) {
                        ambiguousFunction = true;
                        break;
                    }
                    function = symbol;
                }
                if (!function || ambiguousFunction) continue;

                TypeConsensus typeConsensus;
                for (const auto &local: function->locals) {
                    if (local.first != declaration.name) continue;
                    typeConsensus.Add(local.second);
                }
                if (typeConsensus.type.empty() || typeConsensus.ambiguous) continue;

                result.Raw(analysis_json::JsonObjectBuilder()
                    .Raw("position", PositionJson(position))
                    .String("label", ": " + typeConsensus.type)
                    .Number("kind", 1)
                    .Finish());
            }
            std::set<std::tuple<std::size_t, std::size_t, std::string> > emittedConversions;
            const auto conversions = conversionHintsByPath_.find(normalizedPath);
            if (conversions == conversionHintsByPath_.end()) return result.Finish();
            for (const auto &conversion: conversions->second) {
                if (conversion.offset >= document->text.size() || conversion.targetType.empty())
                    continue;
                const auto position = PositionAt(sourceIndex, conversion.offset);
                if (!PositionInHalfOpenRange(position, rangeStart, rangeEnd) ||
                    !emittedConversions.emplace(position.line, position.character, conversion.targetType).second)
                    continue;
                result.Raw(analysis_json::JsonObjectBuilder()
                    .Raw("position", PositionJson(position))
                    .String("label", "(" + conversion.targetType + ")")
                    .Number("kind", 1)
                    .Boolean("paddingRight", true)
                    .Finish());
            }
            return result.Finish();
        }

        std::vector<int> SemanticTokenData(const jsonxx::Object &params) const {
            const auto *document = FindDocument(params);
            if (!document) return {};

            const auto &sourceIndex = SourceIndex(*document);
            const auto documentPathKey = DocumentPathKey(*document);
            const auto requestedRange = params.has<jsonxx::Object>("range")
                                            ? ReadRange(params.get<jsonxx::Object>("range"))
                                            : std::nullopt;
            const auto toCandidates = [](const std::vector<const Symbol *> &symbols) {
                std::vector<angelscript_lsp::features::semantic_tokens::Candidate> candidates;
                candidates.reserve(symbols.size());
                for (const auto *symbol : symbols)
                    candidates.push_back({symbol, symbol->sourceIndexed, symbol->path, symbol->pathKey});
                return candidates;
            };
            angelscript_lsp::features::semantic_tokens::Resolver resolver;
            resolver.receiverAt = [this, document, &sourceIndex](const std::size_t tokenIndex) {
                const auto access = ReceiverAt(*document, sourceIndex.tokens, tokenIndex, sourceIndex.declarations,
                                               sourceIndex.matchingDelimiters);
                return angelscript_lsp::features::semantic_tokens::Access{
                    access.qualified, access.namespaceAccess, access.owner
                };
            };
            resolver.qualifiedSymbols = [this, toCandidates](
                const std::string &name, const angelscript_lsp::features::semantic_tokens::Access &access,
                const std::string &currentPath) {
                AccessContext context;
                context.qualified = access.qualified;
                context.namespaceAccess = access.namespaceAccess;
                context.owner = access.owner;
                return toCandidates(QualifiedSymbols(name, context, currentPath));
            };
            resolver.findSymbols = [this, toCandidates](const std::string &name,
                                                                  const std::string &currentPath,
                                                                  const std::string &enclosingClass) {
                return toCandidates(FindSymbols(name, currentPath, enclosingClass, false));
            };
            resolver.resolveClassSymbol = [this](const std::string &name, const std::string &currentPath) {
                const auto *symbol = ResolveClassSymbol(name, currentPath);
                return symbol ? angelscript_lsp::features::semantic_tokens::Candidate{
                                    symbol, symbol->sourceIndexed, symbol->path, symbol->pathKey
                                }
                              : angelscript_lsp::features::semantic_tokens::Candidate{};
            };
            resolver.enclosingClassAt = [this, &sourceIndex](const std::size_t offset) {
                return EnclosingClassAt(sourceIndex, offset);
            };
            resolver.isNamespace = [this](const std::string &name) { return symbolNamespaces_.contains(name); };
            return angelscript_lsp::features::semantic_tokens::Compute(
                sourceIndex, document->path, documentPathKey, requestedRange, resolver);
        }

        std::string SemanticTokens(const jsonxx::Object &params) const {
            return angelscript_lsp::features::semantic_tokens::RangeResponse(SemanticTokenData(params));
        }

        std::string SemanticTokensFull(const jsonxx::Object &params) const {
            return semanticTokenStore_.Full(SemanticTokenData(params));
        }

        std::string SemanticTokensDelta(const jsonxx::Object &params) const {
            return semanticTokenStore_.Delta(StringField(params, "previousResultId"), SemanticTokenData(params));
        }

        void HandleRequest(const std::string &id, const std::string &method, const jsonxx::Object &params) {
            using Handler = std::function<std::string(LspServer&, const jsonxx::Object&)>;
            static const std::unordered_map<std::string_view, Handler> handlers = {
                {"textDocument/completion", [](LspServer& server, const auto& request) { return server.Completion(request); }},
                {"completionItem/resolve", [](LspServer& server, const auto& request) { return server.CompletionResolve(request); }},
                {"textDocument/hover", [](LspServer& server, const auto& request) { return server.Hover(request); }},
                {"textDocument/definition", [](LspServer& server, const auto& request) { return server.Definition(request); }},
                {"textDocument/declaration", [](LspServer& server, const auto& request) { return server.Declaration(request); }},
                {"textDocument/typeDefinition", [](LspServer& server, const auto& request) { return server.TypeDefinition(request); }},
                {"textDocument/implementation", [](LspServer& server, const auto& request) { return server.Implementation(request); }},
                {"textDocument/references", [](LspServer& server, const auto& request) { return server.References(request); }},
                {"textDocument/prepareRename", [](LspServer& server, const auto& request) { return server.PrepareRename(request); }},
                {"textDocument/rename", [](LspServer& server, const auto& request) { return server.Rename(request); }},
                {"textDocument/documentHighlight", [](LspServer& server, const auto& request) { return server.DocumentHighlights(request); }},
                {"textDocument/signatureHelp", [](LspServer& server, const auto& request) { return server.SignatureHelp(request); }},
                {"textDocument/inlayHint", [](LspServer& server, const auto& request) { return server.InlayHints(request); }},
                {"textDocument/semanticTokens/full", [](LspServer& server, const auto& request) { return server.SemanticTokensFull(request); }},
                {"textDocument/semanticTokens/range", [](LspServer& server, const auto& request) { return server.SemanticTokens(request); }},
                {"textDocument/semanticTokens/full/delta", [](LspServer& server, const auto& request) { return server.SemanticTokensDelta(request); }},
                {"textDocument/documentSymbol", [](LspServer& server, const auto& request) { return server.DocumentSymbols(request); }},
                {"textDocument/foldingRange", [](LspServer& server, const auto& request) { return server.FoldingRanges(request); }},
                {"textDocument/selectionRange", [](LspServer& server, const auto& request) { return server.SelectionRanges(request); }},
                {"textDocument/formatting", [](LspServer& server, const auto& request) { return server.Formatting(request, false); }},
                {"textDocument/rangeFormatting", [](LspServer& server, const auto& request) { return server.Formatting(request, true); }},
                {"textDocument/codeAction", [](LspServer& server, const auto& request) { return server.CodeActions(request); }},
                {"textDocument/documentLink", [](LspServer& server, const auto& request) { return server.DocumentLinks(request); }},
                {"typeHierarchy/prepare", [](LspServer& server, const auto& request) { return server.TypeHierarchyPrepare(request); }},
                {"typeHierarchy/supertypes", [](LspServer& server, const auto& request) { return server.TypeHierarchyRelated(request, true); }},
                {"typeHierarchy/subtypes", [](LspServer& server, const auto& request) { return server.TypeHierarchyRelated(request, false); }},
                {"textDocument/prepareCallHierarchy", [](LspServer& server, const auto& request) { return server.CallHierarchyPrepare(request); }},
                {"callHierarchy/incomingCalls", [](LspServer& server, const auto& request) { return server.CallHierarchyRelated(request, true); }},
                {"callHierarchy/outgoingCalls", [](LspServer& server, const auto& request) { return server.CallHierarchyRelated(request, false); }},
                {"workspace/symbol", [](LspServer& server, const auto& request) { return server.WorkspaceSymbols(request); }}
            };
            const auto handler = handlers.find(method);
            if (handler == handlers.end()) {
                SendError(id, -32601, "Method not found: " + method);
                return;
            }
            SendResponse(id, handler->second(*this, params));
        }

        const Document *FindDocument(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("textDocument")) return nullptr;
            const auto uri = StringField(params.get<jsonxx::Object>("textDocument"), "uri");
            const auto found = documents_.find(uri);
            return found == documents_.end() ? nullptr : &found->second;
        }

        bool ReadDocumentPosition(const jsonxx::Object &params, const Document *&document, Position &position) const {
            if (!params.has<jsonxx::Object>("position")) return false;
            document = FindDocument(params);
            if (!document) return false;
            position = ReadPosition(params.get<jsonxx::Object>("position"));
            return true;
        }

        struct Word {
            std::string text;
            std::size_t start = 0;
            std::size_t end = 0;
        };

        struct RequestSymbolContext {
            const Document *document = nullptr;
            const DocumentSourceIndex *sourceIndex = nullptr;
            Position position;
            Word word;
            std::size_t tokenIndex = 0;
        };

        struct ResolvedOccurrence {
            ReferenceIdentity identity;
            bool declaration = false;
        };

        static bool IsIdentifierByte(const unsigned char character) {
            return IdentifierPart(character);
        }

        static Word WordAt(const DocumentSourceIndex &sourceIndex, const Position &position) {
            const auto &text = sourceIndex.sourceText;
            const auto offset = OffsetAt(sourceIndex, position);
            const auto startLine = position.line < sourceIndex.lineStarts.size()
                                       ? sourceIndex.lineStarts[position.line]
                                       : text.size();
                const auto endLine = angelscript_lsp::source_index::LineEnd(sourceIndex, startLine);
            std::size_t start = offset;
            std::size_t end = offset;
            while (start > startLine && IsIdentifierByte(static_cast<unsigned char>(text[start - 1]))) --start;
            while (end < endLine && IsIdentifierByte(static_cast<unsigned char>(text[end]))) ++end;
            return {text.substr(start, end - start), start, end};
        }

        bool ReadRequestSymbolContext(const jsonxx::Object &params, const bool identifierOnly,
                                      RequestSymbolContext &context) const {
            if (!ReadDocumentPosition(params, context.document, context.position)) return false;
            context.sourceIndex = &SourceIndex(*context.document);
            if (identifierOnly) {
                context.tokenIndex = IdentifierTokenAt(*context.sourceIndex,
                                                       OffsetAt(*context.sourceIndex, context.position));
                if (context.tokenIndex >= context.sourceIndex->tokens.size()) return false;
                const auto &token = context.sourceIndex->tokens[context.tokenIndex];
                context.word = {token.text, token.start, token.end};
                return true;
            }
            context.word = WordAt(*context.sourceIndex, context.position);
            context.tokenIndex = IdentifierTokenAt(*context.sourceIndex, context.word.start);
            return context.tokenIndex < context.sourceIndex->tokens.size();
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
            const auto &currentPathKey = PathKey(currentPath);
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
                const bool leftLocal = !currentPath.empty() &&
                    left->pathKey == currentPathKey;
                const bool rightLocal = !currentPath.empty() &&
                    right->pathKey == currentPathKey;
                if (leftLocal != rightLocal) return leftLocal;
                return left->row > right->row;
            });
            return matches;
        }

        std::string Completion(const jsonxx::Object &params) const {
            const Document *document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position))
                return analysis_json::JsonObjectBuilder().Boolean("isIncomplete", false).Raw("items", "[]").Finish();
            const auto &sourceIndex = SourceIndex(*document);
            const auto word = WordAt(sourceIndex, position);
            const auto offset = OffsetAt(sourceIndex, position);
            if (IsCompletionPositionMasked(sourceIndex, offset))
                return analysis_json::JsonObjectBuilder().Boolean("isIncomplete", false).Raw("items", "[]").Finish();
            const auto enclosingClass = EnclosingClassAt(sourceIndex, offset);
            const auto lineStart = position.line < sourceIndex.lineStarts.size()
                                       ? sourceIndex.lineStarts[position.line]
                                       : document->text.size();
            std::string linePrefix = document->text.substr(lineStart, offset - lineStart);
            const auto lineTokens = Tokenize(*lexerEngine_.engine, linePrefix);
            const auto &declarations = sourceIndex.declarations;
            const auto cursor = script_tokenizer::LowerBoundByStart(sourceIndex.tokens, word.start);
            AccessContext access;
            if (cursor != sourceIndex.tokens.end() && cursor->start == word.start && IsIdentifier(*cursor)) {
                access = QueryAt(*document, sourceIndex,
                                 static_cast<std::size_t>(cursor - sourceIndex.tokens.begin()), word.start,
                                 false, false).access;
            } else {
                access = ReceiverAtAtOffset(*document, sourceIndex.tokens,
                                            static_cast<std::size_t>(cursor - sourceIndex.tokens.begin()),
                                            word.start, declarations);
            }
            const bool hasReceiver = access.qualified;
            const bool namespaceAccess = access.namespaceAccess;
            const auto &receiver = access.owner;
            const auto &receiverType = access.owner;
            const auto receiverHierarchy = hasReceiver && !namespaceAccess && !receiverType.empty()
                                               ? ClassHierarchy(receiverType, document->path)
                                               : std::vector<std::string>{};
            const auto enclosingHierarchy = !hasReceiver && !enclosingClass.empty()
                                                ? ClassHierarchy(enclosingClass, document->path)
                                                : std::vector<std::string>{};
            const auto memberDepth = [&](const Symbol &symbol, const std::vector<std::string> &hierarchy) {
                for (std::size_t depth = 0; depth < hierarchy.size(); ++depth)
                    if (OwnerMatchesClass(symbol.owner, hierarchy[depth])) return depth;
                return hierarchy.size();
            };
            std::string expectedType;
            for (std::size_t index = 0; index < lineTokens.size(); ++index) {
                const auto nameIndex = DeclarationPrefixNameIndex(lineTokens, index);
                if (nameIndex == lineTokens.size() || lineTokens[nameIndex + 1].text != "=") continue;
                expectedType = DeclaredType(lineTokens, index, nameIndex, false);
            }
            struct Candidate {
                const Symbol *symbol = nullptr;
                std::string keyword;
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
                    } else {
                        if (receiverType.empty() || (symbol.kind != "method" && symbol.kind != "property")) continue;
                        if (receiverHierarchy.empty() ? !OwnerMatchesClass(symbol.owner, receiverType)
                                                      : memberDepth(symbol, receiverHierarchy) >=
                                                            receiverHierarchy.size())
                            continue;
                    }
                } else if (IsClassMember(symbol)) {
                    if (enclosingClass.empty()) continue;
                    if (enclosingHierarchy.empty() ? !OwnerMatchesClass(symbol.owner, enclosingClass)
                                                   : memberDepth(symbol, enclosingHierarchy) >=
                                                         enclosingHierarchy.size())
                        continue;
                }
                int rank = (match == 0 ? 0 : 100) + static_cast<int>(match) + static_cast<int>(symbol.name.size() / 4);
                if (!expectedType.empty() && !symbol.returnType.empty()) {
                    if (Lower(symbol.returnType) == Lower(expectedType)) rank -= 30;
                    else if ((Lower(symbol.returnType) == "int" || Lower(symbol.returnType) == "uint") &&
                             (Lower(expectedType) == "float" || Lower(expectedType) == "double"))
                        rank -= 10;
                }
                candidates.push_back({&symbol, {}, rank});
            }

            if (!hasReceiver) {
                static const std::vector<std::string> keywords{
                    "abstract", "and", "as", "auto", "this", "bool", "break", "case", "cast", "class", "const",
                    "continue", "default", "do", "double", "else", "enum", "false", "final", "float", "for",
                    "from", "funcdef", "if", "import", "in", "inout", "int", "interface", "is", "isa",
                    "mixin", "namespace", "not", "null", "or", "out", "override", "private", "protected",
                    "return", "shared", "super", "switch", "this", "true", "typedef", "uint", "void", "while",
                    "xor"
                };
                for (const auto &keyword : keywords) {
                    const auto match = keyword.find(prefix);
                    if (match == std::string::npos) continue;
                    const auto rank = (match == 0 ? 0 : 100) + static_cast<int>(match) - 10;
                    candidates.push_back({nullptr, keyword, rank});
                }
            }
            std::ranges::stable_sort(candidates, [](const Candidate &left, const Candidate &right) {
                if (left.rank != right.rank) return left.rank < right.rank;
                const auto &leftName = left.symbol ? left.symbol->name : left.keyword;
                const auto &rightName = right.symbol ? right.symbol->name : right.keyword;
                return leftName < rightName;
            });
            analysis_json::JsonArrayBuilder items;
            std::set<std::tuple<bool, std::string, std::string>> seen;
            std::size_t emitted = 0;
            bool incomplete = false;
            const auto start = PositionAt(sourceIndex, word.start);
            for (const auto &candidate: candidates) {
                const auto *symbol = candidate.symbol;
                const auto &label = symbol ? symbol->name : candidate.keyword;
                const auto detail = symbol ? symbol->detail : std::string("AngelScript keyword");
                const auto key = std::tuple{symbol == nullptr, label, detail};
                if (!seen.insert(key).second) continue;
                if (emitted >= static_cast<std::size_t>(maxCompletionItems_)) {
                    incomplete = true;
                    break;
                }
                std::ostringstream sortKey;
                sortKey << std::setw(5) << std::setfill('0') << std::max(0, candidate.rank + 1000);
                const auto sortText = sortKey.str();
                const auto kind = symbol ? LspCompletionKind(symbol->kind) : 14;
                std::string insertion = label;
                bool snippet = false;
                if (symbol && completionSnippetSupport_ && IsCallable(symbol->kind)) {
                    auto following = word.end;
                    while (following < sourceIndex.sourceText.size() &&
                           std::isspace(static_cast<unsigned char>(sourceIndex.sourceText[following])))
                        ++following;
                    if (following >= sourceIndex.sourceText.size() || sourceIndex.sourceText[following] != '(') {
                        insertion += '(';
                        const auto parameters = CompletionParameterNames(*symbol);
                        for (std::size_t index = 0; index < parameters.size(); ++index) {
                            if (index) insertion += ", ";
                            insertion += "${" + std::to_string(index + 1) + ":" +
                                         EscapeSnippetPlaceholder(parameters[index]) + "}";
                        }
                        insertion += ")$0";
                        snippet = true;
                    }
                }
                const auto textEdit = analysis_json::JsonObjectBuilder()
                    .Raw("range", RangeJson(start, position))
                    .String("newText", insertion)
                    .Finish();
                analysis_json::JsonObjectBuilder item;
                item.String("label", label)
                    .Number("kind", kind)
                    .String("detail", detail)
                    .String("sortText", sortText)
                    .Raw("textEdit", textEdit);
                if (snippet) item.Number("insertTextFormat", 2);
                if (symbol) {
                    item.Raw("data", analysis_json::JsonObjectBuilder()
                        .String("path", symbol->path)
                        .String("name", symbol->name)
                        .String("kind", symbol->kind)
                        .String("owner", symbol->owner)
                        .String("detail", symbol->detail)
                        .Number("row", symbol->row)
                        .Number("column", symbol->column)
                        .Finish());
                }
                items.Raw(item.Finish());
                ++emitted;
            }
            return analysis_json::JsonObjectBuilder()
                .Boolean("isIncomplete", incomplete)
                .Raw("items", items.Finish())
                .Finish();
        }

        std::string CompletionResolve(const jsonxx::Object &params) const {
            if (!params.has<jsonxx::Object>("data")) return params.json();
            const auto data = params.get<jsonxx::Object>("data");
            const auto path = StringField(data, "path");
            const auto name = StringField(data, "name");
            const auto kind = StringField(data, "kind");
            if (name.empty() || kind.empty()) return params.json();
            const auto owner = StringField(data, "owner");
            const auto detail = StringField(data, "detail");
            auto symbol = symbols_.end();
            if (!path.empty()) {
                const auto &pathKey = PathKey(path);
                symbol = std::ranges::find_if(symbols_, [&](const Symbol &candidate) {
                    return candidate.name == name && candidate.kind == kind && candidate.owner == owner &&
                           candidate.row == IntegerField(data, "row") &&
                           candidate.column == IntegerField(data, "column") &&
                           !candidate.path.empty() && candidate.pathKey == pathKey;
                });
            }
            if (symbol == symbols_.end()) {
                symbol = std::ranges::find_if(symbols_, [&](const Symbol &candidate) {
                    return candidate.nativeApi && candidate.name == name && candidate.kind == kind &&
                           candidate.owner == owner && (detail.empty() || candidate.detail == detail);
                });
            }
            if (symbol == symbols_.end()) return params.json();
            const auto documentation = SymbolDocumentation(*symbol);
            if (documentation.empty()) return params.json();
            jsonxx::Object resolved = params;
            const auto documentationObject = analysis_json::JsonObjectBuilder()
                .String("kind", completionMarkdownSupport_ ? "markdown" : "plaintext")
                .String("value", documentation)
                .Finish();
            jsonxx::Object parsedDocumentation;
            if (!parsedDocumentation.parse(documentationObject)) return params.json();
            resolved.import("documentation", jsonxx::Value(parsedDocumentation));
            return resolved.json();
        }

        std::string Formatting(const jsonxx::Object &params, const bool rangeOnly) const {
            const auto *found = FindDocument(params);
            if (!found) return "[]";
            return angelscript_lsp::features::text_document::Formatting(SourceIndex(*found), params, rangeOnly);
        }

        std::string CodeActions(const jsonxx::Object &params) const {
            const auto *found = FindDocument(params);
            if (!found) return "[]";
            const auto &pathKey = PathKey(found->path);
            const auto conversions = conversionHintsByPath_.find(pathKey);
            if (conversions == conversionHintsByPath_.end()) return "[]";
            return angelscript_lsp::features::text_document::CodeActions(
                SourceIndex(*found), found->uri, conversions->second, params);
        }

        std::string DocumentLinks(const jsonxx::Object &params) const {
            const auto *found = FindDocument(params);
            if (!found) return "[]";
            return angelscript_lsp::features::text_document::DocumentLinks(SourceIndex(*found), found->path);
        }

        std::string Hover(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "null";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            if (const auto *declaration = query.local) {
                auto type = ReflectedLocalType(document, sourceIndex, *declaration, declaration->name);
                if (type.empty()) type = declaration->displayType;
                while (!type.empty() && std::isspace(static_cast<unsigned char>(type.back()))) type.pop_back();
                if (type.empty()) type = declaration->name;
                const auto start = PositionAt(sourceIndex, word.start);
                const auto end = PositionAt(sourceIndex, word.end);
                const auto contents = hoverMarkdownSupport_
                                          ? "```angelscript\n" + type + " " + declaration->name + "\n```"
                                          : type + " " + declaration->name;
                return "{\"contents\":{\"kind\":" + JsonQuote(hoverMarkdownSupport_ ? "markdown" : "plaintext") +
                       ",\"value\":" + JsonQuote(contents) +
                       "},\"range\":" + RangeJson(start, end) + "}";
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
            const auto documentation = SymbolDocumentation(symbol);
            const auto contents = hoverMarkdownSupport_
                                      ? "```angelscript\n" + detail + "\n```" + owner +
                                            (documentation.empty() ? std::string{} : "\n\n" + documentation)
                                      : detail + (symbol.owner.empty() ? std::string{} :
                                                  "\n\n" + symbol.kind + " of " + symbol.owner) +
                                            (documentation.empty() ? std::string{} : "\n\n" + documentation);
            return "{\"contents\":{\"kind\":" + JsonQuote(hoverMarkdownSupport_ ? "markdown" : "plaintext") +
                   ",\"value\":" + JsonQuote(contents) +
                   "},\"range\":" + RangeJson(start, end) + "}";
        }

        std::string Definition(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            if (const auto *local = query.local) {
                const auto start = PositionAt(sourceIndex, local->start);
                const auto end = PositionAt(sourceIndex, local->start + local->name.size());
                return "[" + LocationJson(document.uri, start, end) + "]";
            }
            if (!query.compilerTargets.empty()) {
                analysis_json::JsonArrayBuilder definitions;
                bool hasDefinitions = false;
                std::set<std::tuple<std::string, std::size_t, std::size_t>> emitted;
                for (const auto *target : query.compilerTargets) {
                    const auto declaration = CompilerTargetDeclaration(*target);
                    if (!declaration || !emitted.emplace(PathKey(declaration->path), declaration->start,
                                                         declaration->end).second)
                        continue;
                    const auto declarationIndex = SourceIndexForPath(declaration->path);
                    if (!declarationIndex) continue;
                    const auto start = PositionAt(*declarationIndex, declaration->start);
                    const auto end = PositionAt(*declarationIndex, declaration->end);
                    definitions.Raw(LocationJson(UriForPath(declaration->path), start, end));
                    hasDefinitions = true;
                }
                if (hasDefinitions) return definitions.Finish();
            }
            for (const auto *symbol: query.candidates) {
                if (symbol->path.empty() || symbol->row <= 0) continue;
                const auto uri = UriForPath(symbol->path);
                const auto declaration = FindDeclarationToken(symbol->path, symbol->name, symbol->row,
                                                               symbol->column);
                if (declaration) {
                    const auto declarationIndex = SourceIndexForPath(declaration->path);
                    if (declarationIndex) {
                        const auto start = PositionAt(*declarationIndex, declaration->start);
                        const auto end = PositionAt(*declarationIndex, declaration->end);
                        return "[" + LocationJson(uri, start, end) + "]";
                    }
                }
                const auto [start, end] = CompilerLocationRange(*symbol);
                return "[" + LocationJson(uri, start, end) + "]";
            }
            return "[]";
        }

        std::string Declaration(const jsonxx::Object &params) const {
            return Definition(params);
        }

        std::optional<std::string> SymbolLocationJson(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.row <= 0) return std::nullopt;
            const auto declaration = FindDeclarationToken(symbol.path, symbol.name, symbol.row, symbol.column);
            if (!declaration) return std::nullopt;
            const auto sourceIndex = SourceIndexForPath(declaration->path);
            if (!sourceIndex) return std::nullopt;
            const auto start = PositionAt(*sourceIndex, declaration->start);
            const auto end = PositionAt(*sourceIndex, declaration->end);
            return LocationJson(UriForPath(declaration->path), start, end);
        }

        std::vector<const Symbol *> TypeSymbolsForName(std::string typeName) const {
            while (!typeName.empty() && (typeName.back() == '&' || typeName.back() == '@' ||
                                         std::isspace(static_cast<unsigned char>(typeName.back()))))
                typeName.pop_back();
            while (!typeName.empty() && std::isspace(static_cast<unsigned char>(typeName.front())))
                typeName.erase(typeName.begin());
            const auto array = typeName.find('<');
            if (array != std::string::npos && typeName.ends_with('>'))
                typeName = typeName.substr(array + 1, typeName.size() - array - 2);
            const auto qualifier = typeName.find_last_of(" :");
            const auto shortName = qualifier == std::string::npos ? typeName : typeName.substr(qualifier + 1);
            std::vector<const Symbol *> result;
            for (const auto *candidate : SymbolCandidates(shortName))
                if (IsClassType(*candidate) &&
                    (candidate->name == shortName || OwnerMatchesClass(candidate->name, typeName)))
                    result.push_back(candidate);
            return result;
        }

        std::string TypeDefinition(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            std::vector<const Symbol *> types;
            if (query.local) {
                auto localType = ReflectedLocalType(document, sourceIndex, *query.local, query.local->name);
                if (localType.empty()) localType = query.local->displayType;
                types = TypeSymbolsForName(std::move(localType));
            }
            for (const auto *symbol : query.candidates) {
                const auto &type = symbol->type.empty() ? symbol->returnType : symbol->type;
                auto found = TypeSymbolsForName(type);
                types.insert(types.end(), found.begin(), found.end());
                if (IsClassType(*symbol)) types.push_back(symbol);
            }
            std::set<SymbolDeclarationKey> emitted;
            analysis_json::JsonArrayBuilder result;
            for (const auto *type : types) {
                if (!emitted.insert(DeclarationKey(*type)).second) continue;
                const auto location = SymbolLocationJson(*type);
                if (!location) continue;
                result.Raw(*location);
            }
            return result.Finish();
        }

        std::string Implementation(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            std::set<std::string> owners;
            std::string methodName;
            std::size_t parameterCount = 0;
            bool interfaceType = false;
            for (const auto *symbol : query.candidates) {
                if (symbol->nativeApi) continue;
                if (symbol->kind == "interface") {
                    owners.insert(symbol->name);
                    interfaceType = true;
                } else if (symbol->kind == "method" && !symbol->owner.empty()) {
                    owners.insert(symbol->owner);
                    methodName = symbol->name;
                    parameterCount = symbol->parameters.size();
                }
            }
            if (owners.empty()) return "[]";
            std::set<SymbolDeclarationKey> emitted;
            analysis_json::JsonArrayBuilder result;
            for (const auto &candidate : symbols_) {
                const bool implementingType = IsClassType(candidate) &&
                    std::ranges::any_of(owners, [&](const std::string &owner) {
                        return OwnerMatchesClass(candidate.baseType, owner) ||
                               OwnerMatchesClass(owner, candidate.baseType);
                    });
                const bool implementingMethod = !methodName.empty() && candidate.kind == "method" &&
                    candidate.name == methodName && candidate.parameters.size() == parameterCount &&
                    std::ranges::any_of(owners, [&](const std::string &owner) {
                        return OwnerMatchesClass(candidate.owner, owner) && candidate.owner != owner;
                    });
                if (!implementingType && !implementingMethod) continue;
                if (interfaceType && !implementingType) continue;
                if (!emitted.insert(DeclarationKey(candidate)).second) continue;
                const auto location = SymbolLocationJson(candidate);
                if (!location) continue;
                result.Raw(*location);
            }
            return result.Finish();
        }

        std::string HierarchyItemJson(const Symbol &symbol, const std::string &uri,
                                      const Position &rangeStart, const Position &rangeEnd,
                                      const Position &selectionStart, const Position &selectionEnd,
                                      const std::optional<std::pair<int, int>> &declarationPosition = std::nullopt) const {
            analysis_json::JsonObjectBuilder data;
            data.String("path", symbol.path)
                .String("name", symbol.name)
                .String("kind", symbol.kind);
            if (declarationPosition)
                data.Number("row", declarationPosition->first)
                    .Number("column", declarationPosition->second);
            return analysis_json::JsonObjectBuilder()
                .String("name", symbol.name)
                .Number("kind", LspSymbolKind(symbol.kind))
                .String("detail", symbol.detail)
                .String("uri", uri)
                .Raw("range", RangeJson(rangeStart, rangeEnd))
                .Raw("selectionRange", RangeJson(selectionStart, selectionEnd))
                .Raw("data", data.Finish())
                .Finish();
        }

        std::optional<std::string> TypeHierarchyItemJson(const Symbol &symbol) const {
            if (!IsClassType(symbol) || symbol.path.empty() || symbol.row <= 0) return std::nullopt;
            const auto declaration = FindDeclarationToken(symbol.path, symbol.name, symbol.row, symbol.column);
            if (!declaration) return std::nullopt;
            const auto sourceIndex = SourceIndexForPath(declaration->path);
            if (!sourceIndex) return std::nullopt;
            const auto start = PositionAt(*sourceIndex, declaration->start);
            const auto end = PositionAt(*sourceIndex, declaration->end);
            return HierarchyItemJson(symbol, UriForPath(declaration->path), start, end, start, end);
        }

        std::string TypeHierarchyPrepare(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            analysis_json::JsonArrayBuilder result;
            std::set<SymbolDeclarationKey> emitted;
            for (const auto *symbol : query.candidates) {
                if (!emitted.insert(DeclarationKey(*symbol)).second) continue;
                const auto item = TypeHierarchyItemJson(*symbol);
                if (!item) continue;
                result.Raw(*item);
            }
            return result.Finish();
        }

        bool SymbolMatchesHierarchyData(const Symbol &symbol, const std::string &pathKey,
                                        const std::string &name, const std::string &kind,
                                        const std::optional<std::pair<int, int>> &location) const {
            return symbol.name == name && symbol.kind == kind &&
                   symbol.pathKey == pathKey &&
                   (!location || (symbol.row == location->first && symbol.column == location->second));
        }

        std::string TypeHierarchyRelated(const jsonxx::Object &params, const bool supertypes) const {
            if (!params.has<jsonxx::Object>("item")) return "[]";
            const auto item = params.get<jsonxx::Object>("item");
            if (!item.has<jsonxx::Object>("data")) return "[]";
            const auto data = item.get<jsonxx::Object>("data");
            const auto &pathKey = PathKey(StringField(data, "path"));
            const auto name = StringField(data, "name");
            const auto kind = StringField(data, "kind");
            const auto selected = std::ranges::find_if(symbols_, [&](const Symbol &symbol) {
                return SymbolMatchesHierarchyData(symbol, pathKey, name, kind, std::nullopt);
            });
            if (selected == symbols_.end()) return "[]";
            analysis_json::JsonArrayBuilder result;
            std::set<SymbolDeclarationKey> emitted;
            for (const auto &candidate : symbols_) {
                if (!IsClassType(candidate)) continue;
                const bool related = supertypes
                    ? (!selected->baseType.empty() &&
                       (OwnerMatchesClass(candidate.name, selected->baseType) ||
                        OwnerMatchesClass(selected->baseType, candidate.name)))
                    : (!candidate.baseType.empty() &&
                       (OwnerMatchesClass(candidate.baseType, selected->name) ||
                        OwnerMatchesClass(selected->name, candidate.baseType)));
                if (!related) continue;
                if (!emitted.insert(DeclarationKey(candidate)).second) continue;
                const auto hierarchyItem = TypeHierarchyItemJson(candidate);
                if (!hierarchyItem) continue;
                result.Raw(*hierarchyItem);
            }
            return result.Finish();
        }

        std::optional<std::string> CallHierarchyItemJson(const Symbol &symbol) const {
            if (symbol.kind != "function" && symbol.kind != "method") return std::nullopt;
            const auto declaration = FindDeclarationToken(symbol.path, symbol.name, symbol.row, symbol.column);
            if (!declaration) return std::nullopt;
            const auto sourceIndex = SourceIndexForPath(declaration->path);
            if (!sourceIndex) return std::nullopt;
            const auto *function = angelscript_lsp::source_structure::FindFunction(
                sourceIndex->structure, declaration->start, symbol.name);
            const auto rangeStart = function && function->hasRange
                                        ? function->range.start
                                        : declaration->start;
            const auto rangeEnd = function && function->hasRange
                                      ? function->range.end
                                      : declaration->end;
            const auto start = PositionAt(*sourceIndex, rangeStart);
            const auto end = PositionAt(*sourceIndex, rangeEnd);
            const auto selectionStart = PositionAt(*sourceIndex, declaration->start);
            const auto selectionEnd = PositionAt(*sourceIndex, declaration->end);
            return HierarchyItemJson(symbol, UriForPath(declaration->path), start, end,
                                     selectionStart, selectionEnd, std::pair{symbol.row, symbol.column});
        }

        const Symbol *CallHierarchySymbol(const jsonxx::Object &item) const {
            if (!item.has<jsonxx::Object>("data")) return nullptr;
            const auto data = item.get<jsonxx::Object>("data");
            const auto path = StringField(data, "path");
            const auto name = StringField(data, "name");
            const auto kind = StringField(data, "kind");
            const auto location = std::pair{IntegerField(data, "row"), IntegerField(data, "column")};
            const auto &pathKey = PathKey(path);
            const auto found = std::ranges::find_if(symbols_, [&](const Symbol &symbol) {
                return SymbolMatchesHierarchyData(symbol, pathKey, name, kind, location);
            });
            return found == symbols_.end() ? nullptr : &*found;
        }

        std::string CallHierarchyPrepare(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, false, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            std::vector<const Symbol *> candidates = query.candidates;
            for (const auto *target : query.compilerTargets) {
                const auto resolved = CompilerTargetSymbols(*target);
                candidates.insert(candidates.end(), resolved.begin(), resolved.end());
            }
            analysis_json::JsonArrayBuilder result;
            std::set<SymbolDeclarationKey> emitted;
            for (const auto *candidate : candidates) {
                if (!emitted.insert(DeclarationKey(*candidate)).second) continue;
                const auto item = CallHierarchyItemJson(*candidate);
                if (!item) continue;
                result.Raw(*item);
            }
            return result.Finish();
        }

        std::string CallHierarchyRelated(const jsonxx::Object &params, const bool incoming) const {
            if (!params.has<jsonxx::Object>("item")) return "[]";
            const auto item = params.get<jsonxx::Object>("item");
            const auto *selected = CallHierarchySymbol(item);
            if (!selected) return "[]";
            const auto selectedDeclaration = FindDeclarationToken(
                selected->path, selected->name, selected->row, selected->column);
            if (!selectedDeclaration) return "[]";

            struct CallGroup {
                std::string item;
                std::vector<std::string> ranges;
            };
            std::map<SymbolDeclarationKey, CallGroup> calls;
            const auto addCallSite = [&](const Symbol &symbol, const std::string &range) {
                const auto key = DeclarationKey(symbol);
                auto group = calls.find(key);
                if (group == calls.end()) {
                    const auto item = CallHierarchyItemJson(symbol);
                    if (!item) return;
                    group = calls.emplace(key, CallGroup{*item, {}}).first;
                }
                if (std::ranges::find(group->second.ranges, range) == group->second.ranges.end())
                    group->second.ranges.push_back(range);
            };
            const auto callRange = [&](const AnalysisStatementReferences &reference,
                                       const DocumentSourceIndex &sourceIndex) {
                const auto startLine = static_cast<std::size_t>(std::max(0, reference.row - 1));
                const auto endLine = static_cast<std::size_t>(std::max(0, reference.endRow - 1));
                if (startLine >= sourceIndex.lineStarts.size() || endLine >= sourceIndex.lineStarts.size())
                    return RangeJson(Position{}, Position{});
                const auto startOffset = std::min(sourceIndex.lineStarts[startLine] +
                    static_cast<std::size_t>(std::max(0, reference.column - 1)), sourceIndex.sourceText.size());
                const auto endOffset = std::min(sourceIndex.lineStarts[endLine] +
                    static_cast<std::size_t>(std::max(0, reference.endColumn - 1)), sourceIndex.sourceText.size());
                const auto start = PositionAt(sourceIndex, startOffset);
                const auto end = PositionAt(sourceIndex, std::max(startOffset, endOffset));
                return RangeJson(start, end);
            };

            const auto selectedIndex = SourceIndexForPath(selected->path);
            const auto selectedPathKey = PathKey(selected->path);
            const auto selectedDeclarationPathKey = PathKey(selectedDeclaration->path);
            const angelscript_lsp::source_structure::Node *selectedFunction = nullptr;
            if (!incoming && selectedIndex) {
                selectedFunction = angelscript_lsp::source_structure::FindFunction(
                    selectedIndex->structure, selectedDeclaration->start, selected->name);
            }

            for (const auto &entry : compilerReferences_) {
                const auto &references = entry.second;
                for (const auto &reference : references) {
                    const auto sourceIndex = SourceIndexForPath(reference.path);
                    if (!sourceIndex) continue;
                    const auto line = static_cast<std::size_t>(std::max(0, reference.row - 1));
                    if (line >= sourceIndex->lineStarts.size()) continue;
                    const auto referenceOffset = std::min(sourceIndex->lineStarts[line] +
                        static_cast<std::size_t>(std::max(0, reference.column - 1)),
                        sourceIndex->sourceText.size());
                    const auto *callerNode = angelscript_lsp::source_structure::FunctionAt(
                        sourceIndex->structure, referenceOffset);
                    if (!callerNode || !callerNode->hasName) continue;
                    const auto callerPosition = PositionAt(*sourceIndex, callerNode->nameStart);
                    const Symbol *caller = nullptr;
                    const auto referencePathKey = PathKey(reference.path);
                    for (const auto *candidate : SymbolCandidates(callerNode->name))
                        if (IsCallable(candidate->kind) &&
                            candidate->pathKey == referencePathKey &&
                            candidate->row == static_cast<int>(callerPosition.line + 1) &&
                            candidate->column == static_cast<int>(
                                callerNode->nameStart - sourceIndex->lineStarts[callerPosition.line] + 1)) {
                            caller = candidate;
                            break;
                        }
                    if (!caller) continue;
                    const auto siteRange = callRange(reference, *sourceIndex);
                    if (incoming) {
                        bool callsSelected = false;
                        for (const auto &target : reference.targets) {
                            const auto declaration = CompilerTargetDeclaration(target);
                            if (declaration && PathKey(declaration->path) == selectedDeclarationPathKey &&
                                declaration->start == selectedDeclaration->start) {
                                callsSelected = true;
                                break;
                            }
                        }
                        if (!callsSelected) continue;
                        addCallSite(*caller, siteRange);
                    } else {
                        if (referencePathKey != selectedPathKey ||
                            !selectedFunction || callerNode->nameStart != selectedFunction->nameStart)
                            continue;
                        for (const auto &target : reference.targets) {
                            for (const auto *candidate : CompilerTargetSymbols(target)) {
                                addCallSite(*candidate, siteRange);
                            }
                        }
                    }
                }
            }
            analysis_json::JsonArrayBuilder result;
            for (const auto &[key, group] : calls) {
                (void)key;
                analysis_json::JsonArrayBuilder ranges;
                for (const auto &range : group.ranges) ranges.Raw(range);
                result.Raw(analysis_json::JsonObjectBuilder()
                    .Raw(incoming ? "from" : "to", group.item)
                    .Raw("fromRanges", ranges.Finish())
                    .Finish());
            }
            return result.Finish();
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

        ReferenceIdentity SymbolIdentity(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.row <= 0 || symbol.column <= 0) return {};
            return {false, symbol.pathKey, symbol.row, symbol.column, 0, symbol.name};
        }

        bool IsNativeSymbolIdentity(const SymbolQuery &query, const ReferenceIdentity &identity) const {
            for (const auto *candidate : query.candidates)
                if (candidate->nativeApi && SymbolIdentity(*candidate) == identity) return true;
            for (const auto *target : query.compilerTargets) {
                if (!target->nativeApi) continue;
                for (const auto *candidate : CompilerTargetSymbols(*target))
                    if (candidate->nativeApi && SymbolIdentity(*candidate) == identity) return true;
            }
            return false;
        }

        bool IsRenameableIdentity(const SymbolQuery &query, const ReferenceIdentity &identity) const {
            return !identity.empty() && !IsNativeSymbolIdentity(query, identity);
        }

        bool SymbolIsCurrent(const Symbol &symbol) const {
            if (symbol.path.empty() || symbol.sourceIndexed) return true;
            const auto current = documentAnalysisCurrent_.find(symbol.pathKey);
            return current == documentAnalysisCurrent_.end() || current->second;
        }

        ReferenceIdentity SymbolDeclaredAt(const Document &document, const DocumentSourceIndex &sourceIndex,
                                           const Token &token) const {
            const auto position = PositionAt(sourceIndex, token.start);
            const auto column = token.start - sourceIndex.lineStarts[position.line] + 1;
            const auto &path = DocumentPathKey(document);
            std::set<ReferenceIdentity> identities;
            for (const auto *symbol: SymbolCandidates(token.text)) {
                if (!SymbolIsCurrent(*symbol) ||
                    symbol->pathKey != path ||
                    symbol->row != static_cast<int>(position.line + 1) ||
                    symbol->column != static_cast<int>(column))
                    continue;
                const auto identity = SymbolIdentity(*symbol);
                if (!identity.empty()) identities.insert(identity);
            }
            return identities.size() == 1 ? *identities.begin() : ReferenceIdentity{};
        }

        ResolvedOccurrence ResolveOccurrence(const Document &document, const DocumentSourceIndex &sourceIndex,
                                             const std::size_t tokenIndex,
                                             const bool useCompilerTargets = true,
                                             const SymbolQuery *precomputedQuery = nullptr) const {
            if (tokenIndex >= sourceIndex.tokens.size()) return {};
            const auto &token = sourceIndex.tokens[tokenIndex];
            if (token.tokenClass != asTC_IDENTIFIER) return {};

            const bool memberAccess = tokenIndex &&
                                      (sourceIndex.tokens[tokenIndex - 1].text == "." ||
                                       sourceIndex.tokens[tokenIndex - 1].text == "::");
            const auto query = precomputedQuery
                                   ? *precomputedQuery
                                   : QueryAt(document, sourceIndex, tokenIndex, token.start, true, true,
                                             useCompilerTargets);
            if (!query.allCandidatesCurrent) return {};
            if (!memberAccess) {
                if (const auto *local = query.local)
                    return {{true, DocumentPathKey(document), 0, 0, local->start, {}}, local->start == token.start};
            }

            if (useCompilerTargets && !query.compilerTargets.empty()) {
                ReferenceIdentity resolvedIdentity;
                bool resolvedAllTargets = true;
                bool isDeclaration = false;
                for (const auto *target : query.compilerTargets) {
                    const auto &targetPathKey = target->pathKey.empty() ? PathKey(target->path) : target->pathKey;
                    const CompilerTargetKey cacheKey{target->kind, target->name, target->owner, target->detail,
                                                     targetPathKey, target->row, target->column};
                    auto cachedIdentity = compilerTargetIdentityCache_.find(cacheKey);
                    if (cachedIdentity == compilerTargetIdentityCache_.end()) {
                        const auto declaration = CompilerTargetDeclaration(*target);
                        if (!declaration) {
                            resolvedAllTargets = false;
                            break;
                        }
                        const auto declarationIndex = SourceIndexForPath(declaration->path);
                        if (!declarationIndex) {
                            resolvedAllTargets = false;
                            break;
                        }
                        const auto declaredToken = script_tokenizer::LowerBoundByStart(
                            declarationIndex->tokens, declaration->start);
                        if (declaredToken == declarationIndex->tokens.end() || declaredToken->start != declaration->start) {
                            resolvedAllTargets = false;
                            break;
                        }
                        Document declarationDocument{UriForPath(declaration->path), declaration->path,
                                                     {}, 0, declarationIndex};
                        const auto declaredIndex = static_cast<std::size_t>(declaredToken - declarationIndex->tokens.begin());
                        const auto occurrence = ResolveOccurrence(declarationDocument, *declarationIndex,
                                                                  declaredIndex, false);
                        if (occurrence.identity.empty()) {
                            resolvedAllTargets = false;
                            break;
                        }
                        cachedIdentity = compilerTargetIdentityCache_.emplace(
                            cacheKey, CachedCompilerTargetIdentity{occurrence.identity, PathKey(declaration->path),
                                                                   declaration->start}).first;
                    }
                    const auto &cached = cachedIdentity->second;
                    if (resolvedIdentity.empty())
                        resolvedIdentity = cached.identity;
                    else if (resolvedIdentity != cached.identity) {
                        resolvedAllTargets = false;
                        break;
                    }
                    if (cached.declarationPath == DocumentPathKey(document) && cached.declarationStart == token.start)
                        isDeclaration = true;
                }
                if (resolvedAllTargets && !resolvedIdentity.empty())
                    return {resolvedIdentity, isDeclaration};
            }

            if (const auto declaration = SymbolDeclaredAt(document, sourceIndex, token); !declaration.empty())
                return {declaration, true};

            const auto& candidates = query.candidates;
            const auto sameDeclaration = [](const Symbol &left, const Symbol &right) {
                if (left.path.empty() || left.name != right.name || left.kind != right.kind ||
                    left.owner != right.owner || left.type != right.type ||
                    left.pathKey != right.pathKey)
                    return false;
                if (left.kind == "property") return true;
                if (left.returnType != right.returnType || left.accessorProperty != right.accessorProperty ||
                    left.propertyGetter != right.propertyGetter || left.parameters.size() != right.parameters.size())
                    return false;
                for (std::size_t index = 0; index < left.parameters.size(); ++index)
                    if (left.parameters[index].type != right.parameters[index].type ||
                        left.parameters[index].flags != right.parameters[index].flags)
                        return false;
                if (IsCallable(left.kind)) return left.detail == right.detail;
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
            std::set<ReferenceIdentity> identities;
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
                                                          const ReferenceIdentity &identity) const {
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
            const auto &normalizedPath = DocumentPathKey(document);
            for (const auto *symbol: SymbolCandidates(name)) {
                if (SymbolIdentity(*symbol) != identity || !SymbolIsCurrent(*symbol) || symbol->row <= 0 ||
                    symbol->column <= 0 || symbol->pathKey != normalizedPath)
                    continue;
                const auto offset = OffsetForSymbol(sourceIndex, *symbol);
                if (!includedOffsets.insert(offset).second) continue;
                const auto token = script_tokenizer::LowerBoundByStart(sourceIndex.tokens, offset);
                if (token == sourceIndex.tokens.end() || token->start != offset || token->text != name) continue;
                result.push_back({PositionAt(sourceIndex, token->start), PositionAt(sourceIndex, token->end), true});
            }
            return result;
        }

        struct ReferenceDocument {
            const Document *openDocument = nullptr;
            Document indexedDocument;
            std::string uri;

            const Document &View() const { return openDocument ? *openDocument : indexedDocument; }
        };

        std::vector<ReferenceDocument> ReferenceDocuments() const {
            std::vector<ReferenceDocument> result;
            result.reserve(documents_.size() + analyzedSourcePaths_.size());
            std::set<std::string> includedPaths;
            for (const auto &entry : documents_) {
                result.push_back({&entry.second, {}, entry.second.uri});
                includedPaths.insert(DocumentPathKey(entry.second));
            }
            for (const auto &[normalizedPath, path] : analyzedSourcePaths_) {
                if (!includedPaths.insert(normalizedPath).second) continue;
                const auto sourceIndex = SourceIndexForPath(path);
                if (!sourceIndex) continue;
                const auto uri = UriFromPath(path);
                result.push_back({nullptr, {uri, path, {}, 0, sourceIndex}, uri});
            }
            return result;
        }

        std::string References(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, true, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            if (word.text.empty()) return "[]";
            const auto identity = ResolveOccurrence(document, sourceIndex, request.tokenIndex);
            if (identity.identity.empty()) return "[]";
            bool includeDeclaration = true;
            if (params.has<jsonxx::Object>("context"))
                includeDeclaration = BooleanField(params.get<jsonxx::Object>("context"), "includeDeclaration", true);
            analysis_json::JsonArrayBuilder result;
            for (const auto &referenceDocument : ReferenceDocuments()) {
                for (const auto &range: IdentityReferences(referenceDocument.View(), word.text, identity.identity)) {
                    if (range.declaration && !includeDeclaration) continue;
                    result.Raw(LocationJson(referenceDocument.uri, range.start, range.end));
                }
            }
            return result.Finish();
        }

        std::string PrepareRename(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, true, request)) return "null";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            if (word.text.empty()) return "null";
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            const auto identity = ResolveOccurrence(document, sourceIndex, request.tokenIndex, true, &query).identity;
            if (!IsRenameableIdentity(query, identity)) return "null";
            const auto start = PositionAt(sourceIndex, word.start);
            const auto end = PositionAt(sourceIndex, word.end);
            return analysis_json::JsonObjectBuilder()
                .Raw("range", RangeJson(start, end))
                .String("placeholder", word.text)
                .Finish();
        }

        std::string Rename(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, true, request)) return "null";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            const auto newName = StringField(params, "newName");
            const auto newNameTokens = Tokenize(*lexerEngine_.engine, newName);
            if (newNameTokens.size() != 1 || newNameTokens.front().tokenClass != asTC_IDENTIFIER ||
                newNameTokens.front().start != 0 || newNameTokens.front().end != newName.size())
                return "null";
            if (word.text.empty()) return "null";
            const auto query = QueryAt(document, sourceIndex, request.tokenIndex, word.start);
            const auto identity = ResolveOccurrence(document, sourceIndex, request.tokenIndex, true, &query);
            if (!IsRenameableIdentity(query, identity.identity)) return "null";
            std::string changes = "{";
            bool firstUri = true;
            for (const auto &referenceDocument : ReferenceDocuments()) {
                const auto references = IdentityReferences(referenceDocument.View(), word.text, identity.identity);
                if (references.empty()) continue;
                if (!firstUri) changes += ',';
                firstUri = false;
                changes += JsonQuote(referenceDocument.uri) + ":[";
                bool firstEdit = true;
                for (const auto &range: references) {
                    AppendJsonArraySeparator(changes, firstEdit);
                    changes += "{\"range\":" + RangeJson(range.start, range.end) +
                               ",\"newText\":" + JsonQuote(newName) + "}";
                }
                changes += ']';
            }
            changes += '}';
            return "{\"changes\":" + changes + "}";
        }

        std::string DocumentHighlights(const jsonxx::Object &params) const {
            RequestSymbolContext request;
            if (!ReadRequestSymbolContext(params, true, request)) return "[]";
            const auto &document = *request.document;
            const auto &sourceIndex = *request.sourceIndex;
            const auto &word = request.word;
            if (word.text.empty()) return "[]";
            const auto identity = ResolveOccurrence(document, sourceIndex, request.tokenIndex);
            analysis_json::JsonArrayBuilder result;
            if (identity.identity.empty()) {
                for (const auto &range: WordReferences(document, word.text)) {
                    result.Raw(analysis_json::JsonObjectBuilder()
                        .Raw("range", RangeJson(range.first, range.second))
                        .Number("kind", 1)
                        .Finish());
                }
            } else {
                for (const auto &range: IdentityReferences(document, word.text, identity.identity)) {
                    result.Raw(analysis_json::JsonObjectBuilder()
                        .Raw("range", RangeJson(range.start, range.end))
                        .Number("kind", 1)
                        .Finish());
                }
            }
            return result.Finish();
        }

        std::string SignatureHelp(const jsonxx::Object& params) const {
            const Document* document = nullptr;
            Position position;
            if (!ReadDocumentPosition(params, document, position)) return "null";
            const auto& sourceIndex = SourceIndex(*document);
            const auto offset = OffsetAt(sourceIndex, position);
            const auto resolve = [&](const std::size_t tokenIndex, const std::size_t contextOffset) {
                std::vector<const AnalysisSymbol*> matches;
                for (const auto* symbol : QueryAt(*document, sourceIndex, tokenIndex, contextOffset).candidates)
                    matches.push_back(symbol);
                return matches;
            };
            return angelscript_lsp::features::signature_help::Compute(sourceIndex, offset,
                                                                         *lexerEngine_.engine, resolve);
        }

        std::string DocumentSymbols(const jsonxx::Object& params) const {
            const auto *document = FindDocument(params);
            if (!document) return "[]";
            std::vector<const AnalysisSymbol*> symbols;
            symbols.reserve(symbols_.size());
            for (const auto& symbol : symbols_) symbols.push_back(&symbol);
            return angelscript_lsp::features::text_document::DocumentSymbols(
                SourceIndex(*document), document->path, document->uri, symbols, hierarchicalDocumentSymbols_);
        }

        std::string FoldingRanges(const jsonxx::Object &params) const {
            const auto *found = FindDocument(params);
            if (!found) return "[]";
            return angelscript_lsp::features::text_document::FoldingRanges(SourceIndex(*found));
        }

        std::string SelectionRanges(const jsonxx::Object &params) const {
            const auto *found = FindDocument(params);
            if (!found) return "[]";
            return angelscript_lsp::features::text_document::SelectionRanges(SourceIndex(*found), params);
        }

        std::string WorkspaceSymbols(const jsonxx::Object &params) const {
            const auto query = Lower(StringField(params, "query"));
            analysis_json::JsonArrayBuilder result;
            std::set<std::tuple<std::string, std::string, int>> seen;
            for (const auto *symbolPointer: SymbolCandidates(query, true)) {
                const auto &symbol = *symbolPointer;
                if (symbol.path.empty() || symbol.row <= 0)
                    continue;
                const auto key = std::tuple{symbol.name, symbol.pathKey, symbol.row};
                if (!seen.insert(key).second) continue;
                const auto [start, end] = CompilerLocationRange(symbol);
                result.Raw(analysis_json::JsonObjectBuilder()
                    .String("name", symbol.name)
                    .Number("kind", LspSymbolKind(symbol.kind))
                    .String("containerName", symbol.owner)
                    .Raw("location", LocationJson(UriForPath(symbol.path), start, end))
                    .Finish());
            }
            return result.Finish();
        }
    };
}

int RunAngelScriptLsp(std::istream &input, std::ostream &output) {
    return LspServer(input, output).Run();
}