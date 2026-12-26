#pragma once

#include "analysis.h"
#include "angelscript.h"

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct AnalysisMessage
{
    asEMsgType type = asMSGTYPE_ERROR;
    std::string section;
    std::string message;
    int row = 0;
    int col = 0;
};

class AnalysisEngine final
{
public:
    AnalysisEngine();
    ~AnalysisEngine();

    AnalysisEngine(const AnalysisEngine&) = delete;
    AnalysisEngine& operator=(const AnalysisEngine&) = delete;

    asIScriptEngine* engine = nullptr;
    mutable bool captureMessages = false;
    mutable std::vector<AnalysisMessage> messages;

    void ClearMessages() const;
    void* AllocateNativeApiPropertyStorage(std::size_t size);
    void Reset();
    bool HasNativeApiRegistrationStarted() const;
    void MarkNativeApiRegistrationStarted();
    bool NativeApiCacheMatches(const std::vector<std::pair<std::string, std::string>>& key) const;
    const std::set<std::string>& CachedNativeInterfaces() const;
    const std::vector<AnalysisSymbol>& CachedNativeSymbols() const;
    void CacheNativeApi(std::vector<std::pair<std::string, std::string>> key,
                        std::set<std::string> nativeInterfaces,
                        std::vector<AnalysisSymbol> nativeSymbols);

private:
    void CreateEngine();
    void ReleaseEngine();
    static void MessageCallback(const asSMessageInfo* message, void* parameter);
    std::vector<std::unique_ptr<std::byte[]>> nativeApiPropertyStorage;
    bool nativeApiRegistrationStarted = false;
    bool nativeApiCached = false;
    std::vector<std::pair<std::string, std::string>> nativeApiCacheKey;
    std::set<std::string> nativeInterfaces;
    std::vector<AnalysisSymbol> nativeSymbols;
};
