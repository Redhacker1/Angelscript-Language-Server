#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace angelscript_lsp::symbol_index {
    class Index {
    public:
        void Rebuild(const std::vector<std::string>& names);
        std::vector<std::size_t> Candidates(std::string_view query, bool substring = false) const;

    private:
        std::unordered_map<std::string, std::vector<std::size_t>> exactNames_;
        std::vector<std::string> lowerNames_;
    };
}