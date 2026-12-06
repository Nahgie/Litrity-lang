#pragma once

#include "Compiler/StandardModules/C99.h"
#include "Compiler/StandardModules/CBuffer.h"
#include "Compiler/StandardModules/CFloat.h"
#include "Compiler/StandardModules/CMath.h"
#include "Compiler/StandardModules/CScan.h"
#include "Compiler/StandardModules/CStream.h"
#include "Compiler/StandardModules/Order.h"
#include "Compiler/StandardModules/Stdio.h"

#include <string_view>

namespace litrity::detail
{
[[nodiscard]] constexpr std::string_view bundledModuleSource(std::string_view name) noexcept
{
    if (name == "std.c99")
    {
        return kStandardC99Source;
    }
    if (name == "std.stdio")
    {
        return kStandardStdioSource;
    }
    if (name == "std.cbuffer")
    {
        return kStandardCBufferSource;
    }
    if (name == "std.order")
    {
        return kStandardOrderSource;
    }
    if (name == "std.cscan")
    {
        return kStandardCScanSource;
    }
    if (name == "std.cstream")
    {
        return kStandardCStreamSource;
    }
    if (name == "std.cfloat")
    {
        return kStandardCFloatSource;
    }
    if (name == "std.cmath")
    {
        return kStandardCMathSource;
    }
    return {};
}
}
