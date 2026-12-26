#include "signature_help.h"

#include "analysis_json.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <ranges>
#include <set>
#include <utility>

namespace angelscript_lsp::features::signature_help {
    namespace {
        using script_tokenizer::Token;
        using script_tokenizer::Tokenize;

        const std::string& DisplayLabel(const AnalysisSymbol& symbol) {
            return symbol.detail.empty() ? symbol.name : symbol.detail;
        }

        struct TokenizedSignature {
            std::vector<Token> tokens;
            std::optional<std::size_t> openingIndex;
        };

        TokenizedSignature TokenizeSignature(const asIScriptEngine& engine, const std::string& signature) {
            TokenizedSignature result;
            result.tokens = Tokenize(engine, signature);
            const auto open = std::ranges::find(result.tokens, std::string("("), &Token::text);
            if (open != result.tokens.end())
                result.openingIndex = static_cast<std::size_t>(open - result.tokens.begin());
            return result;
        }

        bool IsIdentifier(const Token& token) {
            return token.tokenClass == asTC_IDENTIFIER;
        }

        std::size_t QualifiedNameStart(const std::vector<Token>& tokens, std::size_t nameIndex) {
            while (nameIndex >= 2 && tokens[nameIndex - 1].text == "::" && IsIdentifier(tokens[nameIndex - 2]))
                nameIndex -= 2;
            return nameIndex;
        }

        std::size_t IdentifierTokenAt(const source_index::Index& index, const std::size_t offset) {
            const auto found = script_tokenizer::LowerBoundByStart(index.tokens, offset);
            return found != index.tokens.end() && found->start == offset && IsIdentifier(*found)
                       ? static_cast<std::size_t>(found - index.tokens.begin())
                       : index.tokens.size();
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
            const auto limit = result.closingIndex;
            result.closingIndex = script_tokenizer::FindMatchingDelimiter(tokens, openIndex, limit, "(", ")");
            result.closed = result.closingIndex < limit;
            auto argumentStart = openIndex + 1;
            script_tokenizer::TopLevelCommaOptions options;
            options.brackets = true;
            options.braces = true;
            options.angleBrackets = true;
            options.doubleAngleCloser = true;
            script_tokenizer::ForEachTopLevelComma(tokens, argumentStart, result.closingIndex, options,
                                                    [&](const std::size_t comma) {
                                                        result.ranges.emplace_back(argumentStart, comma);
                                                        ++result.separators;
                                                        argumentStart = comma + 1;
                                                    }, [&](const std::size_t index) {
                                                        return isTemplateOpen(tokens, index, result.closingIndex);
                                                    });
            if (argumentStart < result.closingIndex) result.ranges.emplace_back(argumentStart, result.closingIndex);
            return result;
        }

        std::string UnqualifiedDetail(const std::string& detail, const TokenizedSignature& signature) {
            const auto& signatureTokens = signature.tokens;
            if (!signature.openingIndex || *signature.openingIndex == 0) return detail;
            const auto functionIndex = *signature.openingIndex - 1;
            const auto ownerStart = QualifiedNameStart(signatureTokens, functionIndex);
            if (ownerStart == functionIndex) return detail;
            return detail.substr(0, signatureTokens[ownerStart].start) +
                   detail.substr(signatureTokens[functionIndex].start);
        }

        std::vector<std::string> ParameterLabels(const std::string& detail, const TokenizedSignature& signature,
                                                 const auto& isTemplateOpen) {
            std::vector<std::string> labels;
            const auto& signatureTokens = signature.tokens;
            if (!signature.openingIndex) return labels;
            const auto openIndex = *signature.openingIndex;
            const auto arguments = SplitArguments(signatureTokens, openIndex, signatureTokens.size(), isTemplateOpen);
            if (!arguments.closed) return labels;
            for (const auto& [start, end] : arguments.ranges) {
                if (start >= end) continue;
                auto label = detail.substr(signatureTokens[start].start,
                                           signatureTokens[end - 1].end - signatureTokens[start].start);
                while (!label.empty() && std::isspace(static_cast<unsigned char>(label.front()))) label.erase(label.begin());
                while (!label.empty() && std::isspace(static_cast<unsigned char>(label.back()))) label.pop_back();
                if (!label.empty()) labels.push_back(std::move(label));
            }
            return labels;
        }
    }

