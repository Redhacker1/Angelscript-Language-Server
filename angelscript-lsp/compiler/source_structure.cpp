#include "source_structure.h"
#include "parser_adapter.h"
#include "../string_utils.h"

#include <algorithm>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace angelscript_lsp::source_structure {
    Node MakeNamedVariable(const std::string_view name, const ByteRange nameRange, const std::string_view type) {
        Node variable;
        variable.kind = NodeKind::Variable;
        variable.hasRange = true;
        variable.range = nameRange;
        variable.hasName = true;
        variable.nameStart = nameRange.start;
        variable.name.assign(name);
        variable.type.assign(type);
        return variable;
    }

    void SetLocalOwnership(Node& variable, const ByteRange scope, const std::string_view ownerFunction) {
        variable.hasScopeRange = true;
        variable.scopeRange = scope;
        variable.ownerFunction.assign(ownerFunction);
    }

    namespace {
        std::string_view ClosingDelimiter(const std::string& opening) {
            if (opening == "(") return ")";
            if (opening == "[") return "]";
            if (opening == "{") return "}";
            return {};
        }

        std::size_t MatchingClose(const std::vector<script_tokenizer::Token>& tokens, const std::size_t openingIndex,
                                  const std::string& opening, const std::string_view closing,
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

        std::size_t FunctionTerminatorAfterParameters(const std::vector<script_tokenizer::Token>& tokens,
                                                      const std::size_t closingIndex) {
            if (closingIndex >= tokens.size()) return tokens.size();
            auto after = closingIndex + 1;
            while (after < tokens.size() && (tokens[after].text == "const" || tokens[after].text == "override" ||
                                             tokens[after].text == "final"))
                ++after;
            return after < tokens.size() && (tokens[after].text == "{" || tokens[after].text == ";")
                       ? after
                       : tokens.size();
        }

        void NormalizeCallRanges(std::vector<Node>& nodes, const ParseRequest& request) {
            for (auto& node : nodes) {
                if (node.kind == NodeKind::Call && node.hasName) {
                    const auto name = script_tokenizer::LowerBoundByStart(request.tokens, node.nameStart);
                    const auto nameIndex = static_cast<std::size_t>(name - request.tokens.begin());
                    if (name != request.tokens.end() && name->start == node.nameStart &&
                        nameIndex + 1 < request.tokens.size() && request.tokens[nameIndex + 1].text == "(") {
                        const auto open = nameIndex + 1;
                        const auto close = MatchingClose(request.tokens, open, "(", ")",
                                                         request.matchingDelimiters);
                        node.hasArgumentsRange = true;
                        node.argumentsRange = {request.tokens[open].end,
                            close < request.tokens.size() ? request.tokens[close].start : request.source.size()};
                    }
                }
                NormalizeCallRanges(node.children, request);
            }
        }

        void MergeCallArguments(std::vector<Node>& nodes,
                                const std::unordered_map<std::size_t, const Node*>& recoveredCalls) {
            for (auto& node : nodes) {
                if (node.kind == NodeKind::Call && node.hasName &&
                    std::none_of(node.children.begin(), node.children.end(), [](const Node& child) {
                        return child.kind == NodeKind::Argument;
                    })) {
                    const auto recovered = recoveredCalls.find(node.nameStart);
                    if (recovered != recoveredCalls.end() && recovered->second->name == node.name)
                        for (const auto& child : recovered->second->children)
                            if (child.kind == NodeKind::Argument) node.children.push_back(child);
                }
                MergeCallArguments(node.children, recoveredCalls);
            }
        }

        std::size_t DeclarationStart(const std::vector<script_tokenizer::Token>& tokens,
                                     const std::size_t nameIndex) {
            auto start = nameIndex;
            while (start > 0 && tokens[start - 1].text != ";" && tokens[start - 1].text != "{" &&
                   tokens[start - 1].text != "}")
                --start;
            return tokens[start].start;
        }

        void FindFunction(const std::vector<Node>& nodes, const std::size_t nameStart, const std::string& name,
                          const Node*& result) {
            for (const auto& node : nodes) {
                if (node.kind == NodeKind::Function && node.hasName && node.nameStart == nameStart && node.name == name)
                    result = &node;
                FindFunction(node.children, nameStart, name, result);
            }
        }

        void CollectVariableDeclarations(const std::vector<Node>& nodes, const bool inFunction,
                                         std::vector<const Node*>& result) {
            for (const auto& node : nodes) {
                const auto nestedInFunction = inFunction || node.kind == NodeKind::Function;
                if (!nestedInFunction && node.kind == NodeKind::Variable && node.hasName)
                    result.push_back(&node);
                CollectVariableDeclarations(node.children, nestedInFunction, result);
            }
        }

        void CollectNodes(const std::vector<Node>& nodes, const NodeKind kind, std::vector<const Node*>& result) {
            for (const auto& node : nodes) {
                if (node.kind == kind) result.push_back(&node);
                CollectNodes(node.children, kind, result);
            }
        }

        struct MergeNodeFacts {
            std::vector<const Node*> calls;
            std::vector<const Node*> namespaces;
            std::vector<const Node*> classes;
            std::vector<const Node*> interfaces;
            std::vector<const Node*> enums;
            std::vector<const Node*> variables;
        };

        void CollectMergeNodeFacts(const std::vector<Node>& nodes, MergeNodeFacts& facts) {
            for (const auto& node : nodes) {
                switch (node.kind) {
                    case NodeKind::Call: facts.calls.push_back(&node); break;
                    case NodeKind::Namespace: facts.namespaces.push_back(&node); break;
                    case NodeKind::Class: facts.classes.push_back(&node); break;
                    case NodeKind::Interface: facts.interfaces.push_back(&node); break;
                    case NodeKind::Enum: facts.enums.push_back(&node); break;
                    case NodeKind::Variable: facts.variables.push_back(&node); break;
                    default: break;
                }
                CollectMergeNodeFacts(node.children, facts);
            }
        }

        void FindFunctionAt(const std::vector<Node>& nodes, const std::size_t offset, const Node*& result) {
            for (const auto& node : nodes) {
                if (node.kind == NodeKind::Function && node.hasBodyRange &&
                    node.bodyRange.start < node.bodyRange.end && node.bodyRange.start <= offset &&
                    offset < node.bodyRange.end &&
                    (!result || node.bodyRange.end - node.bodyRange.start <
                                result->bodyRange.end - result->bodyRange.start))
                    result = &node;
                FindFunctionAt(node.children, offset, result);
            }
        }

        void FindNestedCallAt(const std::vector<Node>& nodes, const std::size_t offset, const Node*& result) {
            for (const auto& node : nodes) {
                if (node.kind == NodeKind::Call && node.hasArgumentsRange &&
                    offset >= node.argumentsRange.start && offset <= node.argumentsRange.end &&
                    (!result || node.range.end - node.range.start < result->range.end - result->range.start))
                    result = &node;
                FindNestedCallAt(node.children, offset, result);
            }
        }

        void CollectLocalDeclarations(const std::vector<Node>& nodes, std::vector<const Node*>& result) {
            for (const auto& node : nodes) {
                if (node.kind == NodeKind::Variable && node.hasName && node.hasScopeRange)
                    result.push_back(&node);
                CollectLocalDeclarations(node.children, result);
            }
        }

        void CollectRanges(const std::vector<Node>& nodes, const NodeKind kind, std::vector<ByteRange>& result) {
            for (const auto& node : nodes) {
                if (node.kind == kind && node.hasRange && node.range.start < node.range.end)
                    result.push_back(node.range);
                CollectRanges(node.children, kind, result);
            }
        }

        bool Identifier(const script_tokenizer::Token& token) {
            return token.tokenClass == asTC_IDENTIFIER && string_utils::HasIdentifierStart(token.text);
        }

        bool HasReturnTypePrefix(const std::vector<script_tokenizer::Token>& tokens, const std::size_t nameIndex) {
            if (nameIndex == 0) return false;
            const auto& previous = tokens[nameIndex - 1];
            if (previous.text == "." || previous.text == "::" || previous.text == "return" ||
                previous.text == "if" || previous.text == "while" || previous.text == "for" ||
                previous.text == "switch" || previous.text == "case" || previous.text == "=" ||
                previous.text == "(" || previous.text == "," || previous.text == ";" ||
                previous.text == "{" || previous.text == "}" || previous.text == ":")
                return false;
            return Identifier(previous) || previous.tokenClass == asTC_KEYWORD || previous.text == ">" ||
                   previous.text == ">>" || previous.text == "@" || previous.text == "]";
        }

        std::size_t TypeEnd(const std::vector<script_tokenizer::Token>& tokens, std::size_t index) {
            while (index < tokens.size() && (tokens[index].text == "private" || tokens[index].text == "protected" ||
                   tokens[index].text == "const" || tokens[index].text == "shared" || tokens[index].text == "external"))
                ++index;
            if (index >= tokens.size() || (!Identifier(tokens[index]) &&
                tokens[index].tokenClass != asTC_KEYWORD)) return tokens.size();
            ++index;
            while (index + 1 < tokens.size() && tokens[index].text == "::" && Identifier(tokens[index + 1])) index += 2;
            if (index < tokens.size() && tokens[index].text == "<") {
                std::size_t depth = 1;
                while (++index < tokens.size() && depth) {
                    if (tokens[index].text == "<") ++depth;
                    else if (tokens[index].text == ">") --depth;
                    else if (tokens[index].text == ";" || tokens[index].text == "{" || tokens[index].text == "}")
                        return tokens.size();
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

        bool ParseVariableStatement(const ParseRequest& request, const std::size_t begin,
                                    std::size_t& end, std::vector<Node>& output,
                                    const ByteRange* scope = nullptr, const std::string* ownerFunction = nullptr) {
            const auto& tokens = request.tokens;
            if (begin >= tokens.size() || tokens[begin].text == "return" || tokens[begin].text == "if" ||
                tokens[begin].text == "else" || tokens[begin].text == "for" || tokens[begin].text == "while" ||
                tokens[begin].text == "do" || tokens[begin].text == "switch" || tokens[begin].text == "case" ||
                tokens[begin].text == "break" || tokens[begin].text == "continue" || tokens[begin].text == "throw" ||
                tokens[begin].text == "try" || tokens[begin].text == "catch") return false;
            auto name = TypeEnd(tokens, begin);
            if (name <= begin || name + 1 >= tokens.size() || !Identifier(tokens[name])) return false;
            if (tokens[name - 1].text == ".") return false;
            auto typeBegin = begin;
            while (typeBegin < name && (tokens[typeBegin].text == "private" || tokens[typeBegin].text == "protected" ||
                   tokens[typeBegin].text == "shared" || tokens[typeBegin].text == "external")) ++typeBegin;
            if (typeBegin >= name) return false;
            const auto type = request.source.substr(tokens[typeBegin].start, tokens[name - 1].end - tokens[typeBegin].start);
            std::vector<Node> variables;
            for (;;) {
                if (name + 1 >= tokens.size()) return false;
                auto variable = MakeNamedVariable(tokens[name].text,
                                                  {tokens[name].start, tokens[name].end}, type);
                if (scope)
                    SetLocalOwnership(variable, *scope, ownerFunction ? *ownerFunction : std::string_view{});
                auto index = name + 1;
                if (tokens[index].text == "(") {
                    const auto close = MatchingClose(tokens, index, "(", ")", request.matchingDelimiters);
                    if (close == tokens.size()) return false;
                    // A parenthesized identifier/type can also be a function parameter list.
                    if (variables.empty() && (close == index + 1 ||
                        tokens[index + 1].tokenClass == asTC_IDENTIFIER ||
                        tokens[index + 1].tokenClass == asTC_KEYWORD)) return false;
                    index = close + 1;
                } else if (tokens[index].text == "=") {
                    const auto initializerStart = tokens[index].end;
                    ++index;
                    while (index < tokens.size() && tokens[index].text != "," && tokens[index].text != ";") {
                        const auto& text = tokens[index].text;
                        if (text == "(" || text == "[" || text == "{") {
                            const auto close = MatchingClose(tokens, index, text, ClosingDelimiter(text),
                                                             request.matchingDelimiters);
                            if (close == tokens.size()) return false;
                            index = close + 1;
                        } else {
                            if (text == "}" || text == ")" || text == "]" || text == "<" || text == ">") return false;
                            ++index;
                        }
                    }
                    if (index >= tokens.size()) return false;
                    const auto firstValue = request.source.find_first_not_of(" \t\r\n", initializerStart);
                    if (firstValue == std::string::npos || firstValue >= tokens[index].start) return false;
                }
                if (index >= tokens.size()) return false;
                variables.push_back(std::move(variable));
                if (tokens[index].text == ";") {
                    end = index + 1;
                    for (auto& item : variables) {
                        item.hasDeclarationRange = true;
                        item.declarationRange = {tokens[begin].start, tokens[index].end};
                        output.push_back(std::move(item));
                    }
                    return true;
                }
                if (tokens[index].text != "," || index + 1 >= tokens.size() || !Identifier(tokens[index + 1])) return false;
                name = index + 1;
            }
        }

        void ParseVariableScopes(const ParseRequest& request, std::size_t& index, std::vector<Node>& output) {
            const auto& tokens = request.tokens;
            while (index < tokens.size() && tokens[index].text != "}") {
                const auto begin = index;
                auto keyword = index;
                while (keyword < tokens.size() && (tokens[keyword].text == "shared" || tokens[keyword].text == "external" ||
                       tokens[keyword].text == "abstract" || tokens[keyword].text == "final")) ++keyword;
                if (keyword < tokens.size() && (tokens[keyword].text == "namespace" || tokens[keyword].text == "class" ||
                    tokens[keyword].text == "interface" || tokens[keyword].text == "struct")) {
                    while (index < tokens.size() && tokens[index].text != "{" && tokens[index].text != ";" &&
                           tokens[index].text != "}") ++index;
                    if (index < tokens.size() && tokens[index].text == "{") {
                        ++index;
                        ParseVariableScopes(request, index, output);
                        if (index < tokens.size() && tokens[index].text == "}") ++index;
                    } else if (index < tokens.size() && tokens[index].text == ";") ++index;
                    continue;
                }
                std::size_t end = index;
                if (ParseVariableStatement(request, begin, end, output)) {
                    index = end;
                    continue;
                }
                while (index < tokens.size() && tokens[index].text != ";" && tokens[index].text != "}" &&
                       tokens[index].text != "{") {
                    if (tokens[index].text == "(" || tokens[index].text == "[") {
                        const auto close = MatchingClose(tokens, index, tokens[index].text,
                            ClosingDelimiter(tokens[index].text), request.matchingDelimiters);
                        if (close == tokens.size()) { index = tokens.size(); break; }
                        index = close + 1;
                    } else ++index;
                }
                if (index < tokens.size() && tokens[index].text == "{") {
                    const auto close = MatchingClose(tokens, index, "{", "}", request.matchingDelimiters);
                    index = close < tokens.size() ? close + 1 : tokens.size();
                } else if (index < tokens.size() && tokens[index].text == ";") ++index;
            }
        }

        void ParseLocalScopes(const ParseRequest& request, std::size_t begin, const std::size_t limit,
                              const ByteRange scope, const std::string& ownerFunction,
                              const std::size_t ownerFunctionStart, std::vector<Node>& output) {
            const auto& tokens = request.tokens;
            while (begin < limit) {
                std::size_t end = begin;
                const auto declarationStart = output.size();
                if (ParseVariableStatement(request, begin, end, output, &scope, &ownerFunction) && end <= limit) {
                    for (auto index = declarationStart; index < output.size(); ++index)
                        output[index].ownerFunctionStart = ownerFunctionStart;
                    begin = end;
                    continue;
                }
                if (tokens[begin].text == "{") {
                    const auto close = MatchingClose(tokens, begin, "{", "}", request.matchingDelimiters);
                    const auto nestedEnd = close < limit ? close : limit;
                    const ByteRange nestedScope{tokens[begin].start,
                        close < limit ? tokens[close].end : scope.end};
                    ParseLocalScopes(request, begin + 1, nestedEnd, nestedScope, ownerFunction,
                                     ownerFunctionStart, output);
                    begin = close < limit ? close + 1 : limit;
                    continue;
                }
                if (tokens[begin].text == "(" || tokens[begin].text == "[") {
                    const auto close = MatchingClose(tokens, begin, tokens[begin].text,
                        ClosingDelimiter(tokens[begin].text), request.matchingDelimiters);
                    begin = close < limit ? close + 1 : begin + 1;
                    continue;
                }
                ++begin;
            }
        }

        void ParseParameters(const ParseRequest& request, const std::size_t nameIndex, Node& function,
                             const ByteRange scope) {
            const auto& tokens = request.tokens;
            if (nameIndex + 1 >= tokens.size() || tokens[nameIndex + 1].text != "(") return;
            const auto open = nameIndex + 1;
            const auto close = MatchingClose(tokens, open, "(", ")", request.matchingDelimiters);
            if (close >= tokens.size()) return;
            auto appendParameter = [&](const std::size_t begin, const std::size_t end) {
                auto parameterEnd = end;
                for (auto index = begin; index < end; ++index)
                    if (tokens[index].text == "=") { parameterEnd = index; break; }
                const auto parameterName = TypeEnd(tokens, begin);
                if (parameterName >= parameterEnd || !Identifier(tokens[parameterName])) return;
                const auto type = std::string_view(request.source).substr(tokens[begin].start,
                    tokens[parameterName - 1].end - tokens[begin].start);
                auto parameter = MakeNamedVariable(tokens[parameterName].text,
                                                   {tokens[parameterName].start, tokens[parameterName].end}, type);
                parameter.hasDeclarationRange = true;
                parameter.declarationRange = {tokens[begin].start, tokens[end - 1].end};
                SetLocalOwnership(parameter, scope, function.name);
                parameter.ownerFunctionStart = function.nameStart;
                function.children.push_back(std::move(parameter));
            };
            script_tokenizer::TopLevelSegmentOptions options;
            options.brackets = true;
            options.braces = true;
            options.angleBrackets = true;
            options.clampUnmatchedClosers = true;
            options.skipMatchedGroups = true;
            options.unmatchedGroupsAreTopLevel = true;
            script_tokenizer::ForEachTopLevelSegment(
                tokens, open + 1, close, ",", options,
                [&](const std::size_t begin, const std::size_t end, const bool) {
                    if (begin < end) appendParameter(begin, end);
                }, script_tokenizer::AnyAngleOpen{}, [&](const std::size_t opening, std::size_t) {
                    return MatchingClose(tokens, opening, tokens[opening].text,
                                         ClosingDelimiter(tokens[opening].text), request.matchingDelimiters);
                });
        }

        void ParseNamedScopes(const ParseRequest& request, std::vector<Node>& output) {
            const auto& tokens = request.tokens;
            const auto& source = request.maskedSource;
            for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
                NodeKind kind = NodeKind::Other;
                if (tokens[index].text == "namespace") kind = NodeKind::Namespace;
                else if (tokens[index].text == "class") kind = NodeKind::Class;
                else if (tokens[index].text == "interface") kind = NodeKind::Interface;
                else if (tokens[index].text == "struct") kind = NodeKind::Class;
                else if (tokens[index].text == "enum") kind = NodeKind::Enum;
                if (kind == NodeKind::Other || !Identifier(tokens[index + 1])) continue;

                const auto nameIndex = index + 1;
                auto lastName = nameIndex;
                auto open = nameIndex + 1;
                if (kind == NodeKind::Namespace) {
                    while (open + 1 < tokens.size() && tokens[open].text == "::" && Identifier(tokens[open + 1])) {
                        lastName = open + 1;
                        open += 2;
                    }
                }
                while (open < tokens.size() && tokens[open].text != "{" && tokens[open].text != ";" &&
                       tokens[open].text != "}") {
                    if (tokens[open].text == "(" || tokens[open].text == "[") {
                        const auto close = MatchingClose(tokens, open, tokens[open].text,
                            tokens[open].text == "(" ? ")" : "]", request.matchingDelimiters);
                        open = close < tokens.size() ? close + 1 : tokens.size();
                    } else ++open;
                }
                if (open >= tokens.size() || tokens[open].text != "{") continue;

                const auto close = MatchingClose(tokens, open, "{", "}", request.matchingDelimiters);
                Node scope;
                scope.kind = kind;
                scope.hasName = true;
                scope.nameStart = tokens[nameIndex].start;
                scope.name.assign(source, tokens[nameIndex].start, tokens[lastName].end - tokens[nameIndex].start);
                scope.hasRange = true;
                scope.range = {tokens[index].start, close < tokens.size() ? tokens[close].end : source.size()};
                scope.hasBodyRange = true;
                scope.bodyRange = {tokens[open].end, close < tokens.size() ? tokens[close].start : source.size()};
                output.push_back(std::move(scope));
            }
        }

        bool IsValidRange(const ByteRange& range, const std::size_t sourceSize) {
            return range.start <= range.end && range.end <= sourceSize;
        }

        bool IsUsable(const std::vector<Node>& nodes, const std::size_t sourceSize) {
            for (const auto& node : nodes) {
                if (node.hasRange && !IsValidRange(node.range, sourceSize)) return false;
                if (node.hasDeclarationRange && (!IsValidRange(node.declarationRange, sourceSize) ||
                    node.declarationRange.start > node.nameStart || node.nameStart > node.declarationRange.end ||
                    node.name.size() > node.declarationRange.end - node.nameStart)) return false;
                if (node.kind == NodeKind::Function) {
                    if (!node.hasName || !node.hasRange || node.nameStart > sourceSize ||
                        node.name.size() > sourceSize - node.nameStart || node.range.start > node.nameStart ||
                        node.nameStart + node.name.size() > node.range.end)
                        return false;
                }
                if (node.kind == NodeKind::Variable &&
                    (!node.hasName || !node.hasRange || node.nameStart != node.range.start ||
                     node.nameStart > sourceSize || node.name.size() > sourceSize - node.nameStart ||
                     node.nameStart + node.name.size() != node.range.end))
                    return false;
                if (node.hasBodyRange && !IsValidRange(node.bodyRange, sourceSize)) return false;
                if (node.hasScopeRange && !IsValidRange(node.scopeRange, sourceSize)) return false;
                if (node.hasArgumentsRange && (node.argumentsRange.start > node.argumentsRange.end ||
                                               node.argumentsRange.end > sourceSize))
                    return false;
                if (!IsUsable(node.children, sourceSize)) return false;
            }
            return true;
        }
    }

    static std::size_t FunctionNameTokenIndex(const ParseRequest& request, const Node& function) {
        const auto& tokens = request.tokens;
        if (!function.hasName || !function.hasRange) return tokens.size();
        const auto name = script_tokenizer::LowerBoundByStart(tokens, function.nameStart);
        if (name != tokens.end() && name->start == function.nameStart && name->text == function.name)
            return static_cast<std::size_t>(name - tokens.begin());

        auto candidate = script_tokenizer::LowerBoundByStart(tokens, function.range.start);
        for (auto index = static_cast<std::size_t>(candidate - tokens.begin());
             index + 1 < tokens.size() && tokens[index].start < function.range.end; ++index) {
            if (tokens[index].text != function.name || tokens[index + 1].text != "(") continue;
            const auto close = MatchingClose(tokens, index + 1, "(", ")", request.matchingDelimiters);
            if (close < tokens.size() && FunctionTerminatorAfterParameters(tokens, close) < tokens.size())
                return index;
        }
        return tokens.size();
    }

    static void ParseFunctionLocals(const ParseRequest& request, const Node& function,
                                    const std::size_t nameIndex, std::vector<Node>& output) {
        const auto& tokens = request.tokens;
        if (nameIndex + 1 >= tokens.size() || tokens[nameIndex + 1].text != "(") return;
        const auto close = MatchingClose(tokens, nameIndex + 1, "(", ")", request.matchingDelimiters);
        if (close == tokens.size()) return;
        const auto after = FunctionTerminatorAfterParameters(tokens, close);
        if (after == tokens.size()) return;

        Node owner;
        owner.name = function.name;
        owner.nameStart = tokens[nameIndex].start;
        const ByteRange scope{tokens[after].start, function.range.end};
        ParseParameters(request, nameIndex, owner, scope);
        if (tokens[after].text == "{") {
            const auto bodyClose = MatchingClose(tokens, after, "{", "}", request.matchingDelimiters);
            ParseLocalScopes(request, after + 1, bodyClose, scope, function.name, owner.nameStart, owner.children);
        }
        for (auto& local : owner.children) output.push_back(std::move(local));
    }

    static Document ParseTokenDocument(const ParseRequest& request, const Document* primary,
                                       const bool callsOnly = false) {
        const auto& source = request.maskedSource;
        const auto& tokens = request.tokens;
        const auto& matchingDelimiters = request.matchingDelimiters;
        Document document;
        document.parsed = true;
        document.tolerant = true;

        Node root;
        root.kind = NodeKind::Script;
        if (!tokens.empty()) {
            root.hasRange = true;
            root.range = {tokens.front().start, tokens.back().end};
        }
        std::unordered_set<std::size_t> functionNameStarts;
        if (primary) {
            std::vector<const Node*> functions;
            CollectNodes(primary->roots, NodeKind::Function, functions);
            for (const auto* function : functions) {
                if (!function->hasName) continue;
                const auto nameIndex = FunctionNameTokenIndex(request, *function);
                if (nameIndex == tokens.size()) continue;
                functionNameStarts.insert(tokens[nameIndex].start);
                ParseFunctionLocals(request, *function, nameIndex, root.children);
            }
        } else {
            for (std::size_t nameIndex = 0; nameIndex + 1 < tokens.size(); ++nameIndex) {
                if (tokens[nameIndex].tokenClass != asTC_IDENTIFIER || tokens[nameIndex + 1].text != "(" ||
                    !HasReturnTypePrefix(tokens, nameIndex)) continue;
                const auto close = MatchingClose(tokens, nameIndex + 1, "(", ")", matchingDelimiters);
                if (close == tokens.size()) continue;
                const auto after = FunctionTerminatorAfterParameters(tokens, close);
                if (after == tokens.size()) continue;

                Node function;
                function.kind = NodeKind::Function;
                function.hasName = true;
                function.name = tokens[nameIndex].text;
                function.nameStart = tokens[nameIndex].start;
                function.hasRange = true;
                function.range.start = DeclarationStart(tokens, nameIndex);
                const auto bodyClose = tokens[after].text == "{"
                                           ? MatchingClose(tokens, after, "{", "}", matchingDelimiters)
                                           : tokens.size();
                function.range.end = tokens[after].text == "{"
                                         ? (bodyClose < tokens.size() ? tokens[bodyClose].end
                                                                      : source.size())
                                         : tokens[after].end;
                function.hasBodyRange = true;
                function.bodyRange.start = tokens[after].end;
                function.bodyRange.end = function.range.end;
                const ByteRange scope = {tokens[after].start, function.range.end};
                ParseParameters(request, nameIndex, function, scope);
                if (tokens[after].text == "{") {
                    const auto localEnd = bodyClose < tokens.size() ? bodyClose : tokens.size();
                    ParseLocalScopes(request, after + 1, localEnd, scope, function.name, function.nameStart,
                                     function.children);
                }
                functionNameStarts.insert(function.nameStart);
                root.children.push_back(std::move(function));
            }
        }

        if (!primary && !callsOnly) {
            for (std::size_t index = 0; index < tokens.size(); ++index) {
                if (tokens[index].text != "{") continue;
                const auto close = MatchingClose(tokens, index, "{", "}", matchingDelimiters);
                Node block;
                block.kind = NodeKind::StatementBlock;
                block.hasRange = true;
                block.range = {tokens[index].start, close < tokens.size() ? tokens[close].end : source.size()};
                block.hasBodyRange = true;
                block.bodyRange = {tokens[index].end, close < tokens.size() ? tokens[close].start : source.size()};
                root.children.push_back(std::move(block));
            }
        }

        for (std::size_t nameIndex = 0; nameIndex + 1 < tokens.size(); ++nameIndex) {
            if (tokens[nameIndex].tokenClass != asTC_IDENTIFIER || tokens[nameIndex + 1].text != "(") continue;
            if (functionNameStarts.contains(tokens[nameIndex].start)) continue;

            const auto open = nameIndex + 1;
            const auto close = MatchingClose(tokens, open, "(", ")", matchingDelimiters);
            const auto endIndex = close < tokens.size() ? close : tokens.size();
            Node call;
            call.kind = NodeKind::Call;
            call.hasName = true;
            call.name = tokens[nameIndex].text;
            call.nameStart = tokens[nameIndex].start;
            call.hasRange = true;
            call.range = {tokens[nameIndex].start,
                          close < tokens.size() ? tokens[close].end : source.size()};
            call.hasArgumentsRange = true;
            call.argumentsRange = {tokens[open].end,
                                   close < tokens.size() ? tokens[close].start : source.size()};

            auto argumentIndex = std::size_t{0};
            auto addArgument = [&](const std::size_t argumentStart, const std::size_t argumentEnd,
                                   const bool forceEmpty) {
                if (argumentStart < argumentEnd || forceEmpty) {
                    const auto emptyArgumentOffset = argumentStart > open + 1
                        ? tokens[argumentStart - 1].end
                        : tokens[open].end;
                    Node argument;
                    argument.kind = NodeKind::Argument;
                    argument.hasRange = true;
                    argument.range = {argumentStart < argumentEnd ? tokens[argumentStart].start : emptyArgumentOffset,
                                      argumentStart < argumentEnd ? tokens[argumentEnd - 1].end : emptyArgumentOffset};
                    call.children.push_back(std::move(argument));
                    ++argumentIndex;
                }
            };
            script_tokenizer::TopLevelSegmentOptions options;
            options.brackets = true;
            options.braces = true;
            options.clampUnmatchedClosers = true;
            options.skipMatchedGroups = true;
            options.unmatchedGroupsAreTopLevel = true;
            script_tokenizer::ForEachTopLevelSegment(
                tokens, open + 1, endIndex, ",", options,
                [&](const std::size_t begin, const std::size_t end, const bool hasSeparator) {
                    addArgument(begin, end, hasSeparator || argumentIndex > 0);
                }, script_tokenizer::AnyAngleOpen{}, [&](const std::size_t opening, std::size_t) {
                    return MatchingClose(tokens, opening, tokens[opening].text,
                                         ClosingDelimiter(tokens[opening].text), matchingDelimiters);
                });
            root.children.push_back(std::move(call));
        }

        ParseNamedScopes(request, root.children);
        if (!primary && !callsOnly) {
            std::size_t scopeIndex = 0;
            ParseVariableScopes(request, scopeIndex, root.children);
        }
        document.roots.push_back(std::move(root));
        return document;
    }

    Document TokenParser::Parse(const ParseRequest& request) const {
        return ParseTokenDocument(request, nullptr);
    }

    Document ParseWithFallback(const ParseRequest& request, const Parser& primary, const Parser& fallback) {
        auto document = primary.Parse(request);
        if (document.parsed && IsUsable(document, request.source.size())) return document;
        return fallback.Parse(request);
    }

    Document ParseDocument(const ParseRequest& request) {
        const TokenParser tokenParser;
#ifdef ANGELSCRIPT_LSP_ENABLE_PARSER_ADAPTER
        auto document = parser_adapter::EngineParser{}.Parse(request);
        if (!IsUsable(document, request.source.size())) return tokenParser.Parse(request);
        NormalizeCallRanges(document.roots, request);
        const auto tolerant = ParseTokenDocument(request, &document, true);
        MergeNodeFacts recovered;
        CollectMergeNodeFacts(tolerant.roots, recovered);
        MergeNodeFacts existing;
        CollectMergeNodeFacts(document.roots, existing);
        std::unordered_set<std::size_t> existingVariableStarts;
        existingVariableStarts.reserve(existing.variables.size() + recovered.variables.size());
        for (const auto* variable : existing.variables)
            if (variable->hasName) existingVariableStarts.insert(variable->nameStart);
        std::unordered_set<std::size_t> existingScopeStarts;
        const auto addExistingScopeStarts = [&](const std::vector<const Node*>& scopes) {
            for (const auto* scope : scopes)
                if (scope->hasName) existingScopeStarts.insert(scope->nameStart);
        };
        addExistingScopeStarts(existing.namespaces);
        addExistingScopeStarts(existing.classes);
        addExistingScopeStarts(existing.interfaces);
        addExistingScopeStarts(existing.enums);
        std::unordered_set<std::size_t> existingCallStarts;
        existingCallStarts.reserve(existing.calls.size() + recovered.calls.size());
        for (const auto* call : existing.calls)
            if (call->hasName) existingCallStarts.insert(call->nameStart);
        if (!document.roots.empty())
            document.roots.front().children.reserve(document.roots.front().children.size() + recovered.calls.size() +
                                                    recovered.namespaces.size() + recovered.classes.size() +
                                                    recovered.interfaces.size() + recovered.enums.size() +
                                                    recovered.variables.size());
        const auto appendMissingScopes = [&](const std::vector<const Node*>& scopes) {
            for (const auto* scope : scopes)
                if (scope->hasName && existingScopeStarts.insert(scope->nameStart).second)
                    document.roots.front().children.push_back(*scope);
        };
        appendMissingScopes(recovered.namespaces);
        appendMissingScopes(recovered.classes);
        appendMissingScopes(recovered.interfaces);
        appendMissingScopes(recovered.enums);
        for (const auto* local : recovered.variables)
            if (local->hasName && local->hasScopeRange && existingVariableStarts.insert(local->nameStart).second)
                document.roots.front().children.push_back(*local);
        std::unordered_map<std::size_t, const Node*> recoveredCallsByStart;
        recoveredCallsByStart.reserve(recovered.calls.size());
        for (const auto* call : recovered.calls)
            if (call->hasName) recoveredCallsByStart.try_emplace(call->nameStart, call);
        MergeCallArguments(document.roots, recoveredCallsByStart);
        for (const auto* call : recovered.calls)
            if (call->hasName && existingCallStarts.insert(call->nameStart).second)
                document.roots.front().children.push_back(*call);
        return document;
#else
        return tokenParser.Parse(request);
#endif
    }

    bool IsUsable(const Document& document, const std::size_t sourceSize) {
        return document.parsed && !document.roots.empty() && IsUsable(document.roots, sourceSize);
    }

    Document ParseTokens(const std::string& source, const std::vector<script_tokenizer::Token>& tokens,
                         const std::vector<std::size_t>& matchingDelimiters) {
        ParseRequest request{nullptr, source, "", tokens, source, matchingDelimiters};
        return TokenParser{}.Parse(request);
    }

    const Node* FindFunction(const Document& document, const std::size_t nameStart, const std::string& name) {
        const Node* result = nullptr;
        FindFunction(document.roots, nameStart, name, result);
        return result;
    }

    bool IsParameter(const Document& document, const Node& variable) {
        if (variable.kind != NodeKind::Variable || variable.ownerFunction.empty()) return false;
        const auto* function = FindFunction(document, variable.ownerFunctionStart, variable.ownerFunction);
        return function && function->hasBodyRange && variable.nameStart < function->bodyRange.start;
    }

    const Node* FunctionAt(const Document& document, const std::size_t offset) {
        const Node* result = nullptr;
        if (document.parsed) FindFunctionAt(document.roots, offset, result);
        return result;
    }

    const Node* FindCallAt(const Document& document, const std::size_t offset, std::size_t* activeArgument) {
        const Node* result = nullptr;
        if (document.parsed) FindNestedCallAt(document.roots, offset, result);
        if (result && activeArgument) {
            std::size_t index = 0;
            bool hasArguments = false;
            for (const auto& argument : result->children) {
                if (argument.kind != NodeKind::Argument) continue;
                hasArguments = true;
                if (offset <= argument.range.end) {
                    *activeArgument = index;
                    return result;
                }
                ++index;
            }
            *activeArgument = hasArguments ? index - 1 : 0;
        }
        return result;
    }

    std::vector<const Node*> NodesOfKind(const Document& document, const NodeKind kind) {
        std::vector<const Node*> result;
        if (document.parsed) CollectNodes(document.roots, kind, result);
        return result;
    }

    std::vector<const Node*> VariableDeclarations(const Document& document) {
        std::vector<const Node*> result;
        if (document.parsed) CollectVariableDeclarations(document.roots, false, result);
        return result;
    }

    std::vector<const Node*> LocalDeclarations(const Document& document) {
        std::vector<const Node*> result;
        if (document.parsed) CollectLocalDeclarations(document.roots, result);
        return result;
    }

    std::vector<ByteRange> FoldableRanges(const Document& document) {
        std::vector<ByteRange> result;
        if (document.parsed) CollectRanges(document.roots, NodeKind::StatementBlock, result);
        std::sort(result.begin(), result.end(), [](const ByteRange& left, const ByteRange& right) {
            return left.start < right.start || (left.start == right.start && left.end > right.end);
        });
        result.erase(std::unique(result.begin(), result.end(), [](const ByteRange& left, const ByteRange& right) {
            return left.start == right.start && left.end == right.end;
        }), result.end());
        return result;
    }

    std::vector<ByteRange> SelectionRangesAt(const Document& document, const std::size_t offset) {
        std::vector<ByteRange> result;
        std::function<void(const std::vector<Node>&)> collect = [&](const std::vector<Node>& nodes) {
            for (const auto& node : nodes) {
                if (node.hasRange && node.range.start <= offset && offset <= node.range.end &&
                    node.range.start < node.range.end)
                    result.push_back(node.range);
                collect(node.children);
            }
        };
        if (document.parsed) collect(document.roots);
        std::sort(result.begin(), result.end(), [](const ByteRange& left, const ByteRange& right) {
            const auto leftSize = left.end - left.start;
            const auto rightSize = right.end - right.start;
            return leftSize < rightSize || (leftSize == rightSize && left.start > right.start);
        });
        result.erase(std::unique(result.begin(), result.end(), [](const ByteRange& left, const ByteRange& right) {
            return left.start == right.start && left.end == right.end;
        }), result.end());
        return result;
    }
}