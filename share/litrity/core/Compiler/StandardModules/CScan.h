#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardCScanSource = R"litrity(
global enum Status -> u8
    Complete = 0,
    InputFailure = 1,
    MatchingFailure = 2,
    InvalidFormat = 3,
    Unsupported = 4,
    OutOfRange = 5,
    InvalidEncoding = 6,
    InputLimit = 7,
    IoError = 8
Status end

global enum Kind -> u8
    Signed = 0,
    Unsigned = 1,
    Floating = 2,
    Bytes = 3,
    Count = 4
Kind end

global struct Capture
    kind:Kind;
    start:u64;
    length:u64;
    signedValue:i64 = 0;
    unsignedValue:u64 = 0;
    floatingValue:f64 = 0.0;
Capture end

global struct Result
    status:Status;
    consumed:u64;
    assigned:u64;
    captures:Capture[];
Result end

struct Directive
    suppress:bool = false;
    width:u64;
    explicitWidth:bool = false;
    modifier:u8 = 0;
    letter:u8 = 0;
    members:bool[];
    wideBounds:u32[];
    invert:bool = false;
Directive end

fn white(c:u8)->bool
    return c == u8(32) || (c >= u8(9) && c <= u8(13));
white end

fn lower(c:u8)->u8
    if c >= u8(65) && c <= u8(90)
        return c + u8(32);
    if end
    return c;
lower end

fn digit(c:u8)->u8
    if c >= u8(48) && c <= u8(57)
        return c - u8(48);
    if end
    local a:u8 = lower(c);
    if a >= u8(97) && a <= u8(102)
        return a - u8(87);
    if end
    return u8(255);
digit end

fn isInteger(c:u8)->bool
    return c == u8(100) || c == u8(105) || c == u8(111) || c == u8(117)
        || c == u8(120) || c == u8(88);
isInteger end

fn isFloat(c:u8)->bool
    local a:u8 = lower(c);
    return a == u8(97) || a == u8(101) || a == u8(102) || a == u8(103);
isFloat end

// A byte scanset. A literal ']' may come first. Ranges use ascending byte values.
fn readSet(format:string, at:ref u64, rule:ref Directive)->bool
    local size:u64 = format.bytes.length;
    if at < size && format.bytes[at] == u8(94)
        rule.invert = true;
        at++;
    if end
    local members:bool[] = [];
    members.resize(u64(256), false);
    local first:bool = true;
    while at < size
        local c:u8 = format.bytes[at];
        at++;
        if c == u8(93) && !first
            rule.members = members;
            return true;
        if end
        first = false;
        if size - at >= u64(2) && format.bytes[at] == u8(45) && format.bytes[at + u64(1)] != u8(93)
            local last:u8 = format.bytes[at + u64(1)];
            if last < c
                return false;
            if end
            for k:u32=u32(c); k<=u32(last); k++
                members[k] = true;
            for end
            at += u64(2);
        else
            members[c] = true;
        if end
    while end
    return false;
readSet end

// Advance over one strict UTF-8 scalar. A failed decode preserves the cursor.
fn nextScalar(data:const ref u8[], at:ref u64, scalar:ref u32)->bool
    local b:u8 = data[at];
    if b < u8(128)
        scalar = u32(b);
        at++;
        return true;
    if end
    if b < u8(194) || b > u8(244)
        return false;
    if end
    local width:u64 = 2;
    local v:u32 = u32(b % u8(32));
    if b >= u8(224)
        width = u64(3);
        v = u32(b % u8(16));
        if b >= u8(240)
            width = u64(4);
            v = u32(b % u8(8));
        if end
    if end
    if width > data.length - at
        return false;
    if end
    for i:u64=u64(1); i<width; i++
        local next:u8 = data[at + i];
        if next < u8(128) || next > u8(191)
            return false;
        if end
        v = v * u32(64) + u32(next - u8(128));
    for end
    if (width == u64(3) && v < u32(2048)) || (width == u64(4) && v < u32(65536))
        return false;
    if end
    if (v >= u32(55296) && v <= u32(57343)) || v > u32(1114111)
        return false;
    if end
    at += width;
    scalar = v;
    return true;
nextScalar end

