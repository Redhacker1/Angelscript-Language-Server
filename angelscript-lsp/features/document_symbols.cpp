#include "document_symbols.h"

#include "analysis_json.h"
#include "path_utils.h"
#include "script_tokenizer.h"

#include <algorithm>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <string_view>
#include <utility>

namespace angelscript_lsp::features::document_symbols {
    namespace {
        namespace source_index = angelscript_lsp::source_index;
        namespace source_structure = angelscript_lsp::source_structure;
        using script_tokenizer::Token;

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

        bool IsTypeDeclarationSpelling(const std::string_view spelling) {
            return spelling == "class" || spelling == "interface" || spelling == "struct" || spelling == "enum";
        }

        std::size_t ClosingDelimiterEnd(const std::string& code, const std::vector<Token>& tokens,
                                       const std::size_t openingIndex, const std::string_view opening,
                                       const std::string_view closing,
                                       const std::vector<std::size_t>& matchingDelimiters) {
            const auto matching = script_tokenizer::FindMatchingDelimiter(
                tokens, openingIndex, tokens.size(), opening, closing, &matchingDelimiters);
            return matching < tokens.size() ? tokens[matching].end : code.size();
        }

        std::size_t DeclarationStart(const std::vector<Token>& tokens, const std::size_t nameIndex) {
            std::size_t start = nameIndex;
            while (start > 0 && tokens[start - 1].text != ";" && tokens[start - 1].text != "{" &&
                   tokens[start - 1].text != "}")
                --start;
            return tokens[start].start;
        }

        std::size_t OffsetForSymbol(const source_index::Index& index, const AnalysisSymbol& symbol) {
            if (symbol.row <= 0) return index.sourceText.size();
            const auto lineStart = source_index::LineStart(index, static_cast<std::size_t>(symbol.row - 1));
            const auto lineEnd = source_index::LineEnd(index, lineStart);
            return std::min(lineStart + static_cast<std::size_t>(std::max(0, symbol.column - 1)), lineEnd);
        }

        std::size_t FindNameToken(const std::vector<Token>& tokens, const AnalysisSymbol& symbol,
                                  const std::size_t offset) {
            const auto found = script_tokenizer::LowerBoundByStart(tokens, offset);
            if (found != tokens.end() && found->start == offset && found->text == symbol.name)
                return static_cast<std::size_t>(found - tokens.begin());
            if (symbol.accessorProperty && found != tokens.begin()) {
                const auto accessor = found - 1;
                if (accessor->start + 4 == offset && accessor->text.size() > 4 &&
                    (accessor->text.compare(0, 4, "get_") == 0 || accessor->text.compare(0, 4, "set_") == 0) &&
                    accessor->text.substr(4) == symbol.name)
                    return static_cast<std::size_t>(accessor - tokens.begin());
            }
            return tokens.size();
        }

