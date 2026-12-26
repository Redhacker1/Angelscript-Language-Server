#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace angelscript_lsp::path_utils {
    std::filesystem::path FromUtf8(std::string_view pathUtf8);
    std::optional<std::filesystem::path> TryAbsolute(const std::filesystem::path &path);
    std::optional<std::pair<std::filesystem::path, std::string>> AbsoluteKey(const std::filesystem::path &path);
    std::string Key(const std::filesystem::path &path);
    std::string Key(std::string_view pathUtf8);
    std::string ToUtf8(const std::filesystem::path &path);
    std::string PathFromUri(std::string uri);
    std::string UriFromPath(std::string path);
    std::string ReadFile(const std::filesystem::path &path);
    std::string ReadFile(std::string_view pathUtf8);
    bool IsDescendant(const std::filesystem::path &path, const std::filesystem::path &root);
}
