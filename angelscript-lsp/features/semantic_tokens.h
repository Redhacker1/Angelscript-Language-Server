#pragma once

#include "analysis.h"
#include "compiler/source_index.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace angelscript_lsp::features::semantic_tokens {
    struct Access {
        bool qualified = false;
        bool namespaceAccess = false;
        std::string owner;
    };

    struct Candidate {
        const AnalysisSymbol* symbol = nullptr;
        bool sourceIndexed = false;
        std::string path;
        std::string pathKey;
    };

    struct Resolver {
        std::function<Access(std::size_t)> receiverAt;
        std::function<std::vector<Candidate>(const std::string&, const Access&, const std::string&)>
            qualifiedSymbols;
        std::function<std::vector<Candidate>(const std::string&, const std::string&, const std::string&)>
            findSymbols;
        std::function<Candidate(const std::string&, const std::string&)> resolveClassSymbol;
        std::function<std::string(std::size_t)> enclosingClassAt;
        std::function<bool(const std::string&)> isNamespace;
    };

    std::vector<int> Compute(const source_index::Index& sourceIndex, const std::string& documentPath,
                             const std::string& documentPathKey,
                             const std::optional<std::pair<source_index::Position, source_index::Position>>& range,
                             const Resolver& resolver);

    class SnapshotStore {
    public:
        std::string Full(const std::vector<int>& data) const;
        std::string Delta(const std::string& previousId, const std::vector<int>& newData) const;

    private:
        std::string Store(const std::vector<int>& data) const;

        mutable std::uint64_t resultId_ = 0;
        mutable std::map<std::string, std::vector<int>> snapshots_;
        mutable std::deque<std::string> snapshotOrder_;
    };

    std::string RangeResponse(const std::vector<int>& data);
}
