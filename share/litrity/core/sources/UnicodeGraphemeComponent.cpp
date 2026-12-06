#include "Runtime/UnicodeComponentImplementation.h"

namespace litrity::unicode::component
{
const Api* graphemeApi() noexcept
{
    return &detail::kApi<Kind::Grapheme>;
}
}
