#include "semantic_tokens.h"

#include "analysis_json.h"
#include "compiler/source_structure.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <map>
#include <ranges>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace angelscript_lsp::features::semantic_tokens {
    namespace {
        bool PositionInHalfOpenRange(const source_index::Position& position,
                                     const source_index::Position& start,
                                     const source_index::Position& end) {
            return std::tie(position.line, position.character) >= std::tie(start.line, start.character) &&
                   std::tie(position.line, position.character) < std::tie(end.line, end.character);
        }

        bool IsCallable(const std::string& kind) {
            return kind == "function" || kind == "method";
        }

        std::string DataJson(const std::vector<int>& data) {
            analysis_json::JsonArrayBuilder result;
            for (const auto value : data) result.Number(value);
            return result.Finish();
        }

        std::string ResponseJson(const std::vector<int>& data, const std::string& id) {
            return analysis_json::JsonObjectBuilder()
                .Raw("data", DataJson(data))
                .String("resultId", id)
                .Finish();
        }
    }

    std::vector<int> Compute(const source_index::Index& sourceIndex, const std::string& documentPath,
                             const std::string& documentPathKey,
                             const std::optional<std::pair<source_index::Position, source_index::Position>>& range,
                             const Resolver& resolver) {
        static const std::set<std::string> contextualKeywords = {
            "private", "protected", "shared", "external", "final", "abstract", "override", "explicit",
            "property", "in", "out", "inout", "get", "set", "namespace", "using", "mixin"
        };
        const auto& tokens = sourceIndex.tokens;
        struct SemanticToken {
            std::size_t line;
            std::size_t character;
            std::size_t length;
            int type;
            int modifiers;
        };
        std::vector<SemanticToken> result;
        std::map<std::size_t, const source_structure::Node*> syntaxDeclarations;
        std::unordered_map<std::string, std::vector<const source_structure::Node*>> localDeclarationsByName;
        std::unordered_set<std::size_t> parameterNameStarts;
        for (const auto* function : source_structure::NodesOfKind(
                 sourceIndex.structure, source_structure::NodeKind::Function))
            if (function->hasName) syntaxDeclarations.emplace(function->nameStart, function);
        for (const auto* variable : source_structure::LocalDeclarations(sourceIndex.structure))
            if (variable->hasName) {
                syntaxDeclarations.emplace(variable->nameStart, variable);
                if (variable->hasScopeRange) {
                    localDeclarationsByName[variable->name].push_back(variable);
                    if (source_structure::IsParameter(sourceIndex.structure, *variable))
                        parameterNameStarts.insert(variable->nameStart);
                }
            }
        for (const auto* variable : source_structure::VariableDeclarations(sourceIndex.structure))
            if (variable->hasName) syntaxDeclarations.emplace(variable->nameStart, variable);
        std::set<std::size_t> syntaxCalls;
        for (const auto* call : source_structure::NodesOfKind(
                 sourceIndex.structure, source_structure::NodeKind::Call))
            if (call->hasName) syntaxCalls.insert(call->nameStart);
        const auto tokenTypeForKind = [](const std::string& kind) {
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
        const auto visibleLocalAt = [&](const script_tokenizer::Token& token) {
            const source_structure::Node* visibleLocal = nullptr;
            const auto locals = localDeclarationsByName.find(token.text);
            if (locals != localDeclarationsByName.end())
                for (const auto* local : locals->second) {
                    if (local->nameStart >= token.start || token.start < local->scopeRange.start ||
                        token.start >= local->scopeRange.end)
                        continue;
                    if (!visibleLocal || local->nameStart > visibleLocal->nameStart) visibleLocal = local;
                }
            return visibleLocal;
        };
        bool namespaceDeclaration = false;
        for (std::size_t tokenIndex = 0; tokenIndex < tokens.size(); ++tokenIndex) {
            const auto& token = tokens[tokenIndex];
            if (token.text == ";" || token.text == "{" || token.text == "}") namespaceDeclaration = false;
            const bool keyword = token.tokenClass == asTC_KEYWORD || contextualKeywords.contains(token.text);
            if (!keyword && token.tokenClass != asTC_IDENTIFIER) continue;
            const auto position = source_index::PositionAt(sourceIndex, token.start);
            if (range && !PositionInHalfOpenRange(position, range->first, range->second)) continue;
            int type = -1;
            Candidate selected;
            if (keyword) {
                type = 0;
                if (token.text == "namespace") namespaceDeclaration = true;
            } else if (namespaceDeclaration) {
                type = 16;
                if (const auto* visibleLocal = visibleLocalAt(token))
                    type = parameterNameStarts.contains(visibleLocal->nameStart) ? 14 : 3;
            } else {
                const auto previous = tokenIndex > 0 ? tokens[tokenIndex - 1].text : std::string{};
                const auto next = tokenIndex + 1 < tokens.size() ? tokens[tokenIndex + 1].text : std::string{};
                const auto access = resolver.receiverAt(tokenIndex);
                const auto syntaxDeclaration = syntaxDeclarations.find(token.start);
                if (!access.qualified) {
                    if (const auto* visibleLocal = visibleLocalAt(token))
                        type = parameterNameStarts.contains(visibleLocal->nameStart) ? 14 : 3;
                    else if (syntaxDeclaration != syntaxDeclarations.end() &&
                             syntaxDeclaration->second->kind == source_structure::NodeKind::Variable &&
                             !syntaxDeclaration->second->ownerFunction.empty())
                        type = parameterNameStarts.contains(syntaxDeclaration->second->nameStart) ? 14 : 3;
                }
                const auto qualifiedName = access.namespaceAccess && !access.owner.empty()
                                               ? access.owner + "::" + token.text
                                               : token.text;
                if (type < 0 && next == "::" && resolver.isNamespace(qualifiedName))
                    type = 16;
                else if (type < 0 && access.qualified) {
                    const auto matches = resolver.qualifiedSymbols(token.text, access, documentPath);
                    if (!matches.empty()) selected = matches.front();
                    if (selected.symbol) type = tokenTypeForKind(selected.symbol->kind);
                } else if (type < 0) {
                    if (previous == "class" || previous == "interface" || previous == "struct" ||
                        previous == "enum" || previous == "funcdef")
                        type = tokenTypeForKind(previous);
                    auto matches = resolver.findSymbols(token.text, documentPath,
                                                        resolver.enclosingClassAt(token.start));
                    const auto tokenPosition = source_index::PositionAt(sourceIndex, token.start);
                    const auto lineStart = sourceIndex.lineStarts[tokenPosition.line];
                    const auto exactDeclaration = std::ranges::find_if(matches, [&](const Candidate& candidate) {
                        return candidate.symbol && candidate.sourceIndexed &&
                               (candidate.path.empty() || candidate.pathKey == documentPathKey) &&
                               candidate.symbol->row == static_cast<int>(tokenPosition.line + 1) &&
                               candidate.symbol->column == static_cast<int>(token.start - lineStart + 1);
                    });
                    if (type < 0 && exactDeclaration != matches.end()) selected = *exactDeclaration;
                    if (type < 0) selected = resolver.resolveClassSymbol(token.text, documentPath);
                    if (type < 0 && !selected.symbol) {
                        const auto reflectedType = std::ranges::find_if(matches, [](const Candidate& candidate) {
                            return candidate.symbol && (candidate.symbol->kind == "class" ||
                                                        candidate.symbol->kind == "interface" ||
                                                        candidate.symbol->kind == "struct" ||
                                                        candidate.symbol->kind == "enum" ||
                                                        candidate.symbol->kind == "typedef" ||
                                                        candidate.symbol->kind == "funcdef");
                        });
                        if (reflectedType != matches.end()) selected = *reflectedType;
                    }
                    if (type < 0 && !selected.symbol && next == "(") {
                        const auto function = std::ranges::find_if(matches, [](const Candidate& candidate) {
                            return candidate.symbol && IsCallable(candidate.symbol->kind);
                        });
                        if (function != matches.end()) selected = *function;
                    }
                    if (type < 0 && !selected.symbol && !matches.empty()) selected = matches.front();
                    if (syntaxDeclaration != syntaxDeclarations.end()) {
                        const auto* node = syntaxDeclaration->second;
                        if (node->kind == source_structure::NodeKind::Function)
                            type = selected.symbol && selected.symbol->kind == "method" ? 15 : 2;
                        else if (node->kind == source_structure::NodeKind::Variable &&
                                 !node->ownerFunction.empty()) {
                            type = parameterNameStarts.contains(node->nameStart) ? 14 : 3;
                            selected = {};
                        } else if (node->kind == source_structure::NodeKind::Variable && type < 0)
                            type = 3;
                    }
                    if (type < 0 && selected.symbol) type = tokenTypeForKind(selected.symbol->kind);
                    if (type < 0 && syntaxCalls.contains(token.start)) type = 2;
                    if (type < 0 && next == "(" && token.text != "if" && token.text != "for" &&
                        token.text != "while" && token.text != "switch" && token.text != "catch")
                        type = 2;
                }
            }
            if (type < 0) continue;
            result.push_back({
                position.line, position.character,
                source_index::CharacterLength(token.text, sourceIndex.utf8Positions), type,
                selected.symbol && selected.symbol->nativeApi && selected.symbol->kind != "namespace" ? 1 : 0
            });
        }

        std::ranges::sort(result, [](const SemanticToken& left, const SemanticToken& right) {
            return std::tie(left.line, left.character) < std::tie(right.line, right.character);
        });
        std::vector<int> encoded;
        encoded.reserve(result.size() * 5);
        std::size_t previousLine = 0;
        std::size_t previousCharacter = 0;
        for (const auto& token : result) {
            const auto lineDelta = token.line - previousLine;
            const auto characterDelta = lineDelta == 0 ? token.character - previousCharacter : token.character;
            encoded.push_back(static_cast<int>(lineDelta));
            encoded.push_back(static_cast<int>(characterDelta));
            encoded.push_back(static_cast<int>(token.length));
            encoded.push_back(token.type);
            encoded.push_back(token.modifiers);
            previousLine = token.line;
            previousCharacter = token.character;
        }
        return encoded;
    }

    std::string SnapshotStore::Store(const std::vector<int>& data) const {
        const auto id = "st-" + std::to_string(++resultId_);
        snapshots_[id] = data;
        snapshotOrder_.push_back(id);
        while (snapshotOrder_.size() > 32) {
            snapshots_.erase(snapshotOrder_.front());
            snapshotOrder_.pop_front();
        }
        return id;
    }

    std::string SnapshotStore::Full(const std::vector<int>& data) const {
        return ResponseJson(data, Store(data));
    }

    std::string SnapshotStore::Delta(const std::string& previousId, const std::vector<int>& newData) const {
        const auto previousSnapshot = snapshots_.find(previousId);
        const bool hasPrevious = previousSnapshot != snapshots_.end();
        const std::vector<int> oldSnapshot = hasPrevious ? previousSnapshot->second : std::vector<int>{};
        const auto currentId = Store(newData);
        if (!hasPrevious) return ResponseJson(newData, currentId);

        const auto& oldData = oldSnapshot;
        std::size_t commonTokens = 0;
        while ((commonTokens + 1) * 5 <= oldData.size() && (commonTokens + 1) * 5 <= newData.size() &&
               std::equal(oldData.begin() + static_cast<std::ptrdiff_t>(commonTokens * 5),
                          oldData.begin() + static_cast<std::ptrdiff_t>((commonTokens + 1) * 5),
                          newData.begin() + static_cast<std::ptrdiff_t>(commonTokens * 5)))
            ++commonTokens;
        std::size_t suffixTokens = 0;
        while ((commonTokens + suffixTokens + 1) * 5 <= oldData.size() &&
               (commonTokens + suffixTokens + 1) * 5 <= newData.size()) {
            const auto oldOffset = oldData.size() - (suffixTokens + 1) * 5;
            const auto newOffset = newData.size() - (suffixTokens + 1) * 5;
            if (!std::equal(oldData.begin() + static_cast<std::ptrdiff_t>(oldOffset),
                            oldData.end() - static_cast<std::ptrdiff_t>(suffixTokens * 5),
                            newData.begin() + static_cast<std::ptrdiff_t>(newOffset)))
                break;
            ++suffixTokens;
        }
        const auto start = commonTokens * 5;
        const auto deleteCount = oldData.size() - start - suffixTokens * 5;
        const auto insertEnd = newData.size() - suffixTokens * 5;
        std::string edit = "[]";
        if (deleteCount || insertEnd > start) {
            analysis_json::JsonArrayBuilder data;
            for (std::size_t index = start; index < insertEnd; ++index) data.Number(newData[index]);
            const auto editItem = analysis_json::JsonObjectBuilder()
                .Number("start", start)
                .Number("deleteCount", deleteCount)
                .Raw("data", data.Finish())
                .Finish();
            edit = analysis_json::JsonArrayBuilder().Raw(editItem).Finish();
        }
        return analysis_json::JsonObjectBuilder()
            .String("resultId", currentId)
            .Raw("edits", edit)
            .Finish();
    }

    std::string RangeResponse(const std::vector<int>& data) {
        return analysis_json::JsonObjectBuilder().Raw("data", DataJson(data)).Finish();
    }
}
