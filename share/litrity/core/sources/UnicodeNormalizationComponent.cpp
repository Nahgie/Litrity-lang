#include "Runtime/UnicodeComponentImplementation.h"

namespace litrity::unicode::component
{
const Api* normalizationApi() noexcept
{
    return &detail::kApi<Kind::Normalization>;
}
}