fn readWideSet(format:string, at:ref u64, rule:ref Directive)->bool
    local size:u64 = format.bytes.length;
    if at < size && format.bytes[at] == u8(94)
        rule.invert = true;
        at++;
    if end
    local start:u64 = at;
    if at < size && format.bytes[at] == u8(93)
        at++;
    if end
    while at < size && format.bytes[at] != u8(93)
        at++;
    while end
    if at == size
        return false;
    if end
    local bytes:u8[] = text.encodeUtf8(format.bytes.substring(start, at - start));
    at++;
    local pos:u64 = 0;
    local bounds:u32[] = [];
    while pos < bytes.length
        local first:u32 = 0;
        assert(nextScalar(const ref(bytes), ref(pos), ref(first)));
        local last:u32 = first;
        if bytes.length - pos >= u64(2) && bytes[pos] == u8(45)
            pos++;
            assert(nextScalar(const ref(bytes), ref(pos), ref(last)));
            if last < first
                return false;
            if end
        if end
        bounds.push(first);
        bounds.push(last);
    while end
    rule.wideBounds = bounds;
    return true;
readWideSet end

fn readRule(format:string, at:ref u64, rule:ref Directive)->Status
    local size:u64 = format.bytes.length;
    if at < size && format.bytes[at] == u8(42)
        rule.suppress = true;
        at++;
    if end
    local width:u64 = 0;
    while at < size && digit(format.bytes[at]) < u8(10)
        rule.explicitWidth = true;
        local d:u64 = u64(digit(format.bytes[at]));
        if width > (u64.maxValue() - d) / u64(10)
            return Status.InvalidFormat;
        if end
        width = width * u64(10) + d;
        at++;
    while end
    if rule.explicitWidth
        if width == u64(0)
            return Status.InvalidFormat;
        if end
        rule.width = width;
    if end
    if at < size
        local m:u8 = format.bytes[at];
        if m == u8(104) || m == u8(108)
            at++;
            if at < size && format.bytes[at] == m
                at++;
                if m == u8(104)
                    rule.modifier = u8(1);
                else
                    rule.modifier = u8(4);
                if end
            else
                if m == u8(104)
                    rule.modifier = u8(2);
                else
                    rule.modifier = u8(3);
                if end
            if end
        else
            if m == u8(106) || m == u8(122) || m == u8(116) || m == u8(76)
                rule.modifier = m;
                at++;
            if end
        if end
    if end
    if at == size
        return Status.InvalidFormat;
    if end
    rule.letter = format.bytes[at];
    at++;
    local c:u8 = rule.letter;
    if isInteger(c) || c == u8(110)
        if rule.modifier == u8(76) || (c == u8(110) && (rule.suppress || rule.explicitWidth))
            return Status.InvalidFormat;
        if end
    else
        if isFloat(c)
            if rule.modifier == u8(76)
                return Status.Unsupported;
            if end
            if rule.modifier != u8(0) && rule.modifier != u8(3)
                return Status.InvalidFormat;
            if end
        else
            if c != u8(99) && c != u8(115) && c != u8(91)
                return Status.Unsupported;
            if end
            if rule.modifier != u8(0) && rule.modifier != u8(3)
                return Status.InvalidFormat;
            if end
            if c == u8(91)
                if rule.modifier == u8(3)
                    if !readWideSet(format,at,rule)
                        return Status.InvalidFormat;
                    if end
                else
                    if !readSet(format,at,rule)
                        return Status.InvalidFormat;
                    if end
                if end
            if end
        if end
    if end
    return Status.Complete;
readRule end

fn bitLimit(modifier:u8, signedType:bool)->u64
    local limit:u64 = u64.maxValue();
    if modifier == u8(0)
        limit = u64(u32.maxValue());
    else
        if modifier == u8(1)
            limit = u64(u8.maxValue());
        else
            if modifier == u8(2)
                limit = u64(u16.maxValue());
            if end
        if end
    if end
    if signedType
        return limit / u64(2);
    if end
    return limit;
bitLimit end

struct Reader
    data:u8[];
    input:io.Input;
    ceiling:u64;
    maximum:u64 = u64.maxValue();
    streaming:bool;
    ended:bool = false;
    ioError:bool = false;
    limited:bool = false;
Reader end

// Request a byte only after its directive has established that it needs one.
// A one-byte chunk distinguishes EOF from an I/O error on either input kind.
fn available(reader:ref Reader, position:u64)->bool
    if position < reader.data.length
        return true;
    if end
    if !reader.streaming || reader.ended
        return false;
    if end
    while position >= reader.data.length
        if reader.data.length == reader.ceiling
            reader.limited = true;
            return false;
        if end
        local chunk:u8[] = [];
        if !io.tryReadChunk(ref(reader.input),u64(1),ref(chunk))
            reader.ended = true;
            reader.ioError = true;
            return false;
        if end
        if chunk.length == u64(0)
            reader.ended = true;
            return false;
        if end
        reader.data.push(chunk[0]);
    while end
    return true;
