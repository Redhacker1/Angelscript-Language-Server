#pragma once

#include "angelscript.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <vector>

namespace script_tokenizer
{
struct Token
{
    std::string text;
    std::size_t start;
    std::size_t end;
    asETokenClass tokenClass = asTC_UNKNOWN;
};

inline std::vector<Token> Tokenize(const asIScriptEngine& engine, const std::string& code,
                                   std::string* masked = nullptr, const bool maskQuotedValues = true)
{
    if (masked)
        *masked = code;
    std::vector<Token> tokens;
    for (std::size_t offset = 0; offset < code.size();)
    {
        if (std::isspace(static_cast<unsigned char>(code[offset])))
        {
            ++offset;
            continue;
        }
        if (code[offset] == ':' && offset + 1 < code.size() && code[offset + 1] == ':')
        {
            tokens.push_back({"::", offset, offset + 2});
            offset += 2;
            continue;
        }

        asUINT tokenLength = 0;
        const auto tokenClass = engine.ParseToken(code.data() + offset, code.size() - offset, &tokenLength);
        if (!tokenLength)
            throw std::runtime_error("AngelScript returned a zero-length token.");
        const auto end = std::min(offset + tokenLength, code.size());
        if (const bool quotedValue = tokenClass == asTC_VALUE && (code[offset] == '\'' || code[offset] == '"'); tokenClass == asTC_COMMENT || quotedValue)
        {
            if (masked && (tokenClass == asTC_COMMENT || maskQuotedValues))
                for (auto index = offset; index < end; ++index)
                    if (code[index] != '\n' && code[index] != '\r')
                        (*masked)[index] = ' ';
            offset = end;
            continue;
        }
        if (tokenClass == asTC_IDENTIFIER || tokenClass == asTC_KEYWORD || tokenClass == asTC_VALUE)
        {
            tokens.push_back({.text = code.substr(offset, end - offset), .start = offset, .end = end, .tokenClass = tokenClass});
            offset = end;
            continue;
        }

        while (offset < end)
        {
            if (!std::isspace(static_cast<unsigned char>(code[offset])))
                tokens.push_back({code.substr(offset, 1), offset, offset + 1, tokenClass});
            ++offset;
        }
    }
    return tokens;
}
}
