#pragma once

#include <cstdlib>

namespace litrity::runtime
{
// Private dynamic authority for data helpers, never a current VM/module selector
// or permission to execute a busy context. The registration/executor layer must
// authorize entry before constructing this scope. Each thread owns its chain.
class CallbackScope
{
public:
    explicit CallbackScope(const void* context) noexcept
    {
        if (!context || allows(context))
        {
            return;
        }
        context_ = context;
        previous_ = current_;
        current_ = this;
    }

    ~CallbackScope()
    {
        if (!context_)
        {
            return;
        }
        if (current_ != this)
        {
            std::abort(); // Internal scopes must close in stack order.
        }
        current_ = previous_;
    }

    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

    [[nodiscard]] bool valid() const noexcept
    {
        return context_ != nullptr;
    }

    [[nodiscard]] static bool allows(const void* context) noexcept
    {
        for (auto* scope = current_; scope; scope = scope->previous_)
        {
            if (scope->context_ == context)
            {
                return true;
            }
        }
        return false;
    }

private:
    const void* context_ = nullptr;
    CallbackScope* previous_ = nullptr;
    static inline thread_local CallbackScope* current_ = nullptr;
};
}
