#include "path_utils.h"
#include "string_utils.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

namespace angelscript_lsp::path_utils {
    std::filesystem::path FromUtf8(const std::string_view pathUtf8) {
        std::u8string value;
        value.reserve(pathUtf8.size());
        for (const unsigned char character : pathUtf8)
            value.push_back(static_cast<char8_t>(character));
        return std::filesystem::path(value);
    }

    std::optional<std::filesystem::path> TryAbsolute(const std::filesystem::path &path) {
        std::error_code error;
        auto absolute = std::filesystem::absolute(path, error);
        if (error) return std::nullopt;
        return absolute.lexically_normal();
    }

    std::optional<std::pair<std::filesystem::path, std::string>> AbsoluteKey(const std::filesystem::path &path) {
        auto absolute = TryAbsolute(path);
        if (!absolute) return std::nullopt;
        return std::pair{*absolute, Key(*absolute)};
    }

    std::string Key(const std::filesystem::path &path) {
        const auto normalized = path.lexically_normal().u8string();
        std::string key(reinterpret_cast<const char *>(normalized.data()), normalized.size());
#ifdef _WIN32
        angelscript_lsp::string_utils::LowercaseBytes(key);
#endif
        return key;
    }

    std::string Key(const std::string_view pathUtf8) {
        return Key(FromUtf8(pathUtf8));
    }

    std::string ToUtf8(const std::filesystem::path &path) {
        const auto value = path.u8string();
        return {reinterpret_cast<const char *>(value.data()), value.size()};
    }

    namespace {
        std::string PercentDecode(const std::string &value) {
            std::string result;
            result.reserve(value.size());
            for (std::size_t index = 0; index < value.size(); ++index) {
                if (value[index] == '%' && index + 2 < value.size()) {
                    auto hex = [](const char character) -> int {
                        if (character >= '0' && character <= '9') return character - '0';
                        if (character >= 'a' && character <= 'f') return character - 'a' + 10;
                        if (character >= 'A' && character <= 'F') return character - 'A' + 10;
                        return -1;
                    };
                    const int high = hex(value[index + 1]);
                    const int low = hex(value[index + 2]);
                    if (high >= 0 && low >= 0) {
                        result.push_back(static_cast<char>((high << 4) | low));
                        index += 2;
                        continue;
                    }
                }
                result.push_back(value[index]);
            }
            return result;
        }
    }

    std::string PathFromUri(std::string uri) {
        constexpr char prefix[] = "file://";
        if (uri.compare(0, sizeof(prefix) - 1, prefix) == 0)
            uri.erase(0, sizeof(prefix) - 1);
        uri = PercentDecode(uri);
#ifdef _WIN32
        std::replace(uri.begin(), uri.end(), '/', '\\');
        if (uri.size() >= 3 && uri[0] == '\\' && std::isalpha(static_cast<unsigned char>(uri[1])) && uri[2] == ':')
            uri.erase(uri.begin());
#else
        if (uri.empty() || uri.front() != '/')
            uri.insert(uri.begin(), '/');
#endif
        return std::filesystem::path(uri).lexically_normal().string();
    }

    std::string UriFromPath(std::string path) {
        std::ranges::replace(path, '\\', '/');
#ifdef _WIN32
        if (path.size() >= 2 && path[1] == ':')
            path.insert(path.begin(), '/');
        else if (path.empty() || path.front() != '/')
            path.insert(path.begin(), '/');
#else
        if (path.empty() || path.front() != '/')
            path.insert(path.begin(), '/');
#endif
        std::ostringstream uri;
        uri << "file://";
        constexpr char hex[] = "0123456789ABCDEF";
        for (const unsigned char character: path) {
            if (std::isalnum(character) || character == '/' || character == ':' || character == '-' || character == '_' ||
                character == '.' || character == '~')
                uri << static_cast<char>(character);
            else
                uri << '%' << hex[character >> 4] << hex[character & 15];
        }
        return uri.str();
    }

    std::string ReadFile(const std::filesystem::path &path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) return {};
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    std::string ReadFile(const std::string_view pathUtf8) {
        return ReadFile(FromUtf8(pathUtf8));
    }

    bool IsDescendant(const std::filesystem::path &path, const std::filesystem::path &root) {
        std::string child = Key(path);
        std::string parent = Key(root);
        std::ranges::replace(child, '\\', '/');
        std::ranges::replace(parent, '\\', '/');
        while (child.size() > 1 && child.back() == '/') child.pop_back();
        while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
        if (parent.empty()) return false;
        if (parent.back() != '/') parent += '/';
        return child.starts_with(parent);
    }
}
