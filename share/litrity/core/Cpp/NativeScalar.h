#pragma once

#include <limits>
#include <type_traits>

namespace litrity::cpp_runtime
{
// The original C/C++ spelling remains in the function pointer type. Equal-width
// language cells may use a different standard typedef, but never a conversion
// between categories, widths or signedness. No runtime conversion check is lost.
template <typename Native, typename Language> consteval bool nativeScalarCompatible()
{
    if constexpr (std::is_same_v<Native, bool> && std::is_same_v<Language, bool>)
    {
        return sizeof(bool) == 1;
    }
    else if constexpr (std::is_same_v<Native, Language>)
    {
        return true;
    }
    else if constexpr (std::is_integral_v<Native> && std::is_integral_v<Language> && !std::is_same_v<Native, bool> &&
                       !std::is_same_v<Language, bool>)
    {
        return sizeof(Native) == sizeof(Language) &&
               std::numeric_limits<Native>::digits == std::numeric_limits<Language>::digits &&
               std::is_signed_v<Native> == std::is_signed_v<Language>;
    }
    else
    {
        return false;
    }
}
}
