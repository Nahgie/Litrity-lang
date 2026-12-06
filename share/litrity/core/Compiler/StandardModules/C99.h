#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardC99Source = R"litrity(
// C compatibility status and fixed-width text and byte conversions.
global enum Facility -> u8
    BoundedByteFormatting = 0, FixedWidthUnsignedParsing = 1, RawAllocation = 2,
    NonlocalJump = 3, AsyncProcessSignal = 4, ShellExecution = 5, AmbientFloatEnvironment = 6,
    HostLongDoubleABI = 7, ProcessCpuTime = 8, SharedStreamCursor = 9
Facility end

global enum Support -> u8
    Available = 0, TypedAlternative = 1, Unavailable = 2
Support end

global fn support(feature:Facility)->Support
    switch feature
        case Facility.BoundedByteFormatting, Facility.FixedWidthUnsignedParsing
            return Support.Available;
        case Facility.RawAllocation, Facility.NonlocalJump, Facility.AmbientFloatEnvironment, Facility.SharedStreamCursor
            return Support.TypedAlternative;
        default
            return Support.Unavailable;
    switch end
support end

fn digit(c:u8)->u32
    if c >= u8(48) && c <= u8(57)
        return u32(c) - u32(48);
    if end
    if c >= u8(65) && c <= u8(90)
        return u32(c) - u32(65) + u32(10);
    if end
    if c >= u8(97) && c <= u8(122)
        return u32(c) - u32(97) + u32(10);
    if end
    return 36;
digit end

global enum ParseStatus -> u8
    Converted = 0, NoDigits = 1, Range = 2, InvalidBase = 3
ParseStatus end

// ASCII C-locale strtoumax semantics. The position includes leading whitespace and sign.
fn unsignedPrefix(input:string, base:u32, maximum:u64, value:ref u64, consumed:ref u64)->ParseStatus
    if base == u32(1) || base > u32(36)
        return ParseStatus.InvalidBase;
    if end
    local p:u64 = 0;
    scan.skipSpace(input,ref(p));
    local negative:bool = false;
    if p < input.bytes.length
        local sign:u8 = input.bytes[p];
        if sign == u8(43) || sign == u8(45)
            negative = sign == u8(45);
            p++;
        if end
    if end
    local radix:u32 = base;
    if input.bytes.length - p >= u64(3) && (radix == u32(0) || radix == u32(16))
        if input.bytes[p] == u8(48) && (input.bytes[p+u64(1)] == u8(120) || input.bytes[p+u64(1)] == u8(88))
            if digit(input.bytes[p+u64(2)]) < u32(16)
                p += u64(2);
                radix = 16;
            if end
        if end
    if end
    if radix == u32(0)
        radix = 10;
        if p < input.bytes.length && input.bytes[p] == u8(48)
            radix = 8;
        if end
    if end
    local first:u64 = p;
    local total:u64 = 0;
    local limit:u64 = maximum / u64(radix);
    local remainder:u64 = maximum % u64(radix);
    local overflow:bool = false;
    while p < input.bytes.length
        local d:u64 = u64(digit(input.bytes[p]));
        if d >= u64(radix)
            break;
        if end
        if total > limit || (total == limit && d > remainder)
            overflow = true;
        else
            total = total*u64(radix) + d;
        if end
        p++;
    while end
    if p == first
        consumed = 0;
        value = 0;
        return ParseStatus.NoDigits;
    if end
    consumed = p;
    if overflow
        value = maximum;
        return ParseStatus.Range;
    if end
    if negative && total != u64(0)
        total = (maximum-total)+u64(1);
    if end
    value = total;
    return ParseStatus.Converted;
unsignedPrefix end

global fn strtou64(input:string, base:u32, value:ref u64, consumed:ref u64)->ParseStatus
    return unsignedPrefix(input,base,u64.maxValue(),value,consumed);
strtou64 end

global fn strtou32(input:string, base:u32, value:ref u32, consumed:ref u64)->ParseStatus
    local wide:u64 = 0;
    local status:ParseStatus = unsignedPrefix(input,base,u64(u32.maxValue()),ref(wide),consumed);
    if status != ParseStatus.InvalidBase
        value = u32(wide);
    if end
    return status;
strtou32 end

global fn copyPaddedBytes(destination:ref u8[], source:const ref u8[], count:u64)
    assert(count <= destination.length);
    local bound:u64 = math.min(count,source.length);
    local length:u64 = 0;
    while length < bound && source[length] != u8(0)
        length++;
    while end
    destination.copyFrom(source,u64(0),u64(0),length);
    for i:u64=length; i<count; i++
        destination[i] = 0;
    for end
copyPaddedBytes end

global fn copyPaddedScalars(destination:ref char[], source:const ref char[], count:u64)
    assert(count <= destination.length);
    local bound:u64 = math.min(count,source.length);
    local length:u64 = 0;
    while length < bound && source[length] != '\0'
        length++;
    while end
    destination.copyFrom(source,u64(0),u64(0),length);
    for i:u64=length; i<count; i++
        destination[i] = '\0';
    for end
copyPaddedScalars end
)litrity";
}
