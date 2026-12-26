#pragma once

#include "compiler/source_index.h"

#include <filesystem>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace angelscript_lsp::document_store {
    struct ReceiverDeclaration {
        std::string name;
        std::string type;
        std::string elementType;
        std::string displayType;
        std::size_t start = 0;
        std::size_t scopeEnd = 0;
        int functionRow = 0;
        std::string functionName;
    };

    struct SourceIndex : source_index::Index {
        std::vector<ReceiverDeclaration> declarations;
    };

    struct Document {
        std::string uri;
        std::string path;
        std::string text;
        int version = 0;
        mutable std::shared_ptr<const SourceIndex> sourceIndex;
        std::uint64_t revision = 0;
        mutable std::uint64_t sourceIndexRevision = 0;
        std::string pathKey;
    };

    class Store {
    public:
        using Documents = std::map<std::string, Document>;
        using iterator = Documents::iterator;
        using const_iterator = Documents::const_iterator;
        using IndexBuilder = std::function<std::shared_ptr<const SourceIndex>(const std::string&)>;

        iterator begin() noexcept;
        const_iterator begin() const noexcept;
        iterator end() noexcept;
        const_iterator end() const noexcept;
        iterator find(const std::string& uri);
        const_iterator find(const std::string& uri) const;
        Document& operator[](const std::string& uri);
        std::size_t erase(const std::string& uri);
        std::size_t size() const noexcept;

        std::shared_ptr<const SourceIndex> SharedSourceIndex(const Document& document,
                                                             const IndexBuilder& build) const;
        std::shared_ptr<const SourceIndex> SourceIndexForPath(const std::string& path,
                                                              const IndexBuilder& build) const;

    private:
        struct CachedSourceIndex {
            std::filesystem::file_time_type writeTime;
            std::uintmax_t size = 0;
            std::shared_ptr<const SourceIndex> index;
        };

        Documents documents_;
        mutable std::map<std::string, CachedSourceIndex> sourceIndexCache_;
    };
}