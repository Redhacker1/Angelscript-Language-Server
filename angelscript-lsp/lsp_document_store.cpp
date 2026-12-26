#include "lsp_document_store.h"

#include "path_utils.h"

namespace angelscript_lsp::document_store {
    Store::iterator Store::begin() noexcept { return documents_.begin(); }
    Store::const_iterator Store::begin() const noexcept { return documents_.begin(); }
    Store::iterator Store::end() noexcept { return documents_.end(); }
    Store::const_iterator Store::end() const noexcept { return documents_.end(); }
    Store::iterator Store::find(const std::string& uri) { return documents_.find(uri); }
    Store::const_iterator Store::find(const std::string& uri) const { return documents_.find(uri); }
    Document& Store::operator[](const std::string& uri) { return documents_[uri]; }
    std::size_t Store::erase(const std::string& uri) { return documents_.erase(uri); }
    std::size_t Store::size() const noexcept { return documents_.size(); }

    std::shared_ptr<const SourceIndex> Store::SharedSourceIndex(const Document& document,
                                                                const IndexBuilder& build) const {
        if (!document.sourceIndex || document.sourceIndexRevision != document.revision) {
            document.sourceIndex = build(document.text);
            document.sourceIndexRevision = document.revision;
        }
        return document.sourceIndex;
    }

    std::shared_ptr<const SourceIndex> Store::SourceIndexForPath(const std::string& path,
                                                                 const IndexBuilder& build) const {
        const auto normalizedPath = path_utils::Key(std::filesystem::path(path));
        for (const auto& [uri, document] : documents_) {
            (void)uri;
            const auto documentPath = document.pathKey.empty()
                                          ? path_utils::Key(std::filesystem::path(document.path))
                                          : document.pathKey;
            if (documentPath == normalizedPath)
                return SharedSourceIndex(document, build);
        }

        std::error_code error;
        const auto writeTime = std::filesystem::last_write_time(path, error);
        if (error) return {};
        const auto size = std::filesystem::file_size(path, error);
        if (error) return {};
        if (const auto cached = sourceIndexCache_.find(normalizedPath); cached != sourceIndexCache_.end() &&
            cached->second.writeTime == writeTime && cached->second.size == size)
            return cached->second.index;

        auto source = path_utils::ReadFile(path_utils::FromUtf8(path));
        if (source.size() != size) return {};
        auto index = build(source);
        sourceIndexCache_[normalizedPath] = {writeTime, size, index};
        return index;
    }
}