#include "lsp_protocol.h"

#include "analysis_json.h"
#include "jsonxx.h"
#include "string_utils.h"

#include <charconv>
#include <cctype>
#include <istream>
#include <limits>
#include <ostream>
#include <string_view>

namespace {
    constexpr std::size_t MaximumMessageSize = 64 * 1024 * 1024;

    std::string CompactJson(const jsonxx::Object &object) {
        const auto formatted = object.json();
        std::string result;
        result.reserve(formatted.size());
        bool quoted = false;
        bool escaped = false;
        for (const char character : formatted) {
            if (quoted) {
                result += character;
                if (escaped) escaped = false;
                else if (character == '\\') escaped = true;
                else if (character == '"') quoted = false;
            } else if (character == '"') {
                quoted = true;
                result += character;
            } else if (!std::isspace(static_cast<unsigned char>(character))) {
                result += character;
            }
        }
        return result;
    }

    jsonxx::Array StringArray(const std::initializer_list<std::string> &values) {
        jsonxx::Array result;
        for (const auto &value : values) result << jsonxx::Value(value);
        return result;
    }

    jsonxx::Object SemanticTokensProvider() {
        jsonxx::Object legend;
        legend << "tokenTypes" << jsonxx::Value(StringArray({
            "keyword", "type", "function", "variable", "property", "number", "string", "comment",
            "operator", "class", "interface", "struct", "enum", "enumMember", "parameter", "method",
            "namespace"
        }));
        legend << "tokenModifiers" << jsonxx::Value(StringArray({"nativeApi"}));

        jsonxx::Object provider;
        provider << "legend" << jsonxx::Value(legend);
        jsonxx::Object full;
        full << "delta" << jsonxx::Value(true);
        provider << "full" << jsonxx::Value(full);
        provider << "range" << jsonxx::Value(true);
        return provider;
    }

    jsonxx::Object ServerCapabilities(const std::string &positionEncoding) {
        jsonxx::Object completion;
        completion << "resolveProvider" << jsonxx::Value(true);
        completion << "triggerCharacters" << jsonxx::Value(StringArray({
            "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q",
            "r", "s", "t", "u", "v", "w", "x", "y", "z", "A", "B", "C", "D", "E", "F", "G", "H",
            "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y",
            "Z", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "_", ".", ":", "@"
        }));

        jsonxx::Object signatureHelp;
        signatureHelp << "triggerCharacters" << jsonxx::Value(StringArray({"(", ","}));
        signatureHelp << "retriggerCharacters" << jsonxx::Value(StringArray({","}));

        jsonxx::Object capabilities;
        capabilities << "positionEncoding" << jsonxx::Value(positionEncoding);
        capabilities << "textDocumentSync" << jsonxx::Value(2);
        capabilities << "completionProvider" << jsonxx::Value(completion);
        jsonxx::Object rename;
        rename << "prepareProvider" << jsonxx::Value(true);
        capabilities << "renameProvider" << jsonxx::Value(rename);
        capabilities << "hoverProvider" << jsonxx::Value(true);
        capabilities << "definitionProvider" << jsonxx::Value(true);
        capabilities << "declarationProvider" << jsonxx::Value(true);
        capabilities << "typeDefinitionProvider" << jsonxx::Value(true);
        capabilities << "implementationProvider" << jsonxx::Value(true);
        capabilities << "referencesProvider" << jsonxx::Value(true);
        capabilities << "documentHighlightProvider" << jsonxx::Value(true);
        capabilities << "signatureHelpProvider" << jsonxx::Value(signatureHelp);
        capabilities << "documentSymbolProvider" << jsonxx::Value(true);
        capabilities << "workspaceSymbolProvider" << jsonxx::Value(true);
        capabilities << "foldingRangeProvider" << jsonxx::Value(true);
        capabilities << "selectionRangeProvider" << jsonxx::Value(true);
        capabilities << "inlayHintProvider" << jsonxx::Value(true);
        capabilities << "documentFormattingProvider" << jsonxx::Value(true);
        capabilities << "documentRangeFormattingProvider" << jsonxx::Value(true);
        jsonxx::Object codeAction;
        codeAction << "codeActionKinds" << jsonxx::Value(StringArray({"quickfix"}));
        capabilities << "codeActionProvider" << jsonxx::Value(codeAction);
        jsonxx::Object documentLink;
        documentLink << "resolveProvider" << jsonxx::Value(false);
        capabilities << "documentLinkProvider" << jsonxx::Value(documentLink);
        capabilities << "callHierarchyProvider" << jsonxx::Value(true);
        capabilities << "typeHierarchyProvider" << jsonxx::Value(true);
        capabilities << "semanticTokensProvider" << jsonxx::Value(SemanticTokensProvider());
        return capabilities;
    }
}

namespace angelscript_lsp::lsp_protocol {
    bool ReadMessage(std::istream &input, std::string &payload) {
        std::string line;
        std::size_t length = 0;
        bool foundLength = false;
        bool headerComplete = false;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) {
                headerComplete = true;
                break;
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            auto name = line.substr(0, colon);
            angelscript_lsp::string_utils::LowercaseBytes(name);
            if (name != "content-length") continue;
            if (foundLength) return false;
            auto value = std::string_view(line).substr(colon + 1);
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
            if (value.empty()) return false;
            std::size_t parsedLength = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsedLength);
            if (error != std::errc{} || end != value.data() + value.size() || parsedLength > MaximumMessageSize)
                return false;
            length = parsedLength;
            foundLength = true;
        }
        if (!headerComplete || !foundLength || length > MaximumMessageSize) return false;
        payload.assign(length, '\0');
        if (length == 0) return true;
        input.read(payload.data(), static_cast<std::streamsize>(length));
        return static_cast<std::size_t>(input.gcount()) == length;
    }

    void WriteMessage(std::ostream &output, const std::string &payload) {
        output << "Content-Length: " << payload.size() << "\r\n\r\n" << payload << std::flush;
    }

    std::string Response(const std::string &idJson, const std::string &resultJson) {
        return analysis_json::JsonObjectBuilder().String("jsonrpc", "2.0").Raw("id", idJson).Raw("result", resultJson).Finish();
    }

    std::string Error(const std::string &idJson, const int code, const std::string &messageText) {
        const auto error = analysis_json::JsonObjectBuilder().Number("code", code).String("message", messageText).Finish();
        return analysis_json::JsonObjectBuilder().String("jsonrpc", "2.0").Raw("id", idJson).Raw("error", error).Finish();
    }

    std::string Notification(const std::string &method, const std::string &paramsJson) {
        return analysis_json::JsonObjectBuilder().String("jsonrpc", "2.0").String("method", method).Raw("params", paramsJson).Finish();
    }

    std::string InitializeResult(const std::string &positionEncoding) {
        jsonxx::Object serverInfo;
        serverInfo << "name" << jsonxx::Value("AngelScript Language Server");

        jsonxx::Object result;
        result << "capabilities" << jsonxx::Value(ServerCapabilities(positionEncoding));
        result << "serverInfo" << jsonxx::Value(serverInfo);
        return CompactJson(result);
    }
}