available end

fn withinLimit(reader:ref Reader, offset:u64)->bool
    if offset > reader.maximum
        reader.limited = true;
        return false;
    if end
    return available(reader,offset);
withinLimit end

fn currentByte(reader:ref Reader, position:ref u64)->bool
    local offset:u64 = position;
    return withinLimit(reader,offset);
currentByte end

fn integerInput(reader:ref Reader, at:ref u64, endAt:u64, rule:const ref Directive, value:ref Capture)->Status
    local start:u64 = at;
    local negative:bool = reader.data[at] == u8(45);
    if negative || reader.data[at] == u8(43)
        at++;
    if end
    local c:u8 = rule.letter;
    local signedType:bool = c == u8(100) || c == u8(105);
    local radix:u8 = 10;
    if c == u8(111) || (c == u8(105) && at < endAt && currentByte(reader,at) && reader.data[at] == u8(48))
        radix = u8(8);
    if end
    if lower(c) == u8(120)
        radix = u8(16);
    if end
    if (lower(c) == u8(120) || c == u8(105)) && endAt - at >= u64(2)
        if currentByte(reader,at) && reader.data[at] == u8(48)
            && withinLimit(reader,at + u64(1)) && lower(reader.data[at + u64(1)]) == u8(120)
            radix = u8(16);
            at += u64(2);
        if end
    if end
    local limit:u64 = bitLimit(rule.modifier,signedType);
    if negative && signedType
        limit += u64(1);
    if end
    local valueStart:u64 = at;
    local acc:u64 = 0;
    local overflow:bool = false;
    while at < endAt && currentByte(reader,at)
        local d:u8 = digit(reader.data[at]);
        if d >= radix
            break;
        if end
        if acc > (limit - u64(d)) / u64(radix)
            overflow = true;
        else
            acc = acc * u64(radix) + u64(d);
        if end
        at++;
    while end
    if at == valueStart
        return Status.MatchingFailure;
    if end
    if overflow && !rule.suppress
        return Status.OutOfRange;
    if end
    if !rule.suppress
        if signedType
            value.kind = Kind.Signed;
            if negative
                if acc == u64(i64.maxValue()) + u64(1)
                    value.signedValue = i64.minValue();
                else
                    value.signedValue = -i64(acc);
                if end
            else
                value.signedValue = i64(acc);
            if end
        else
            value.kind = Kind.Unsigned;
            if negative && acc != u64(0)
                value.unsignedValue = limit - acc + u64(1);
            else
                value.unsignedValue = acc;
            if end
        if end
    if end
    value.length = at - start;
    return Status.Complete;
integerInput end
)litrity"
                                                         R"litrity(
fn tokenWord(reader:ref Reader, at:ref u64, endAt:u64, word:string)->bool
    for i:u64=0; i<word.bytes.length; i++
        if (at == endAt || !currentByte(reader,at)) || lower(reader.data[at]) != word.bytes[i]
            return false;
        if end
        at++;
    for end
    return true;
tokenWord end

fn digits(reader:ref Reader, at:ref u64, endAt:u64, radix:u8)->bool
    local start:u64 = at;
    while at < endAt && currentByte(reader,at) && digit(reader.data[at]) < radix
        at++;
    while end
    return at != start;
digits end

