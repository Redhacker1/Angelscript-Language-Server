#include "lexical_symbols.h"

#include "compiler/source_structure.h"
#include "script_tokenizer.h"
#include "string_utils.h"

#include <map>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace angelscript_lsp::compiler::lexical_symbols {
    namespace {
        using script_tokenizer::Token;

        bool IsIdentifier(const Token& token) {
            return !token.text.empty() && string_utils::IsIdentifierStart(token.text.front());
        }

        std::size_t EndOfType(const std::vector<Token>& tokens, std::size_t index) {
            while (index < tokens.size() &&
                   (tokens[index].text == "const" || tokens[index].text == "shared" ||
                    tokens[index].text == "external" || tokens[index].text == "private" ||
                    tokens[index].text == "protected" || tokens[index].text == "final" ||
                    tokens[index].text == "abstract"))
                ++index;
            if (index >= tokens.size() || !IsIdentifier(tokens[index])) return index;
            ++index;
            while (index + 1 < tokens.size() && tokens[index].text == "::" && IsIdentifier(tokens[index + 1]))
                index += 2;
            if (index < tokens.size() && tokens[index].text == "<") {
                int depth = 1;
                ++index;
                while (index < tokens.size() && depth > 0) {
                    if (tokens[index].text == "<") ++depth;
                    else if (tokens[index].text == ">") --depth;
                    else if (tokens[index].text == ";" || tokens[index].text == "{" || tokens[index].text == "}")
                        return tokens.size();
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
                } else if (index + 1 < tokens.size() && tokens[index].text == "[" &&
                           tokens[index + 1].text == "]")
                    index += 2;
                else break;
            }
            return index;
        }

        std::size_t DeclarationPrefixNameIndex(const std::vector<Token>& tokens, const std::size_t index) {
            if (index >= tokens.size() ||
                (index && tokens[index - 1].text != ";" && tokens[index - 1].text != "{" &&
                 tokens[index - 1].text != "}" && tokens[index - 1].text != "(" && tokens[index - 1].text != ","))
                return tokens.size();
            const auto nameIndex = EndOfType(tokens, index);
            if (nameIndex <= index || nameIndex + 1 >= tokens.size() || !IsIdentifier(tokens[nameIndex]))
                return tokens.size();
            return nameIndex;
        }

        std::string DeclaredType(const std::vector<Token>& tokens, std::size_t begin, const std::size_t end,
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
    }

    std::vector<AnalysisSymbol> Compute(const source_index::Index& sourceIndex, const std::string& documentPath) {
        const auto& code = sourceIndex.maskedCode;
        const auto& tokens = sourceIndex.tokens;
        struct Region {
            std::string name;
            std::size_t start;
            std::size_t end;
        };
        std::vector<Region> classes;
        std::vector<AnalysisSymbol> symbols;
        const auto makeSymbolKey = [](const std::string& name, const std::string& kind, const std::string& owner,
                                      const int row, const int column) {
            return name + '\n' + kind + '\n' + owner + '\n' + std::to_string(row) + '\n' + std::to_string(column);
        };
        std::unordered_set<std::string> symbolKeys;
        std::unordered_set<std::string> accessorProperties;
        auto add = [&](const std::string& name, const std::string& kind, const std::string& detail,
                       const std::string& owner, const std::string& type, const std::string& returnType,
                       const std::size_t offset, const bool accessorProperty = false,
                       const bool objectMember = false) {
            const auto accessorKey = name + '\n' + owner;
            if (accessorProperty && accessorProperties.contains(accessorKey)) return;
            const auto position = source_index::PositionAt(sourceIndex, offset);
            const auto row = static_cast<int>(position.line + 1);
            const auto column = static_cast<int>(offset - sourceIndex.lineStarts[position.line] + 1);
            if (!symbolKeys.insert(makeSymbolKey(name, kind, owner, row, column)).second) return;
            if (accessorProperty) accessorProperties.insert(accessorKey);
            symbols.push_back(AnalysisSymbol{
                name, kind, detail, owner, type, returnType, documentPath,
                row, column, false, {}, {},
                accessorProperty, false, objectMember, {}
            });
        };
        auto isFunctionParameter = [&](const std::size_t nameIndex) {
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
        std::map<std::size_t, const source_structure::Node*> parsedVariables;
        for (const auto* variable : source_structure::VariableDeclarations(sourceIndex.structure)) {
            if (!variable || variable->type.empty()) continue;
            const auto name = script_tokenizer::LowerBoundByStart(tokens, variable->nameStart);
            if (name == tokens.end() || name->start != variable->nameStart ||
                (name != tokens.begin() && ((name - 1)->text == "." || (name - 1)->text == "::")))
                continue;
            parsedVariables.emplace(variable->nameStart, variable);
            std::string owner;
            for (const auto& region : classes)
                if (region.start <= variable->nameStart && variable->nameStart < region.end) owner = region.name;
            const auto kind = owner.empty() ? "global" : "property";
            add(variable->name, kind, variable->type + " " + variable->name, owner, variable->type, {},
                variable->nameStart, false, !owner.empty());
        }
        const auto localDeclarations = source_structure::LocalDeclarations(sourceIndex.structure);
        for (const auto* local : localDeclarations) {
            if (!local || local->type.empty() || local->type.find('=') != std::string::npos) continue;
            const bool parameter = source_structure::IsParameter(sourceIndex.structure, *local);
            const auto kind = parameter ? "parameter" : "global";
            add(local->name, kind, local->type + " " + local->name, {}, local->type, {}, local->nameStart);
        }
        std::unordered_set<std::size_t> parsedLocalStarts;
        for (const auto* local : localDeclarations)
            if (local) parsedLocalStarts.insert(local->nameStart);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].text == "return" || tokens[i].text == "throw") continue;
            const auto nameIndex = DeclarationPrefixNameIndex(tokens, i);
            if (nameIndex == tokens.size()) continue;
            if (parsedLocalStarts.contains(tokens[nameIndex].start) ||
                source_structure::FunctionAt(sourceIndex.structure, tokens[nameIndex].start))
                continue;
            if (tokens[nameIndex - 1].text == "." || tokens[nameIndex - 1].text == "::") continue;
            const auto& name = tokens[nameIndex];
            if (parsedVariables.contains(name.start)) continue;
            const auto& following = tokens[nameIndex + 1].text;
            if (following != "(" && following != ";" && following != "=" && following != "," && following != ")" &&
                following != "{")
                continue;
            if (following == "(" &&
                (name.text == "if" || name.text == "else" || name.text == "for" || name.text == "while" ||
                 name.text == "switch" || name.text == "catch" || name.text == "with"))
                continue;
            const auto type = code.substr(tokens[i].start, tokens[nameIndex - 1].end - tokens[i].start);
            std::string owner;
            for (const auto& region : classes)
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
                if (propertyAccessor && (name.text.compare(0, 4, "get_") == 0 || name.text.compare(0, 4, "set_") == 0) &&
                    name.text.size() > 4) {
                    auto propertyType = type;
                    if (name.text.compare(0, 4, "set_") == 0 && type == "void") {
                        std::size_t parameterStart = nameIndex + 2;
                        int nested = 0;
                        for (std::size_t parameter = parameterStart; parameter + 1 < end; ++parameter) {
                            if (tokens[parameter].text == "<" || tokens[parameter].text == "(" ||
                                tokens[parameter].text == "[")
                                ++nested;
                            else if (tokens[parameter].text == ">" || tokens[parameter].text == ")" ||
                                     tokens[parameter].text == "]")
                                --nested;
                            else if (tokens[parameter].text == "," && nested == 0)
                                parameterStart = parameter + 1;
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
                const bool parameter = isFunctionParameter(nameIndex);
                const std::string kind = parameter ? "parameter" : (owner.empty() ? "global" : "property");
                add(name.text, kind, type + " " + name.text, owner, type, {}, name.start,
                    false, !parameter && !owner.empty());
            }
        }
        return symbols;
    }
}