#pragma once

#include <iosfwd>
#include <string>

namespace angelscript_lsp::lsp_protocol {
    bool ReadMessage(std::istream &input, std::string &payload);
    void WriteMessage(std::ostream &output, const std::string &payload);

    std::string Response(const std::string &idJson, const std::string &resultJson);
    std::string Error(const std::string &idJson, int code, const std::string &message);
    std::string Notification(const std::string &method, const std::string &paramsJson);
    std::string InitializeResult(const std::string &positionEncoding);
}