fn floatInput(reader:ref Reader, at:ref u64, endAt:u64, rule:const ref Directive, value:ref Capture)->Status
    local start:u64 = at;
    if reader.data[at] == u8(43) || reader.data[at] == u8(45)
        at++;
    if end
    if (at == endAt || !currentByte(reader,at))
        return Status.MatchingFailure;
    if end
    local hexWithoutExponent:bool = false;
    local first:u8 = lower(reader.data[at]);
    if first == u8(105)
        if !tokenWord(reader,at,endAt,"inf")
            return Status.MatchingFailure;
        if end
        if at < endAt && currentByte(reader,at) && lower(reader.data[at]) == u8(105)
            if !tokenWord(reader,at,endAt,"inity")
                return Status.MatchingFailure;
            if end
        if end
    else
        if first == u8(110)
            if !tokenWord(reader,at,endAt,"nan")
                return Status.MatchingFailure;
            if end
            if at < endAt && currentByte(reader,at) && reader.data[at] == u8(40)
                at++;
                while at < endAt && currentByte(reader,at)
                    local b:u8 = lower(reader.data[at]);
                    if digit(b) >= u8(10) && (b < u8(97) || b > u8(122)) && b != u8(95)
                        break;
                    if end
                    at++;
                while end
                if (at == endAt || !currentByte(reader,at)) || reader.data[at] != u8(41)
                    return Status.MatchingFailure;
                if end
                at++;
            if end
        else
            local radix:u8 = 10;
            local exponent:u8 = 101;
            if endAt - at >= u64(2) && first == u8(48)
                && withinLimit(reader,at + u64(1)) && lower(reader.data[at + u64(1)]) == u8(120)
                radix = u8(16);
                exponent = u8(112);
                at += u64(2);
            if end
            local anyDigits:bool = digits(reader,at,endAt,radix);
            if at < endAt && currentByte(reader,at) && reader.data[at] == u8(46)
                at++;
                if digits(reader,at,endAt,radix)
                    anyDigits = true;
                if end
            if end
            if !anyDigits
                return Status.MatchingFailure;
            if end
            if at < endAt && currentByte(reader,at) && lower(reader.data[at]) == exponent
                at++;
                if at < endAt && currentByte(reader,at) && (reader.data[at] == u8(43) || reader.data[at] == u8(45))
                    at++;
                if end
                if !digits(reader,at,endAt,u8(10))
                    return Status.MatchingFailure;
                if end
            else
                hexWithoutExponent = radix == u8(16);
            if end
        if end
    if end
    value.kind = Kind.Floating;
    value.length = at - start;
    if rule.suppress
        return Status.Complete;
    if end
    local bytes:u8[] = [];
    bytes.resize(value.length,u8(0));
    bytes.copyFrom(const ref(reader.data),u64(0),start,value.length);
    local token:string = "";
    assert(text.tryDecodeUtf8(const ref(bytes),ref(token)));
    if hexWithoutExponent
        token = token + "p0";
    if end
    local consumed:u64 = 0;
    if rule.modifier == u8(3)
        local v:f64 = 0.0;
        if !f64.tryParseNumberPrefix(token,ref(v),ref(consumed))
            return Status.OutOfRange;
        if end
        value.floatingValue = v;
    else
        local v:f32 = 0.0;
        if !f32.tryParseNumberPrefix(token,ref(v),ref(consumed))
            return Status.OutOfRange;
        if end
        value.floatingValue = f64(v);
    if end
    if consumed != token.bytes.length
        return Status.MatchingFailure;
    if end
    return Status.Complete;
floatInput end

fn byteInput(reader:ref Reader, at:ref u64, endAt:u64, rule:const ref Directive, value:ref Capture)->Status
    if rule.letter == u8(99)
        local count:u64 = 1;
        if rule.explicitWidth
            count = rule.width;
        if end
        local start:u64 = at;
        if reader.streaming && count > reader.maximum - math.min(start,reader.maximum)
            if available(reader,reader.maximum)
                reader.limited = true;
            if end
            at = reader.data.length;
            return Status.InputFailure;
        if end
        if count > endAt - at || !available(reader,at + (count - u64(1)))
            at = reader.data.length;
            return Status.InputFailure;
        if end
        at += count;
    else
        local start:u64 = at;
        while at < endAt && currentByte(reader,at)
            local b:u8 = reader.data[at];
            if rule.letter == u8(115)
                if white(b)
                    break;
                if end
            else
                if rule.members[b] == rule.invert
                    break;
                if end
            if end
            at++;
        while end
        if at == start
            return Status.MatchingFailure;
        if end
    if end
    value.length = at - value.start;
    return Status.Complete;
byteInput end

// Reject an invalid continuation as soon as it arrives, including on a pipe
// whose writer has not produced another byte yet.
fn loadScalar(reader:ref Reader, position:ref u64)->bool
    local pos:u64 = position;
    local first:u8 = reader.data[pos];
    if first < u8(128)
        return true;
    if end
    if first < u8(194) || first > u8(244)
        return false;
    if end
    local length:u64 = 2;
    if first >= u8(224)
        length = u64(3);
        if first >= u8(240)
            length = u64(4);
        if end
    if end
    for j:u64=u64(1); j<length; j++
        if !available(reader,pos + j)
            return false;
        if end
        local b:u8 = reader.data[pos + j];
        if b < u8(128) || b > u8(191)
            return false;
        if end
        if j == u64(1) && ((first == u8(224) && b < u8(160)) || (first == u8(237) && b >= u8(160))
            || (first == u8(240) && b < u8(144)) || (first == u8(244) && b >= u8(144)))
            return false;
        if end
    for end
    return true;
