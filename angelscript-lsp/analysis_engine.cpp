#include "analysis_engine.h"

#include <cstring>
#include <stdexcept>

AnalysisEngine::AnalysisEngine()
{
    CreateEngine();
}

void AnalysisEngine::CreateEngine()
{
    engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    if (!engine)
        throw std::runtime_error("Could not create the AngelScript analysis engine.");
    if (engine->SetMessageCallback(asFUNCTION(MessageCallback), this, asCALL_CDECL) < 0)
    {
        ReleaseEngine();
        throw std::runtime_error("Could not install the AngelScript message callback.");
    }
}

AnalysisEngine::~AnalysisEngine()
{
    ReleaseEngine();
}

void AnalysisEngine::ReleaseEngine()
{
    if (engine)
    {
        engine->Release();
        engine = nullptr;
    }
}

void AnalysisEngine::ClearMessages() const
{
    messages.clear();
}

void AnalysisEngine::Reset()
{
    ReleaseEngine();
    nativeApiPropertyStorage.clear();
    messages.clear();
    captureMessages = false;
    nativeApiRegistrationStarted = false;
    nativeApiCached = false;
    nativeApiCacheKey.clear();
    nativeInterfaces.clear();
    nativeSymbols.clear();
    CreateEngine();
}

bool AnalysisEngine::HasNativeApiRegistrationStarted() const
{
    return nativeApiRegistrationStarted;
}

void AnalysisEngine::MarkNativeApiRegistrationStarted()
{
    nativeApiRegistrationStarted = true;
}

bool AnalysisEngine::NativeApiCacheMatches(
    const std::vector<std::pair<std::string, std::string>>& key) const
{
    return nativeApiCached && nativeApiCacheKey == key;
}

const std::set<std::string>& AnalysisEngine::CachedNativeInterfaces() const
{
    return nativeInterfaces;
}

const std::vector<AnalysisSymbol>& AnalysisEngine::CachedNativeSymbols() const
{
    return nativeSymbols;
}

void AnalysisEngine::CacheNativeApi(std::vector<std::pair<std::string, std::string>> key,
                                    std::set<std::string> interfaces,
                                    std::vector<AnalysisSymbol> symbols)
{
    nativeApiCacheKey = std::move(key);
    nativeInterfaces = std::move(interfaces);
    nativeSymbols = std::move(symbols);
    nativeApiRegistrationStarted = true;
    nativeApiCached = true;
}

void* AnalysisEngine::AllocateNativeApiPropertyStorage(std::size_t size)
{
    auto storage = std::make_unique<std::byte[]>(size);
    std::memset(storage.get(), 0, size);
    auto* address = storage.get();
    nativeApiPropertyStorage.push_back(std::move(storage));
    return address;
}

void AnalysisEngine::MessageCallback(const asSMessageInfo* message, void* parameter)
{
    auto* self = static_cast<AnalysisEngine*>(parameter);
    if (!self || !self->captureMessages || !message)
        return;
    self->messages.push_back({
        message->type,
        message->section ? message->section : "",
        message->message ? message->message : "",
        static_cast<int>(message->row),
        static_cast<int>(message->col)
    });
}
