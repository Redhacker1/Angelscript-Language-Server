#pragma once

#include <string>
#include <string_view>

namespace angelscript_lsp
{
template <typename ScriptContext>
class ScopedDefaultNamespace
{
public:
    ScopedDefaultNamespace(ScriptContext& context, const std::string_view nameSpace)
        : context_(context)
    {
        const char* current = context_.GetDefaultNamespace();
        previousNamespace_ = current ? current : "";
        succeeded_ = context_.SetDefaultNamespace(std::string(nameSpace).c_str()) >= 0;
    }

    ~ScopedDefaultNamespace()
    {
        context_.SetDefaultNamespace(previousNamespace_.c_str());
    }

    ScopedDefaultNamespace(const ScopedDefaultNamespace&) = delete;
    ScopedDefaultNamespace& operator=(const ScopedDefaultNamespace&) = delete;

    explicit operator bool() const noexcept
    {
        return succeeded_;
    }

private:
    ScriptContext& context_;
    std::string previousNamespace_;
    bool succeeded_ = false;
};
}