loadScalar end

fn wideInput(reader:ref Reader, at:ref u64, rule:const ref Directive, value:ref Capture)->Status
    local width:u64 = rule.width;
    if rule.letter == u8(99) && !rule.explicitWidth
        width = u64(1);
    if end
    local count:u64 = 0;
    while count < width && currentByte(reader,at)
        if rule.letter == u8(115) && white(reader.data[at])
            break;
        if end
        local next:u64 = at;
        local scalar:u32 = 0;
        if !loadScalar(reader,at) || !nextScalar(const ref(reader.data),ref(next),ref(scalar))
            return Status.InvalidEncoding;
        if end
        if rule.letter == u8(91)
            local matches:bool = false;
            local i:u64 = 0;
            while i < rule.wideBounds.length
                if scalar >= rule.wideBounds[i] && scalar <= rule.wideBounds[i + u64(1)]
                    matches = true;
                    break;
                if end
                i += u64(2);
            while end
            if matches == rule.invert
                break;
            if end
        if end
        at = next;
        count++;
    while end
    if rule.letter == u8(99) && count != width
        return Status.InputFailure;
    if end
    if count == u64(0)
        return Status.MatchingFailure;
    if end
    value.length = at - value.start;
    return Status.Complete;
wideInput end

fn scanReader(reader:ref Reader, format:string)->Result
    local result:Result
        status = Status.Complete;
        consumed = 0;
        assigned = 0;
        captures = [];
    result end
    local f:u64 = 0;
    local at:u64 = 0;
    while f < format.bytes.length
        local c:u8 = format.bytes[f];
        f++;
        if white(c)
            while currentByte(reader,ref(at)) && white(reader.data[at])
                at++;
            while end
            continue;
        if end
        if c != u8(37) || (f < format.bytes.length && format.bytes[f] == u8(37))
            if c == u8(37)
                f++;
            if end
            if !currentByte(reader,ref(at))
                result.status = Status.InputFailure;
                break;
            if end
            if reader.data[at] != c
                result.status = Status.MatchingFailure;
                break;
            if end
            at++;
            continue;
        if end
        local rule:Directive
            default;
            width = u64.maxValue();
            members = [];
            wideBounds = [];
        rule end
        result.status = readRule(format,ref(f),ref(rule));
        if result.status != Status.Complete
            break;
        if end
        if rule.letter != u8(99) && rule.letter != u8(91) && rule.letter != u8(110)
            while currentByte(reader,ref(at)) && white(reader.data[at])
                at++;
            while end
        if end
        local value:Capture
            default;
            kind = Kind.Bytes;
            start = at;
            length = 0;
        value end
        if rule.letter == u8(110)
            value.kind = Kind.Count;
            if at > bitLimit(rule.modifier,true)
                result.status = Status.OutOfRange;
                break;
            if end
            value.signedValue = i64(at);
        else
            if !currentByte(reader,ref(at))
                result.status = Status.InputFailure;
                break;
            if end
            local endAt:u64 = at + math.min(u64.maxValue() - at,rule.width);
            if isInteger(rule.letter)
                result.status = integerInput(reader,ref(at),endAt,const ref(rule),ref(value));
            else
                if isFloat(rule.letter)
                    result.status = floatInput(reader,ref(at),endAt,const ref(rule),ref(value));
                else
                    if rule.modifier == u8(3)
                        result.status = wideInput(reader,ref(at),const ref(rule),ref(value));
                    else
                        result.status = byteInput(reader,ref(at),endAt,const ref(rule),ref(value));
                    if end
                if end
            if end
            if result.status != Status.Complete
                break;
            if end
        if end
        if !rule.suppress
            result.captures.push(value);
            if value.kind != Kind.Count
                result.assigned++;
            if end
        if end
    while end
    result.consumed = at;
    return result;
scanReader end

fn scanInput(data:const ref u8[], format:string)->Result
    local reader:Reader
        default;
        data = data;
        input = io.standardInput();
        ceiling = data.length;
        streaming = false;
    reader end
    return scanReader(ref(reader),format);
