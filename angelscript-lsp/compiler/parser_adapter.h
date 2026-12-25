#ifndef ANGELSCRIPT_LSP_PARSER_ADAPTER_H
#define ANGELSCRIPT_LSP_PARSER_ADAPTER_H

#include "source_structure.h"

#include <angelscript.h>

#include <optional>
#include <string>

namespace angelscript_lsp::parser_adapter {
    using source_structure::ByteRange;
    using source_structure::Document;
    using source_structure::Node;
    using source_structure::NodeKind;

    class EngineParser final : public source_structure::Parser {
    public:
        Document Parse(const source_structure::ParseRequest& request) const override;
    };

    Document ParseDocument(const asIScriptEngine& engine, const std::string& source, const std::string& sectionName);
    std::optional<ByteRange> FindFunctionRange(const Document& document, std::size_t nameStart,
                                               const std::string& name);
}

#endif