#include "analysis_engine.h"

#include <cstring>
#include <stdexcept>

AnalysisEngine::AnalysisEngine()
{
    engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    if (!engine)
        throw std::runtime_error("Could not create the AngelScript analysis engine.");
    if (engine->SetMessageCallback(asFUNCTION(MessageCallback), this, asCALL_CDECL) < 0)
    {
        engine->Release();
        engine = nullptr;
        throw std::runtime_error("Could not install the AngelScript message callback.");
    }
}

AnalysisEngine::~AnalysisEngine()
{
    if (engine)
        engine->Release();
}

void AnalysisEngine::ClearMessages() const
{
    messages.clear();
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