scanInput end

fn beforeNul(value:string)->string
    local endAt:u64 = 0;
    if value.bytes.tryIndexOf("\0",ref(endAt))
        return value.bytes.substring(u64(0),endAt);
    if end
    return value;
beforeNul end

global fn scanBytes(data:const ref u8[], format:string)->Result
    return scanInput(data,beforeNul(format));
scanBytes end

global fn scanText(input:string, format:string)->Result
    local bytes:u8[] = text.encodeUtf8(beforeNul(input));
    return scanBytes(const ref(bytes),format);
scanText end

fn failure(status:Status)->Result
    local result:Result
        status = status;
        consumed = 0;
        assigned = 0;
        captures = [];
    result end
    return result;
failure end

)litrity"
                                                         R"litrity(
// Stream reads are demand-driven. Keep only the matched prefix and return any
// lookahead (or the entire bounded attempt on a limit/error) to this wrapper.
global fn scanStream(stream:ref io.Input, format:string, maximum:u64, input:ref u8[])->Result
    local reader:Reader
        default;
        data = [];
        input = stream;
        ceiling = maximum + math.min(u64(4),u64.maxValue() - maximum);
        maximum = maximum;
        streaming = true;
    reader end
    local parsed:Result = scanReader(ref(reader),beforeNul(format));
    local keep:u64 = parsed.consumed;
    if reader.ioError || reader.limited || keep > maximum
        keep = u64(0);
    if end
    local i:u64 = reader.data.length;
    while i > keep
        i--;
        local lookahead:u8 = reader.data[i];
        io.pushByte(ref(reader.input),lookahead);
    while end
    stream = reader.input;
    if reader.ioError
        return failure(Status.IoError);
    if end
    if reader.limited || parsed.consumed > maximum
        return failure(Status.InputLimit);
    if end
    reader.data.resize(keep,u8(0));
    input = reader.data;
    return parsed;
scanStream end

// The bounded lookahead is read through an independent logical file cursor.
// Commit only the bytes matched by the final scan, leaving the delimiter unread.
global fn scanFile(stream:ref file.Stream, format:string, maximum:u64, input:ref u8[])->Result
    local reader:file.Stream = stream;
    local start:u64 = 0;
    if !file.tryTell(const ref(reader),ref(start))
        return failure(Status.IoError);
    if end
    local bytes:u8[] = [];
    local fmt:string = beforeNul(format);
    local ceiling:u64 = maximum + math.min(u64(4),u64.maxValue() - maximum);
    local ended:bool = false;
    while true
        local parsed:Result = scanInput(const ref(bytes),fmt);
        if parsed.consumed > maximum
            return failure(Status.InputLimit);
        if end
        // A partial UTF-8 scalar can span up to four bytes. Recheck near the
        // end before classifying it as an encoding error.
        local need:bool = parsed.consumed == bytes.length;
        if parsed.status == Status.InvalidEncoding && bytes.length - parsed.consumed < u64(4)
            need = true;
        if end
        if ended || !need || fmt.bytes.length == u64(0)
            if parsed.consumed > u64(0)
                if parsed.consumed > u64.maxValue() - start
                    return failure(Status.IoError);
                if end
                if !file.trySeek(stream,start + parsed.consumed)
                    return failure(Status.IoError);
                if end
            if end
            bytes.resize(parsed.consumed,u8(0));
            input = bytes;
            return parsed;
        if end
        if bytes.length == ceiling
            return failure(Status.InputLimit);
        if end
        local request:u64 = math.min(ceiling - bytes.length,math.max(u64(32),bytes.length));
        local chunk:u8[] = [];
        if !file.tryReadChunk(ref(reader),request,ref(chunk))
            return failure(Status.IoError);
        if end
        if chunk.length == u64(0)
            ended = true;
        else
            local old:u64 = bytes.length;
            bytes.resize(old + chunk.length,u8(0));
            bytes.copyFrom(const ref(chunk),old,u64(0),chunk.length);
        if end
    while end
    return failure(Status.IoError);
scanFile end

global fn scanInputLine(format:string, input:ref string)->Result
    local line:string = "";
    if !io.tryReadLine(ref(line))
        return failure(Status.InputFailure);
    if end
    local bytes:u8[] = text.encodeUtf8(line);
    local parsed:Result = scanBytes(const ref(bytes),format);
    input = line;
    return parsed;
scanInputLine end
)litrity";
}
