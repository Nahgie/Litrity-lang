#include "Runtime/UnicodeComponentImplementation.h"

namespace litrity::unicode::component
{
const Api* casingApi() noexcept
{
    return &detail::kApi<Kind::Casing>;
}
}
