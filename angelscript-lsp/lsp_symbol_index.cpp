#include "lsp_symbol_index.h"
#include "string_utils.h"

namespace angelscript_lsp::symbol_index {
    namespace {
        std::string Lower(std::string value) {
            string_utils::LowercaseBytes(value);
            return value;
        }
    }

    void Index::Rebuild(const std::vector<std::string>& names) {
        exactNames_.clear();
        exactNames_.reserve(names.size());
        lowerNames_.clear();
        lowerNames_.reserve(names.size());
        for (std::size_t index = 0; index < names.size(); ++index) {
            exactNames_[names[index]].push_back(index);
            lowerNames_.push_back(Lower(names[index]));
        }
    }

    std::vector<std::size_t> Index::Candidates(const std::string_view query, const bool substring) const {
        std::vector<std::size_t> result;
        if (!substring) {
            const auto found = exactNames_.find(std::string(query));
            if (found != exactNames_.end()) result = found->second;
            return result;
        }

        const auto normalizedQuery = Lower(std::string(query));
        for (std::size_t index = 0; index < lowerNames_.size(); ++index)
            if (lowerNames_[index].find(normalizedQuery) != std::string::npos)
                result.push_back(index);
        return result;
    }
}