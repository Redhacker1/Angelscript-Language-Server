#ifndef ANGELSCRIPT_LSP_SOURCE_STRUCTURE_H
#define ANGELSCRIPT_LSP_SOURCE_STRUCTURE_H

#include "script_tokenizer.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

class asIScriptEngine;

namespace angelscript_lsp::source_structure {
    enum class NodeKind {
        Other,
        Script,
        Function,
        StatementBlock,
        Declaration,
        Variable,
        Call,
        Argument,
        Class,
        Interface,
        Enum,
        Namespace,
        VirtualProperty
    };

    struct ByteRange {
        std::size_t start = 0;
        std::size_t end = 0;
    };

    struct Node {
        NodeKind kind = NodeKind::Other;
        bool hasRange = false;
        ByteRange range;
        bool hasDeclarationRange = false;
        ByteRange declarationRange;
        bool hasBodyRange = false;
        ByteRange bodyRange;
        bool hasArgumentsRange = false;
        ByteRange argumentsRange;
        bool hasScopeRange = false;
        ByteRange scopeRange;
        bool hasName = false;
        std::string name;
        std::string type;
        std::size_t nameStart = 0;
        std::size_t ownerFunctionStart = 0;
        std::string ownerFunction;
        std::vector<Node> children;
    };

    Node MakeNamedVariable(std::string_view name, ByteRange nameRange, std::string_view type);
    void SetLocalOwnership(Node& variable, ByteRange scope, std::string_view ownerFunction);

    struct Document {
        bool parsed = false;
        bool tolerant = false;
        std::vector<Node> roots;
    };

    struct ParseRequest {
        const asIScriptEngine* engine = nullptr;
        const std::string& source;
        const std::string& sectionName;
        const std::vector<script_tokenizer::Token>& tokens;
        const std::string& maskedSource;
        const std::vector<std::size_t>& matchingDelimiters;
    };

    class Parser {
    public:
        virtual ~Parser() = default;
        virtual Document Parse(const ParseRequest& request) const = 0;
    };

    class TokenParser final : public Parser {
    public:
        Document Parse(const ParseRequest& request) const override;
    };

    Document ParseWithFallback(const ParseRequest& request, const Parser& primary, const Parser& fallback);
    Document ParseDocument(const ParseRequest& request);
    bool IsUsable(const Document& document, std::size_t sourceSize);
    Document ParseTokens(const std::string& source, const std::vector<script_tokenizer::Token>& tokens,
                         const std::vector<std::size_t>& matchingDelimiters);
    const Node* FindFunction(const Document& document, std::size_t nameStart, const std::string& name);
    bool IsParameter(const Document& document, const Node& variable);
    const Node* FunctionAt(const Document& document, std::size_t offset);
    const Node* FindCallAt(const Document& document, std::size_t offset, std::size_t* activeArgument = nullptr);
    std::vector<const Node*> NodesOfKind(const Document& document, NodeKind kind);
    std::vector<const Node*> VariableDeclarations(const Document& document);
    std::vector<const Node*> LocalDeclarations(const Document& document);
    std::vector<ByteRange> FoldableRanges(const Document& document);
    std::vector<ByteRange> SelectionRangesAt(const Document& document, std::size_t offset);
}

#endif