#pragma once

#include "angelscript.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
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

inline std::size_t FindMatchingDelimiter(const std::vector<Token>& tokens, const std::size_t openingIndex,
                                         const std::size_t end, const std::string_view opening,
                                         const std::string_view closing,
                                         const std::vector<std::size_t>* matchingDelimiters = nullptr)
{
    const auto limit = std::min(end, tokens.size());
    if (openingIndex >= limit || tokens[openingIndex].text != opening)
        return limit;

    if (matchingDelimiters && matchingDelimiters->size() == tokens.size())
    {
        const auto matching = (*matchingDelimiters)[openingIndex];
        if (matching > openingIndex && matching < limit && tokens[matching].text == closing)
            return matching;
    }

    std::size_t depth = 1;
    for (auto index = openingIndex + 1; index < limit; ++index)
    {
        if (tokens[index].text == opening)
            ++depth;
        else if (tokens[index].text == closing && --depth == 0)
            return index;
    }
    return limit;
}

template<typename TokenRange>
auto LowerBoundByStart(TokenRange& tokens, const std::size_t byteOffset)
{
    return std::lower_bound(tokens.begin(), tokens.end(), byteOffset,
                            [](const auto& token, const std::size_t offset) {
                                return token.start < offset;
                            });
}

struct TopLevelSegmentOptions
{
    bool parentheses = true;
    bool brackets = false;
    bool braces = false;
    bool angleBrackets = false;
    bool doubleAngleCloser = false;
    bool clampUnmatchedClosers = false;
    bool skipMatchedGroups = false;
    bool unmatchedGroupsAreTopLevel = false;
};

using TopLevelCommaOptions = TopLevelSegmentOptions;

struct AnyAngleOpen
{
    bool operator()(std::size_t) const { return true; }
};

struct NoMatchingDelimiter
{
    std::size_t operator()(std::size_t, const std::size_t end) const { return end; }
};

template<typename TokenRange, typename OnSegment, typename IsAngleOpen = AnyAngleOpen,
         typename FindMatchingClose = NoMatchingDelimiter>
void ForEachTopLevelSegment(const TokenRange& tokens, std::size_t begin, const std::size_t end,
                            const std::string_view separator, const TopLevelSegmentOptions& options,
                            OnSegment onSegment, IsAngleOpen isAngleOpen = {},
                            FindMatchingClose findMatchingClose = {})
{
    const auto limit = std::min(end, tokens.size());
    begin = std::min(begin, limit);
    auto segmentBegin = begin;
    int parentheses = 0;
    int brackets = 0;
    int braces = 0;
    int angles = 0;
    for (auto index = begin; index < limit; ++index)
    {
        const auto& text = tokens[index].text;
        if (text == separator && parentheses == 0 && brackets == 0 && braces == 0 && angles == 0)
        {
            onSegment(segmentBegin, index, true);
            segmentBegin = index + 1;
            continue;
        }

        const bool groupOpen = (text == "(" && options.parentheses) ||
                                (text == "[" && options.brackets) ||
                                (text == "{" && options.braces);
        if (groupOpen && options.skipMatchedGroups)
        {
            const auto close = findMatchingClose(index, limit);
            if (close > index && close < limit)
            {
                index = close;
                continue;
            }
            if (options.unmatchedGroupsAreTopLevel)
                continue;
        }

        if (text == "(" && options.parentheses) ++parentheses;
        else if (text == ")" && options.parentheses)
            parentheses = options.clampUnmatchedClosers ? std::max(0, parentheses - 1) : parentheses - 1;
        else if (text == "[" && options.brackets) ++brackets;
        else if (text == "]" && options.brackets)
            brackets = options.clampUnmatchedClosers ? std::max(0, brackets - 1) : brackets - 1;
        else if (text == "{" && options.braces) ++braces;
        else if (text == "}" && options.braces)
            braces = options.clampUnmatchedClosers ? std::max(0, braces - 1) : braces - 1;
        else if (text == "<" && options.angleBrackets && isAngleOpen(index)) ++angles;
        else if (text == ">" && options.angleBrackets && angles > 0) --angles;
        else if (text == ">>" && options.angleBrackets && options.doubleAngleCloser && angles > 0)
            angles = std::max(0, angles - 2);
    }
    onSegment(segmentBegin, limit, false);
}

template<typename TokenRange, typename OnComma, typename IsAngleOpen = AnyAngleOpen,
         typename FindMatchingClose = NoMatchingDelimiter>
void ForEachTopLevelComma(const TokenRange& tokens, const std::size_t begin, const std::size_t end,
                          const TopLevelCommaOptions& options, OnComma onComma,
                          IsAngleOpen isAngleOpen = {}, FindMatchingClose findMatchingClose = {})
{
    ForEachTopLevelSegment(tokens, begin, end, ",", options,
                           [&](const std::size_t, const std::size_t separator, const bool hasSeparator) {
                               if (hasSeparator)
                                   onComma(separator);
                           }, isAngleOpen, findMatchingClose);
}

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