        bool FindTypeScope(const std::string& code, const std::vector<Token>& tokens,
                           const std::vector<std::size_t>& matchingDelimiters, const std::size_t nameIndex,
                           OutlineNode& node) {
            if (nameIndex >= tokens.size()) return false;
            std::size_t keyword = nameIndex;
            while (keyword > 0) {
                const auto& text = tokens[keyword - 1].text;
                if (IsTypeDeclarationSpelling(text)) {
                    --keyword;
                    break;
                }
                if (text == ";" || text == "{" || text == "}") return false;
                --keyword;
            }
            if (keyword == nameIndex) return false;
            auto open = nameIndex + 1;
            while (open < tokens.size() && tokens[open].text != "{" && tokens[open].text != ";" &&
                   tokens[open].text != "}")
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

        bool FindPropertyRange(const std::string& code, const std::vector<Token>& tokens,
                               const std::vector<std::size_t>& matchingDelimiters, const std::size_t nameIndex,
                               OutlineNode& node) {
            if (nameIndex + 2 < tokens.size() && tokens[nameIndex + 1].text == "{" &&
                (tokens[nameIndex + 2].text == "get" || tokens[nameIndex + 2].text == "set")) {
                node.start = DeclarationStart(tokens, nameIndex);
                node.end = ClosingDelimiterEnd(code, tokens, nameIndex + 1, "{", "}", matchingDelimiters);
                return true;
            }
            if (nameIndex + 1 >= tokens.size() || tokens[nameIndex + 1].text != "(") return false;
            const auto close = script_tokenizer::FindMatchingDelimiter(
                tokens, nameIndex + 1, tokens.size(), "(", ")", &matchingDelimiters);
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

        const source_structure::Node* FindStructureScope(const source_structure::Document& structure,
                                                         const source_structure::NodeKind kind,
                                                         const std::size_t nameStart) {
            for (const auto* scope : source_structure::NodesOfKind(structure, kind))
                if (scope->hasName && scope->nameStart == nameStart && scope->hasRange) return scope;
            return nullptr;
        }

        void ApplyStructureRange(OutlineNode& node, const source_structure::Node& structure) {
            node.start = structure.range.start;
            node.end = structure.range.end;
            if (structure.hasBodyRange) {
                node.bodyStart = structure.bodyRange.start;
                node.bodyEnd = structure.bodyRange.end;
                node.scope = true;
            }
        }

        void AddNamespaceScopes(const source_structure::Document& structure, std::vector<OutlineNode>& nodes) {
            for (const auto* scope : source_structure::NodesOfKind(structure, source_structure::NodeKind::Namespace)) {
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

        std::vector<OutlineNode> BuildOutline(const source_index::Index& index, const std::string& documentPath,
                                              const std::vector<const AnalysisSymbol*>& symbols) {
            const auto& code = index.maskedCode;
            const auto& tokens = index.tokens;
            const auto& matchingDelimiters = index.matchingDelimiters;
            std::vector<OutlineNode> items;
            AddNamespaceScopes(index.structure, items);
            std::map<std::size_t, const source_structure::Node*> variables;
            for (const auto* variable : source_structure::VariableDeclarations(index.structure))
                if (variable->hasDeclarationRange) variables.emplace(variable->nameStart, variable);
            const auto normalizedPath = path_utils::Key(std::filesystem::path(documentPath));
            std::set<std::string> seen;
            for (const auto* symbol : symbols) {
                if (!symbol || symbol->path.empty() ||
                    path_utils::Key(std::filesystem::path(symbol->path)) != normalizedPath ||
                    symbol->kind == "parameter" || symbol->row <= 0)
                    continue;
                const auto offset = OffsetForSymbol(index, *symbol);
                const auto nameIndex = FindNameToken(tokens, *symbol, offset);
                if (nameIndex == tokens.size()) continue;
                OutlineNode node;
                node.name = symbol->name;
                node.kind = symbol->kind == "property" && !symbol->accessorProperty ? "variable" : symbol->kind;
                node.detail = symbol->detail;
                node.start = offset;
                node.end = offset + symbol->name.size();
                node.selectionStart = offset;
                node.selectionEnd = node.end;
                if (IsTypeDeclarationSpelling(symbol->kind)) {
                    auto scopeKind = source_structure::NodeKind::Class;
                    if (symbol->kind == "interface") scopeKind = source_structure::NodeKind::Interface;
                    else if (symbol->kind == "enum") scopeKind = source_structure::NodeKind::Enum;
                    if (const auto* scope = FindStructureScope(index.structure, scopeKind, tokens[nameIndex].start)) {
                        ApplyStructureRange(node, *scope);
                    } else FindTypeScope(code, tokens, matchingDelimiters, nameIndex, node);
                } else if (symbol->accessorProperty) {
                    FindPropertyRange(code, tokens, matchingDelimiters, nameIndex, node);
                } else if ((symbol->kind == "global" || symbol->kind == "property") && variables.contains(offset)) {
                    node.start = variables.at(offset)->declarationRange.start;
                    node.end = variables.at(offset)->declarationRange.end;
                } else if (angelscript_lsp::analysis_symbol::IsCallableKind(symbol->kind)) {
                    const auto* function = source_structure::FindFunction(index.structure, tokens[nameIndex].start,
                                                                           symbol->name);
                    if (function && function->hasRange) ApplyStructureRange(node, *function);
                }
                const auto key = node.kind + '\n' + node.name + '\n' + std::to_string(node.selectionStart);
                if (seen.insert(key).second) items.push_back(std::move(node));
            }

            const auto rootIndex = items.size();
            std::vector<std::size_t> parents(items.size(), rootIndex);
            std::vector<std::size_t> scopes;
            std::vector<std::size_t> selectionOrder(items.size());
            std::iota(selectionOrder.begin(), selectionOrder.end(), 0);
            for (std::size_t item = 0; item < items.size(); ++item)
                if (items[item].scope) scopes.push_back(item);
            std::ranges::sort(scopes, [&](const std::size_t left, const std::size_t right) {
                if (items[left].bodyStart != items[right].bodyStart)
                    return items[left].bodyStart < items[right].bodyStart;
                if (items[left].bodyEnd != items[right].bodyEnd)
                    return items[left].bodyEnd > items[right].bodyEnd;
                return left < right;
            });
            std::ranges::sort(selectionOrder, [&](const std::size_t left, const std::size_t right) {
                if (items[left].selectionStart != items[right].selectionStart)
                    return items[left].selectionStart < items[right].selectionStart;
                return left < right;
            });
            std::vector<std::size_t> activeScopes;
            std::size_t nextScope = 0;
            for (const auto item : selectionOrder) {
                const auto position = items[item].selectionStart;
                while (nextScope < scopes.size() && items[scopes[nextScope]].bodyStart <= position)
                    activeScopes.push_back(scopes[nextScope++]);
                while (!activeScopes.empty() && items[activeScopes.back()].bodyEnd <= position)
                    activeScopes.pop_back();
                const auto parent = std::ranges::find_if(activeScopes.rbegin(), activeScopes.rend(),
                    [&](const std::size_t candidate) { return candidate != item; });
                if (parent != activeScopes.rend())
                    parents[item] = *parent;
            }
            for (std::size_t item = 0; item < items.size(); ++item) {
                auto parent = parents[item];
                while (parent != rootIndex) {
                    if (angelscript_lsp::analysis_symbol::IsCallableKind(items[parent].kind)) {
                        if (items[item].kind == "global" || items[item].kind == "property")
                            items[item].kind = "variable";
                        break;
                    }
                    parent = parents[parent];
                }
            }
            std::vector<std::vector<std::size_t>> children(items.size() + 1);
            for (std::size_t item = 0; item < items.size(); ++item) children[parents[item]].push_back(item);
            for (auto& siblings : children)
                std::ranges::sort(siblings, [&](const std::size_t left, const std::size_t right) {
                    if (items[left].start != items[right].start) return items[left].start < items[right].start;
                    return items[left].selectionStart < items[right].selectionStart;
                });
            std::function<OutlineNode(std::size_t)> makeTree = [&](const std::size_t item) {
                auto node = items[item];
                node.children.clear();
                for (const auto child : children[item]) node.children.push_back(makeTree(child));
                return node;
            };
            std::vector<OutlineNode> roots;
            for (const auto item : children[rootIndex]) roots.push_back(makeTree(item));
            return roots;
        }

        int LspSymbolKind(const std::string& kind) {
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

        std::string PositionRange(const source_index::Index& index, const std::size_t start, const std::size_t end) {
            const auto first = source_index::PositionAt(index, start);
            const auto last = source_index::PositionAt(index, end);
            const auto startJson = analysis_json::JsonObjectBuilder()
                .Number("line", first.line)
                .Number("character", first.character)
                .Finish();
            const auto endJson = analysis_json::JsonObjectBuilder()
                .Number("line", last.line)
                .Number("character", last.character)
                .Finish();
            return analysis_json::JsonObjectBuilder()
                .Raw("start", startJson)
                .Raw("end", endJson)
                .Finish();
        }

        std::string DocumentSymbolJson(const OutlineNode& node, const source_index::Index& index) {
            analysis_json::JsonObjectBuilder result;
            result.String("name", node.name)
                .Number("kind", LspSymbolKind(node.kind))
                .String("detail", node.detail)
                .Raw("range", PositionRange(index, node.start, node.end))
                .Raw("selectionRange", PositionRange(index, node.selectionStart, node.selectionEnd));
            if (!node.children.empty()) {
                analysis_json::JsonArrayBuilder children;
                for (const auto& child : node.children)
                    children.Raw(DocumentSymbolJson(child, index));
                result.Raw("children", children.Finish());
            }
            return result.Finish();
        }

        std::string FlatSymbolJson(const OutlineNode& node, const source_index::Index& index,
                                   const std::string& uri, const std::string& containerName) {
            const auto location = analysis_json::JsonObjectBuilder()
                .String("uri", uri)
                .Raw("range", PositionRange(index, node.start, node.end))
                .Finish();
            return analysis_json::JsonObjectBuilder()
                .String("name", node.name)
                .Number("kind", LspSymbolKind(node.kind))
                .String("containerName", containerName)
                .Raw("location", location)
                .Finish();
        }

        void AppendFlatSymbols(const std::vector<OutlineNode>& nodes, const source_index::Index& index,
                               const std::string& uri, const std::string& containerName,
                               analysis_json::JsonArrayBuilder& output) {
            for (const auto& node : nodes) {
                output.Raw(FlatSymbolJson(node, index, uri, containerName));
                AppendFlatSymbols(node.children, index, uri, node.name, output);
            }
        }
    }

    std::string Compute(const source_index::Index& sourceIndex, const std::string& documentPath,
                        const std::string& documentUri, const std::vector<const AnalysisSymbol*>& symbols,
                        const bool hierarchical) {
        const auto outline = BuildOutline(sourceIndex, documentPath, symbols);
        analysis_json::JsonArrayBuilder result;
        if (hierarchical) {
            for (const auto& node : outline)
                result.Raw(DocumentSymbolJson(node, sourceIndex));
        } else AppendFlatSymbols(outline, sourceIndex, documentUri, {}, result);
        return result.Finish();
    }
}
