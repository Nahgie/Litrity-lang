#include "Runtime/ForeignCall.h"

namespace litrity::runtime
{

bool callForeign(void (*operation)(void*), void* state) noexcept
{
    try
    {
        operation(state);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

}
