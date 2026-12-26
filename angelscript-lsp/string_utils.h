#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace angelscript_lsp::string_utils {
    inline bool IsIdentifierStart(const char value) {
        const auto character = static_cast<unsigned char>(value);
        return std::isalpha(character) || value == '_';
    }

    inline bool IsIdentifierPart(const char value) {
        const auto character = static_cast<unsigned char>(value);
        return std::isalnum(character) || value == '_';
    }

    inline bool HasIdentifierStart(const std::string_view value) {
        return !value.empty() && IsIdentifierStart(value.front());
    }

    inline std::string_view TrimView(std::string_view value) {
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
            value.remove_prefix(1);
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
            value.remove_suffix(1);
        return value;
    }

    inline std::string Trim(const std::string_view value) {
        return std::string(TrimView(value));
    }

    inline void LowercaseBytes(std::string &value) {
        for (char &character : value)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    inline std::string Lowered(std::string value) {
        LowercaseBytes(value);
        return value;
    }

    inline std::string JoinNamespace(const std::string_view nameSpace, const std::string_view name) {
        if (nameSpace.empty()) return std::string(name);
        std::string result(nameSpace);
        result += "::";
        result += name;
        return result;
    }
}