    std::string Compute(const source_index::Index& sourceIndex, const std::size_t offset,
                        const asIScriptEngine& lexerEngine, const Resolver& resolve) {
        const auto& tokens = sourceIndex.tokens;
        const auto cursor = script_tokenizer::LowerBoundByStart(tokens, offset);
        const auto cursorIndex = static_cast<std::size_t>(cursor - tokens.begin());
        const auto& matchingDelimiters = sourceIndex.matchingDelimiters;
        std::vector<std::pair<std::size_t, std::size_t>> callCandidates;
        std::size_t providerActiveArgument = 0;
        const auto* providerCall = source_structure::FindCallAt(sourceIndex.structure, offset,
                                                                 &providerActiveArgument);
        if (providerCall) {
            const auto nameIndex = IdentifierTokenAt(sourceIndex, providerCall->nameStart);
            if (nameIndex + 1 < tokens.size() && tokens[nameIndex + 1].text == "(")
                callCandidates.emplace_back(nameIndex + 1, cursorIndex);
        }
        if (callCandidates.empty()) {
            std::vector<std::size_t> openParentheses;
            std::vector<std::pair<std::size_t, std::size_t>> completedParentheses;
            for (std::size_t index = 0; index < cursorIndex; ++index) {
                const auto matching = matchingDelimiters.size() == tokens.size()
                                          ? matchingDelimiters[index]
                                          : tokens.size();
                if (tokens[index].text == "(") {
                    if (matching == tokens.size() || matching >= cursorIndex) openParentheses.push_back(index);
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
            const auto cursorLine = source_index::PositionAt(sourceIndex, offset).line;
            for (auto call = completedParentheses.rbegin(); call != completedParentheses.rend(); ++call) {
                if (source_index::PositionAt(sourceIndex, tokens[call->first].start).line != cursorLine) continue;
                const bool onlyStatementEnd = std::all_of(tokens.begin() + call->second + 1,
                                                          tokens.begin() + cursorIndex, [](const Token& token) {
                                                              return token.text == ";" || token.text == "}";
                                                          });
                if (onlyStatementEnd) callCandidates.push_back(*call);
            }
        }

        const auto templateClose = [](const std::vector<Token>& sourceTokens, const std::size_t start,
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
        const auto isTemplateOpen = [&](const std::vector<Token>& sourceTokens, const std::size_t index,
                                        const std::size_t end) {
            if (index == 0 || sourceTokens[index].text != "<" ||
                (!IsIdentifier(sourceTokens[index - 1]) && sourceTokens[index - 1].text != ">" &&
                 sourceTokens[index - 1].text != ">>"))
                return false;
            const auto close = templateClose(sourceTokens, index, end);
            if (close == end || close + 1 >= end) return close != end;
            const auto& following = sourceTokens[close + 1];
            return following.text == "(" || following.text == "@" || following.text == "&" ||
                   following.text == "::" || following.text == "." || following.text == "[" || IsIdentifier(following);
        };

        for (const auto& call : callCandidates) {
            const auto open = call.first;
            const auto argumentEnd = call.second;
            if (open == 0 || !IsIdentifier(tokens[open - 1])) continue;
            const auto calleeIndex = open - 1;
            const auto nameStart = QualifiedNameStart(tokens, calleeIndex);
            const auto matches = resolve(calleeIndex, tokens[nameStart].start);
            struct Callable {
                const AnalysisSymbol* symbol = nullptr;
                std::optional<TokenizedSignature> fallbackSignature;
            };
            std::vector<Callable> callables;
            std::set<std::string> seen;
            for (const auto* match : matches) {
                if (!match) continue;
                if (!angelscript_lsp::analysis_symbol::IsCallableKind(match->kind)) continue;
                auto signature = TokenizeSignature(lexerEngine, DisplayLabel(*match));
                if (!seen.insert(UnqualifiedDetail(DisplayLabel(*match), signature)).second) continue;
                Callable callable;
                callable.symbol = match;
                if (match->parameters.empty())
                    callable.fallbackSignature = std::move(signature);
                callables.push_back(std::move(callable));
            }
            if (callables.empty()) continue;

            std::size_t activeParameter = providerCall && providerCall->nameStart == tokens[calleeIndex].start
                                              ? providerActiveArgument
                                              : 0;
            const bool hasProviderArgument = providerCall && providerCall->nameStart == tokens[calleeIndex].start;
            if (!hasProviderArgument)
                activeParameter += SplitArguments(tokens, open, argumentEnd, isTemplateOpen).separators;

            analysis_json::JsonArrayBuilder signatures;
            for (const auto& callableEntry : callables) {
                const auto* callable = callableEntry.symbol;
                const auto& displayLabel = DisplayLabel(*callable);
                analysis_json::JsonArrayBuilder parameters;
                std::vector<std::string> labels;
                if (!callable->parameters.empty()) {
                    labels.reserve(callable->parameters.size());
                    for (const auto& parameter : callable->parameters) {
                        std::string label = parameter.type;
                        if ((parameter.flags & asTM_CONST) && label.rfind("const ", 0) != 0) label = "const " + label;
                        switch (parameter.flags & (asTM_INREF | asTM_OUTREF)) {
                            case asTM_INREF: label += " &in"; break;
                            case asTM_OUTREF: label += " &out"; break;
                            case asTM_INOUTREF: label += " &inout"; break;
                            default: break;
                        }
                        if (!parameter.name.empty()) label += (label.empty() ? "" : " ") + parameter.name;
                        if (!parameter.defaultArgument.empty()) label += " = " + parameter.defaultArgument;
                        labels.push_back(std::move(label));
                    }
                } else labels = ParameterLabels(displayLabel, *callableEntry.fallbackSignature, isTemplateOpen);
                for (const auto& label : labels)
                    parameters.Raw(analysis_json::JsonObjectBuilder().String("label", label).Finish());
                signatures.Raw(analysis_json::JsonObjectBuilder()
                    .String("label", displayLabel)
                    .String("documentation", displayLabel)
                    .Raw("parameters", parameters.Finish())
                    .Finish());
            }
            return analysis_json::JsonObjectBuilder()
                .Raw("signatures", signatures.Finish())
                .Number("activeSignature", 0)
                .Number("activeParameter", activeParameter)
                .Finish();
        }
        return "null";
    }
}
