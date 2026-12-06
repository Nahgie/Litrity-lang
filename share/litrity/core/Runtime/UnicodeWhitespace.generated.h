#pragma once

// Generated from Unicode 17.0.0 PropList.txt by
// Tools/GenerateUnicodeWhitespace.cpp. Do not edit this table manually.

#include <array>
#include <cstdint>
#include <string_view>

namespace litrity::unicode::generated
{

struct CodePointRange
{
    std::uint32_t first = 0;
    std::uint32_t last = 0;
};

inline constexpr std::uint32_t kUnicodeVersionMajor = 17;
inline constexpr std::uint32_t kUnicodeVersionMinor = 0;
inline constexpr std::uint32_t kUnicodeVersionPatch = 0;
inline constexpr std::string_view kPropertyListSha256 =
    "130dcddcaadaf071008bdfce1e7743e04fdfbc910886f017d9f9ac931d8c64dd";

inline constexpr std::array<CodePointRange, 11> kWhiteSpaceRanges = {{
    {0x000009U, 0x00000DU},
    {0x000020U, 0x000020U},
    {0x000085U, 0x000085U},
    {0x0000A0U, 0x0000A0U},
    {0x001680U, 0x001680U},
    {0x002000U, 0x00200AU},
    {0x002028U, 0x002028U},
    {0x002029U, 0x002029U},
    {0x00202FU, 0x00202FU},
    {0x00205FU, 0x00205FU},
    {0x003000U, 0x003000U},
}};

inline constexpr std::uint32_t kWhiteSpaceCodePointCount = 25;

} // namespace litrity::unicode::generated
