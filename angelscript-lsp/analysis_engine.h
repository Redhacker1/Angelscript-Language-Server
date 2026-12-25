#pragma once

#include "angelscript.h"

#include <cstddef>
#include <memory>
#include <string>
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

private:
    static void MessageCallback(const asSMessageInfo* message, void* parameter);
    std::vector<std::unique_ptr<std::byte[]>> nativeApiPropertyStorage;
};
