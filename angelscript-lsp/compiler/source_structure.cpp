#include "source_structure.h"
#include "parser_adapter.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <utility>

namespace angelscript_lsp::source_structure {
    namespace {
        std::size_t MatchingClose(const std::vector<script_tokenizer::Token>& tokens, const std::size_t openingIndex,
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

        void NormalizeCallRanges(std::vector<Node>& nodes, const ParseRequest& request) {
            for (auto& node : nodes) {
                if (node.kind == NodeKind::Call && node.hasName) {
                    const auto name = std::lower_bound(request.tokens.begin(), request.tokens.end(), node.nameStart,
                        [](const script_tokenizer::Token& token, const std::size_t offset) {
                            return token.start < offset;
                        });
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

        void MergeCallArguments(std::vector<Node>& nodes, const std::vector<const Node*>& recoveredCalls) {
            for (auto& node : nodes) {
                if (node.kind == NodeKind::Call && node.hasName &&
                    std::none_of(node.children.begin(), node.children.end(), [](const Node& child) {
                        return child.kind == NodeKind::Argument;
                    })) {
                    const auto recovered = std::find_if(recoveredCalls.begin(), recoveredCalls.end(), [&](const Node* call) {
                        return call->hasName && call->nameStart == node.nameStart && call->name == node.name;
                    });
                    if (recovered != recoveredCalls.end())
                        for (const auto& child : (*recovered)->children)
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

        void CollectRanges(const std::vector<Node>& nodes, const NodeKind kind, std::vector<ByteRange>& result) {
            for (const auto& node : nodes) {
                if (node.kind == kind && node.hasRange && node.range.start < node.range.end)
                    result.push_back(node.range);
                CollectRanges(node.children, kind, result);
            }
        }

        bool Identifier(const script_tokenizer::Token& token) {
            return token.tokenClass == asTC_IDENTIFIER && !token.text.empty() &&
                   (std::isalpha(static_cast<unsigned char>(token.text.front())) || token.text.front() == '_');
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
                Node variable;
                variable.kind = NodeKind::Variable;
                variable.hasName = true;
                variable.name = tokens[name].text;
                variable.nameStart = tokens[name].start;
                variable.hasRange = true;
                variable.range = {tokens[name].start, tokens[name].end};
                variable.type = type;
                if (scope) {
                    variable.hasScopeRange = true;
                    variable.scopeRange = *scope;
                    variable.ownerFunction = ownerFunction ? *ownerFunction : std::string{};
                }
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
                            const auto close = MatchingClose(tokens, index, text, text == "(" ? ")" : text == "[" ? "]" : "}",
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
                            tokens[index].text == "(" ? ")" : "]", request.matchingDelimiters);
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
                        tokens[begin].text == "(" ? ")" : "]", request.matchingDelimiters);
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
            std::size_t parameterStart = open + 1;
            std::size_t cursor = parameterStart;
            int angleDepth = 0;
            auto appendParameter = [&](const std::size_t end) {
                auto parameterEnd = end;
                for (auto index = parameterStart; index < end; ++index)
                    if (tokens[index].text == "=") { parameterEnd = index; break; }
                const auto parameterName = TypeEnd(tokens, parameterStart);
                if (parameterName >= parameterEnd || !Identifier(tokens[parameterName])) return;
                Node parameter;
                parameter.kind = NodeKind::Variable;
                parameter.hasName = true;
                parameter.name = tokens[parameterName].text;
                parameter.nameStart = tokens[parameterName].start;
                parameter.hasRange = true;
                parameter.range = {tokens[parameterName].start, tokens[parameterName].end};
                parameter.type = request.source.substr(tokens[parameterStart].start,
                    tokens[parameterName - 1].end - tokens[parameterStart].start);
                parameter.hasDeclarationRange = true;
                parameter.declarationRange = {tokens[parameterStart].start, tokens[end - 1].end};
                parameter.hasScopeRange = true;
                parameter.scopeRange = scope;
                parameter.ownerFunction = function.name;
                parameter.ownerFunctionStart = function.nameStart;
                function.children.push_back(std::move(parameter));
            };
            for (; cursor <= close; ++cursor) {
                const bool atEnd = cursor == close;
                if (!atEnd && tokens[cursor].text == "<") ++angleDepth;
                else if (!atEnd && tokens[cursor].text == ">" && angleDepth > 0) --angleDepth;
                const bool comma = !atEnd && tokens[cursor].text == "," && angleDepth == 0;
                if (atEnd || comma) {
                    if (parameterStart < cursor) appendParameter(cursor);
                    parameterStart = cursor + 1;
                } else if (tokens[cursor].text == "(" || tokens[cursor].text == "[" || tokens[cursor].text == "{") {
                    const auto closeText = tokens[cursor].text == "(" ? ")" : tokens[cursor].text == "[" ? "]" : "}";
                    const auto nestedClose = MatchingClose(tokens, cursor, tokens[cursor].text, closeText,
                                                           request.matchingDelimiters);
                    if (nestedClose < close) cursor = nestedClose;
                }
            }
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

        bool IsUsable(const std::vector<Node>& nodes, const std::size_t sourceSize) {
            for (const auto& node : nodes) {
                if (node.hasRange && (node.range.start > node.range.end || node.range.end > sourceSize)) return false;
                if (node.hasDeclarationRange && (node.declarationRange.start > node.nameStart ||
                    node.declarationRange.end > sourceSize || node.nameStart > node.declarationRange.end ||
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
                if (node.hasBodyRange && (node.bodyRange.start > node.bodyRange.end ||
                                          node.bodyRange.end > sourceSize))
                    return false;
                if (node.hasScopeRange && (node.scopeRange.start > node.scopeRange.end ||
                                           node.scopeRange.end > sourceSize))
                    return false;
                if (node.hasArgumentsRange && (node.argumentsRange.start > node.argumentsRange.end ||
                                               node.argumentsRange.end > sourceSize))
                    return false;
                if (!IsUsable(node.children, sourceSize)) return false;
            }
            return true;
        }
    }

    Document TokenParser::Parse(const ParseRequest& request) const {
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
        for (std::size_t nameIndex = 0; nameIndex + 1 < tokens.size(); ++nameIndex) {
            if (tokens[nameIndex].tokenClass != asTC_IDENTIFIER || tokens[nameIndex + 1].text != "(" ||
                !HasReturnTypePrefix(tokens, nameIndex)) continue;
            const auto close = MatchingClose(tokens, nameIndex + 1, "(", ")", matchingDelimiters);
            if (close == tokens.size()) continue;
            auto after = close + 1;
            while (after < tokens.size() && (tokens[after].text == "const" || tokens[after].text == "override" ||
                                             tokens[after].text == "final"))
                ++after;
            if (after >= tokens.size() || (tokens[after].text != "{" && tokens[after].text != ";")) continue;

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
            root.children.push_back(std::move(function));
        }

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

        for (std::size_t nameIndex = 0; nameIndex + 1 < tokens.size(); ++nameIndex) {
            if (tokens[nameIndex].tokenClass != asTC_IDENTIFIER || tokens[nameIndex + 1].text != "(") continue;
            const auto isDeclaration = std::any_of(root.children.begin(), root.children.end(), [&](const Node& node) {
                return node.kind == NodeKind::Function && node.nameStart == tokens[nameIndex].start;
            });
            if (isDeclaration) continue;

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

            auto argumentStart = open + 1;
            auto emptyArgumentOffset = tokens[open].end;
            auto argumentIndex = std::size_t{0};
            auto addArgument = [&](const std::size_t argumentEnd, const bool forceEmpty) {
                if (argumentStart < argumentEnd || forceEmpty) {
                    Node argument;
                    argument.kind = NodeKind::Argument;
                    argument.hasRange = true;
                    argument.range = {argumentStart < argumentEnd ? tokens[argumentStart].start : emptyArgumentOffset,
                                      argumentStart < argumentEnd ? tokens[argumentEnd - 1].end : emptyArgumentOffset};
                    call.children.push_back(std::move(argument));
                    ++argumentIndex;
                }
            };
            for (auto cursor = open + 1; cursor < endIndex; ++cursor) {
                const auto& text = tokens[cursor].text;
                if (text == "(" || text == "[" || text == "{") {
                    const auto closeText = text == "(" ? ")" : text == "[" ? "]" : "}";
                    const auto nestedClose = MatchingClose(tokens, cursor, text, closeText, matchingDelimiters);
                    if (nestedClose < endIndex) cursor = nestedClose;
                } else if (text == ",") {
                    addArgument(cursor, true);
                    argumentStart = cursor + 1;
                    emptyArgumentOffset = tokens[cursor].end;
                }
            }
            addArgument(endIndex, argumentIndex > 0);
            root.children.push_back(std::move(call));
        }

        ParseNamedScopes(request, root.children);
        std::size_t scopeIndex = 0;
        ParseVariableScopes(request, scopeIndex, root.children);
        document.roots.push_back(std::move(root));
        return document;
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
        const auto tolerant = tokenParser.Parse(request);
        std::vector<const Node*> recoveredCalls;
        CollectNodes(tolerant.roots, NodeKind::Call, recoveredCalls);
        MergeCallArguments(document.roots, recoveredCalls);
        for (const auto kind : {NodeKind::StatementBlock, NodeKind::Call, NodeKind::Namespace, NodeKind::Class,
                                NodeKind::Interface, NodeKind::Enum}) {
            std::vector<const Node*> existing;
            std::vector<const Node*> recovered;
            struct NodeIdentity {
                std::size_t start;
                std::size_t end;
                std::string name;
            };
            std::vector<NodeIdentity> identities;
            CollectNodes(document.roots, kind, existing);
            CollectNodes(tolerant.roots, kind, recovered);
            for (const auto* node : existing)
                identities.push_back({node->range.start, node->range.end, node->name});
            for (const auto* candidate : recovered) {
                const auto duplicate = std::any_of(identities.begin(), identities.end(), [&](const NodeIdentity& node) {
                    return node.start == candidate->range.start && node.end == candidate->range.end &&
                           node.name == candidate->name;
                });
                if (!duplicate) {
                    document.roots.front().children.push_back(*candidate);
                    identities.push_back({candidate->range.start, candidate->range.end, candidate->name});
                }
            }
        }
        std::vector<std::size_t> existingLocalStarts;
        for (const auto* existing : LocalDeclarations(document)) existingLocalStarts.push_back(existing->nameStart);
        for (const auto* candidate : LocalDeclarations(tolerant)) {
            if (std::find(existingLocalStarts.begin(), existingLocalStarts.end(), candidate->nameStart) ==
                existingLocalStarts.end()) {
                document.roots.front().children.push_back(*candidate);
                existingLocalStarts.push_back(candidate->nameStart);
            }
        }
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

    const Node* FunctionAt(const Document& document, const std::size_t offset) {
        std::vector<const Node*> functions;
        if (document.parsed) CollectNodes(document.roots, NodeKind::Function, functions);
        const Node* result = nullptr;
        for (const auto* function : functions) {
            if (!function->hasBodyRange || function->bodyRange.start >= function->bodyRange.end ||
                offset < function->bodyRange.start || offset >= function->bodyRange.end)
                continue;
            if (!result || function->bodyRange.end - function->bodyRange.start <
                           result->bodyRange.end - result->bodyRange.start)
                result = function;
        }
        return result;
    }

    const Node* FindCallAt(const Document& document, const std::size_t offset, std::size_t* activeArgument) {
        std::vector<const Node*> calls;
        CollectNodes(document.roots, NodeKind::Call, calls);
        const Node* result = nullptr;
        for (const auto* call : calls) {
            if (!call->hasArgumentsRange || offset < call->argumentsRange.start || offset > call->argumentsRange.end)
                continue;
            if (!result || call->range.end - call->range.start < result->range.end - result->range.start)
                result = call;
        }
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
        std::function<void(const std::vector<Node>&)> collect = [&](const std::vector<Node>& nodes) {
            for (const auto& node : nodes) {
                if (node.kind == NodeKind::Variable && node.hasName && node.hasScopeRange)
                    result.push_back(&node);
                collect(node.children);
            }
        };
        if (document.parsed) collect(document.roots);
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