#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardCFloatSource = R"litrity(
global enum Rounding -> u8
    NearestEven = 0, TowardZero = 1, Upward = 2, Downward = 3
Rounding end

// Binary80 interchange fields. The leading significand bit is explicit.
global struct Extended
    negative:bool;
    exponent:u16;
    significand:u64;
Extended end

global struct Result
    value:Extended;
    invalid:bool;
    divideByZero:bool;
    overflow:bool;
    underflow:bool;
    inexact:bool;
Result end

fn high()->u64
    return u64(9223372036854775808);
high end

global fn isCanonical(x:Extended)->bool
    if x.exponent == u16(0)
        return x.significand < high();
    if end
    return x.exponent <= u16(32767) && x.significand >= high();
isCanonical end

fn make(sign:bool, exponent:i32, mantissa:u64)->Extended
    local x:Extended
        negative = sign;
        exponent = u16(exponent);
        significand = mantissa;
    x end
    return x;
make end

fn result(value:Extended)->Result
    local r:Result
        value = value;
        invalid = false;
        divideByZero = false;
        overflow = false;
        underflow = false;
        inexact = false;
    r end
    return r;
result end

global fn fromU64(n:u64)->Extended
    if n == u64(0)
        return make(false,0,u64(0));
    if end
    local shift:i32 = i32(bits.countLeadingZeros(n));
    return make(false,16446-shift,n << shift);
fromU64 end

global fn fromI64(n:i64)->Extended
    if n >= i64(0)
        return fromU64(u64(n));
    if end
    local x:Extended = fromU64(u64(-(n+i64(1)))+u64(1));
    x.negative = true;
    return x;
fromI64 end

global fn fromF64(n:f64)->Extended
    local sign:bool = math.signBit(n);
    if n != n
        return make(sign,32767,high() | (high() >> 1));
    if end
    if n == f64.infinity() || n == -f64.infinity()
        return make(sign,32767,high());
    if end
    if n == 0.0
        return make(sign,0,u64(0));
    if end
    local exponent:i32 = 0;
    local mantissa:f64 = math.frexp(math.abs(n),ref(exponent));
    return make(sign,exponent+16382,u64(mantissa * 18446744073709551616.0));
fromF64 end

fn nanValue(x:Extended)->bool
    return x.exponent == u16(32767) && x.significand != high();
nanValue end

fn signaling(x:Extended)->bool
    return nanValue(x) && (x.significand & (high() >> 1)) == u64(0);
signaling end

fn quiet(invalid:bool)->Result
    local r:Result = result(make(false,32767,high() | (high() >> 1)));
    r.invalid = invalid;
    return r;
quiet end

struct Pair
    hi:u64;
    lo:u64;
Pair end

fn pair(hi:u64,lo:u64)->Pair
    local p:Pair
        hi = hi;
        lo = lo;
    p end
    return p;
pair end

// Combine every bit below the retained pair into its least significant bit.
fn shiftRight(p:Pair,n:i32)->Pair
    if n == 0
        return p;
    if end
    local answer:Pair = pair(u64(0),u64(0));
    local sticky:bool = false;
    if n < 64
        local mask:u64 = u64.maxValue() >> (64-n);
        answer.hi = p.hi >> n;
        answer.lo = ((p.hi & mask) << (64-n)) | (p.lo >> n);
        sticky = (p.lo & mask) != u64(0);
    else
        if n < 128
            local shift:i32 = n-64;
            answer.lo = p.hi >> shift;
            sticky = p.lo != u64(0);
            if shift > 0
                sticky = sticky || (p.hi & (u64.maxValue() >> (64-shift))) != u64(0);
            if end
        else
            sticky = p.hi != u64(0) || p.lo != u64(0);
        if end
    if end
    if sticky
        answer.lo = answer.lo | u64(1);
    if end
    return answer;
shiftRight end

// For nonzero finite values. Return the unbiased exponent of the leading bit.
fn unpack(x:Extended,mantissa:ref u64)->i32
    local shift:i32 = i32(bits.countLeadingZeros(x.significand));
    mantissa = x.significand << shift;
    if x.exponent == u16(0)
        return -16382-shift;
    if end
    return i32(x.exponent)-16383;
unpack end

fn normalized(sign:bool,e:i32,p:Pair,mode:Rounding)->Result
    local exponent:i32 = e;
    local digits:Pair = p;
    if exponent < -16382
        digits = shiftRight(digits,-16382-exponent);
        exponent = -16382;
    if end
    local inexact:bool = digits.lo != u64(0);
    local increment:bool = false;
    if inexact
        if mode == Rounding.NearestEven
            increment = digits.lo > high() || (digits.lo == high() && (digits.hi & u64(1)) != u64(0));
        else
            increment = (mode == Rounding.Upward && !sign) || (mode == Rounding.Downward && sign);
        if end
    if end
    if increment
        if digits.hi == u64.maxValue()
            digits.hi = high();
            exponent += 1;
        else
            digits.hi += u64(1);
        if end
    if end
    if exponent > 16383
        local infinity:bool = mode == Rounding.NearestEven || (mode == Rounding.Upward && !sign) ||
                              (mode == Rounding.Downward && sign);
        local r:Result = result(make(sign,32766,u64.maxValue()));
        if infinity
            r.value = make(sign,32767,high());
        if end
        r.overflow = true;
        r.inexact = true;
        return r;
    if end
    local stored:i32 = exponent+16383;
    if digits.hi < high()
        stored = 0;
    if end
    local r:Result = result(make(sign,stored,digits.hi));
    r.inexact = inexact;
    r.underflow = stored == 0 && inexact;
    return r;
normalized end

global fn add(a:Extended,b:Extended,mode:Rounding)->Result
    assert(isCanonical(a) && isCanonical(b));
    if nanValue(a) || nanValue(b)
        return quiet(signaling(a) || signaling(b));
    if end
    if a.exponent == u16(32767)
        if b.exponent == u16(32767) && a.negative != b.negative
            return quiet(true);
        if end
        return result(a);
    if end
    if b.exponent == u16(32767)
        return result(b);
    if end
    if a.significand == u64(0) && b.significand == u64(0)
        if a.negative != b.negative
            return result(make(mode == Rounding.Downward,0,u64(0)));
        if end
        return result(a);
    if end
    if a.significand == u64(0)
        return result(b);
    if end
    if b.significand == u64(0)
        return result(a);
    if end
    local left:u64 = 0;
    local right:u64 = 0;
    local e:i32 = unpack(a,ref(left));
    local smaller:i32 = unpack(b,ref(right));
    local sign:bool = a.negative;
    if smaller > e || (smaller == e && right > left)
        local saved:u64 = left;
        left = right;
        right = saved;
        local old:i32 = e;
        e = smaller;
        smaller = old;
        sign = b.negative;
    if end
    local aligned:Pair = shiftRight(pair(right,u64(0)),e-smaller);
    if a.negative == b.negative
        if aligned.hi > u64.maxValue()-left
            aligned.hi = aligned.hi - (u64.maxValue()-left) - u64(1);
            aligned = shiftRight(aligned,1);
            aligned.hi = aligned.hi | high();
            e += 1;
        else
            aligned.hi += left;
        if end
        return normalized(sign,e,aligned,mode);
    if end
    aligned.hi = left-aligned.hi;
    if aligned.lo != u64(0)
        aligned.hi -= u64(1);
        aligned.lo = u64.maxValue()-aligned.lo+u64(1);
    if end
    if aligned.hi == u64(0)
        if aligned.lo == u64(0)
            return result(make(mode == Rounding.Downward,0,u64(0)));
        if end
        aligned.hi = aligned.lo;
        aligned.lo = 0;
        e -= 64;
    if end
    local shift:i32 = i32(bits.countLeadingZeros(aligned.hi));
    if shift > 0
        aligned.hi = (aligned.hi << shift) | (aligned.lo >> (64-shift));
        aligned.lo = (aligned.lo & (u64.maxValue() >> shift)) << shift;
        e -= shift;
    if end
    return normalized(sign,e,aligned,mode);
add end

global fn subtract(a:Extended,b:Extended,mode:Rounding)->Result
    local flipped:Extended = b;
    flipped.negative = !flipped.negative;
    return add(a,flipped,mode);
subtract end

global fn multiply(a:Extended,b:Extended,mode:Rounding)->Result
    assert(isCanonical(a) && isCanonical(b));
    if nanValue(a) || nanValue(b)
        return quiet(signaling(a) || signaling(b));
    if end
    local sign:bool = a.negative != b.negative;
    if a.exponent == u16(32767) || b.exponent == u16(32767)
        if a.significand == u64(0) || b.significand == u64(0)
            return quiet(true);
        if end
        return result(make(sign,32767,high()));
    if end
    if a.significand == u64(0) || b.significand == u64(0)
        return result(make(sign,0,u64(0)));
    if end
    local x:u64 = 0;
    local y:u64 = 0;
    local e:i32 = unpack(a,ref(x)) + unpack(b,ref(y)) + 1;
    local mask:u64 = 4294967295;
    local lo:u64 = (x & mask) * (y & mask);
    local cross:u64 = (x >> 32) * (y & mask) + (lo >> 32);
    local other:u64 = (x & mask) * (y >> 32) + (cross & mask);
    local hi:u64 = (x >> 32) * (y >> 32) + (cross >> 32) + (other >> 32);
    lo = ((other & mask) << 32) | (lo & mask);
    if hi < high()
        hi = (hi << 1) | (lo >> 63);
        lo = (lo & (high()-u64(1))) << 1;
        e -= 1;
    if end
    return normalized(sign,e,pair(hi,lo),mode);
multiply end

global fn divide(a:Extended,b:Extended,mode:Rounding)->Result
    assert(isCanonical(a) && isCanonical(b));
    if nanValue(a) || nanValue(b)
        return quiet(signaling(a) || signaling(b));
    if end
    local sign:bool = a.negative != b.negative;
    if (a.exponent == u16(32767) && b.exponent == u16(32767)) ||
       (a.significand == u64(0) && b.significand == u64(0))
        return quiet(true);
    if end
    if a.exponent == u16(32767)
        return result(make(sign,32767,high()));
    if end
    if b.significand == u64(0)
        local r:Result = result(make(sign,32767,high()));
        r.divideByZero = true;
        return r;
    if end
    if b.exponent == u16(32767) || a.significand == u64(0)
        return result(make(sign,0,u64(0)));
    if end
    local x:u64 = 0;
    local y:u64 = 0;
    local e:i32 = unpack(a,ref(x)) - unpack(b,ref(y));
    local remainder:u64 = 0;
    if x >= y
        remainder = x-y;
    else
        remainder = x-(y-x);
        e -= 1;
    if end
    local q:u64 = 1;
    for bit:i32=0; bit<63; bit++
        q = q << 1;
        local complement:u64 = y-remainder;
        if remainder >= complement
            q += u64(1);
            remainder -= complement;
        else
            remainder += remainder;
        if end
    for end
    local tail:u64 = 0;
    if remainder != u64(0)
        tail = 1;
        if remainder >= y-remainder
            tail = high();
            if remainder > y-remainder
                tail += u64(1);
            if end
        if end
    if end
    return normalized(sign,e,pair(q,tail),mode);
divide end

// Fixed, padding-free IEEE extended interchange. C ABI padding remains external.
global fn tryRead80(bytes:const ref u8[],offset:u64,order:binary.Order,output:ref Extended)->bool
    if offset > bytes.length || bytes.length-offset < u64(10)
        return false;
    if end
    local mantissa:u64 = 0;
    local header:u16 = 0;
    local headOffset:u64 = offset;
    local mantissaOffset:u64 = offset+u64(2);
    if order == binary.Order.LittleEndian
        headOffset = offset+u64(8);
        mantissaOffset = offset;
    if end
    assert(binary.tryReadU16(bytes,headOffset,order,ref(header)));
    assert(binary.tryReadU64(bytes,mantissaOffset,order,ref(mantissa)));
    local x:Extended = make((header & u16(32768)) != u16(0),i32(header & u16(32767)),mantissa);
    if !isCanonical(x)
        return false;
    if end
    output = x;
    return true;
tryRead80 end

global fn tryWrite80(bytes:ref u8[],offset:u64,order:binary.Order,x:Extended)->bool
    if !isCanonical(x) || offset > bytes.length || bytes.length-offset < u64(10)
        return false;
    if end
    local header:u16 = x.exponent;
    if x.negative
        header = header | u16(32768);
    if end
    local headOffset:u64 = offset;
    local mantissaOffset:u64 = offset+u64(2);
    if order == binary.Order.LittleEndian
        headOffset = offset+u64(8);
        mantissaOffset = offset;
    if end
    assert(binary.tryWriteU16(bytes,headOffset,order,header));
    assert(binary.tryWriteU64(bytes,mantissaOffset,order,x.significand));
    return true;
tryWrite80 end

global struct Narrow64
    value:f64;
    invalid:bool;
    overflow:bool;
    underflow:bool;
    inexact:bool;
Narrow64 end

global fn toF64(x:Extended,mode:Rounding)->Narrow64
    assert(isCanonical(x));
    local r:Narrow64
        value = 0.0;
        invalid = false;
        overflow = false;
        underflow = false;
        inexact = false;
    r end
    if x.exponent == u16(32767)
        if nanValue(x)
            r.invalid = signaling(x);
            r.value = f64.nan();
        else
            r.value = f64.infinity();
        if end
    else
        if x.significand != u64(0)
            local mantissa:u64 = 0;
            local exponent:i32 = unpack(x,ref(mantissa));
            local shift:i32 = 11;
            if exponent < -1022
                shift += -1022-exponent;
                exponent = -1022;
            if end
            local digits:Pair = shiftRight(pair(mantissa,u64(0)),shift);
            r.inexact = digits.lo != u64(0);
            if r.inexact
                local increment:bool = (mode == Rounding.Upward && !x.negative) ||
                                       (mode == Rounding.Downward && x.negative);
                if mode == Rounding.NearestEven
                    increment = digits.lo > high() || (digits.lo == high() && (digits.hi & u64(1)) != u64(0));
                if end
                if increment
                    digits.hi += u64(1);
                if end
            if end
            if digits.hi == u64(9007199254740992)
                digits.hi = u64(4503599627370496);
                exponent += 1;
            if end
            if exponent > 1023
                r.overflow = true;
                r.inexact = true;
                r.value = f64.maxFinite();
                if mode == Rounding.NearestEven || (mode == Rounding.Upward && !x.negative) ||
                   (mode == Rounding.Downward && x.negative)
                    r.value = f64.infinity();
                if end
            else
                r.value = math.ldexp(f64(digits.hi),exponent-52);
                r.underflow = r.inexact && digits.hi < u64(4503599627370496);
            if end
        if end
    if end
    if x.negative
        r.value = -r.value;
    if end
    return r;
toF64 end
)litrity"
                                                          R"litrity(
fn hexWord(word:u64)->string
    local digits:string = text.formatInteger(word,u32(16));
    return text.repeat("0",u64(16)-digits.bytes.length)+digits;
hexWord end

global fn formatHex(x:Extended)->string
    assert(isCanonical(x));
    local sign:string = "";
    if x.negative
        sign = "-";
    if end
    if x.exponent == u16(32767)
        if x.significand == high()
            return sign+"inf";
        elseif x.significand == (high() | (high() >> 1))
            return sign+"nan";
        if end
        return sign+"nan(0x"+hexWord(x.significand)+")";
    if end
    if x.significand == u64(0)
        return sign+"0x0p+0";
    if end
    local fraction:string = hexWord((x.significand & (high()-u64(1))) << 1);
    if x.exponent == u16(0)
        return sign+"0x0."+fraction+"p-16382";
    if end
    local exponent:i32 = i32(x.exponent)-16383;
    local exponentSign:string = "";
    if exponent >= 0
        exponentSign = "+";
    if end
    return sign+"0x1."+fraction+"p"+exponentSign+text.formatInteger(exponent,u32(10));
formatHex end

fn readWord(input:string, start:u64, output:ref u64)->bool
    local bits64:u64 = 0;
    for i:u64=0; i<u64(16); i++
        local c:u8 = input.bytes[start+i];
        local nibble:u64 = 0;
        if c >= u8(48) && c <= u8(57)
            nibble = u64(c)-u64(48);
        elseif c >= u8(97) && c <= u8(102)
            nibble = u64(c)-u64(87);
        else
            return false;
        if end
        bits64 = (bits64 << 4) | nibble;
    for end
    output = bits64;
    return true;
readWord end

global fn tryParseHex(input:string, output:ref Extended)->bool
    if input.bytes.length == u64(0) || input.bytes.length > u64(28)
        return false;
    if end
    local sign:bool = input.bytes[0] == u8(45);
    local s:string = input;
    if sign
        s = input.bytes.substring(u64(1),input.bytes.length-u64(1));
    if end
    if s == "0x0p+0"
        output = make(sign,0,u64(0));
        return true;
    elseif s == "inf"
        output = make(sign,32767,high());
        return true;
    elseif s == "nan"
        output = make(sign,32767,high() | (high() >> 1));
        return true;
    if end
    local word:u64 = 0;
    if s.startsWith("nan(0x")
        if s.bytes.length != u64(23) || s.bytes[22] != u8(41) || !readWord(s,u64(6),ref(word))
            return false;
        if end
        if word <= high() || word == (high() | (high() >> 1))
            return false;
        if end
        output = make(sign,32767,word);
        return true;
    if end
    if s.bytes.length < u64(23) || s.bytes.length > u64(27) || s.bytes[20] != u8(112)
        return false;
    if end
    local normal:bool = s.startsWith("0x1.");
    if !normal && !s.startsWith("0x0.")
        return false;
    if end
    if !readWord(s,u64(4),ref(word)) || (word & u64(1)) != u64(0)
        return false;
    if end
    local expNegative:bool = s.bytes[21] == u8(45);
    if !expNegative && s.bytes[21] != u8(43)
        return false;
    if end
    if s.bytes[22] == u8(48) && (expNegative || s.bytes.length > u64(23))
        return false;
    if end
    local exponent:i32 = 0;
    for p:u64=22; p<s.bytes.length; p++
        local c:u8 = s.bytes[p];
        if c < u8(48) || c > u8(57)
            return false;
        if end
        exponent = exponent*10+i32(c)-48;
    for end
    if expNegative
        exponent = -exponent;
    if end
    if normal
        if exponent < -16382 || exponent > 16383
            return false;
        if end
        output = make(sign,exponent+16383,high() | (word >> 1));
    else
        if exponent != -16382 || word == u64(0)
            return false;
        if end
        output = make(sign,0,word >> 1);
    if end
    return true;
tryParseHex end
)litrity"
                                                          R"litrity(
fn decimalDigit(input:string, p:u64)->bool
    return p < input.bytes.length && input.bytes[p] >= u8(48) && input.bytes[p] <= u8(57);
decimalDigit end

fn multiplyWords(words:ref u32[], scale:u32, addend:u32)
    local carry:u64 = u64(addend);
    for i:u64=0; i<words.length; i++
        local product:u64 = u64(words[i])*u64(scale)+carry;
        words[i] = u32(product & u64(4294967295));
        carry = product >> 32;
    for end
    if carry != u64(0)
        words.push(u32(carry));
    if end
multiplyWords end

fn scaleByFive(words:ref u32[], power:i32)
    local left:i32 = power;
    while left >= 13
        multiplyWords(words,u32(1220703125),u32(0));
        left -= 13;
    while end
    local tail:u32 = 1;
    while left > 0
        tail *= u32(5);
        left--;
    while end
    if tail > u32(1)
        multiplyWords(words,tail,u32(0));
    if end
scaleByFive end

fn wordBits(words:ref u32[])->i32
    return i32(words.length)*32-i32(bits.countLeadingZeros(words[words.length-u64(1)]));
wordBits end

fn shiftWords(words:ref u32[], count:i32)
    if count == 0
        return;
    if end
    local whole:u64 = u64(count / i32(32));
    local residual:i32 = count % 32;
    if residual > 0
        multiplyWords(words,u32(1) << residual,u32(0));
    if end
    if whole != u64(0)
        local old:u64 = words.length;
        words.resize(old+whole,u32(0));
        while old > u64(0)
            old--;
            words[old+whole] = words[old];
        while end
        for i:u64=0; i<whole; i++
            words[i]=0;
        for end
    if end
shiftWords end

fn atLeast(left:ref u32[], right:const ref u32[])->bool
    if left.length != right.length
        return left.length > right.length;
    if end
    local i:u64 = left.length;
    while i > u64(0)
        i--;
        if left[i] != right[i]
            return left[i] > right[i];
        if end
    while end
    return true;
atLeast end

fn subtractWords(left:ref u32[], right:const ref u32[])
    local borrow:u64 = 0;
    for i:u64=0; i<right.length || borrow != u64(0); i++
        local sub:u64=borrow;
        if i < right.length
            sub += u64(right[i]);
        if end
        local a:u64=u64(left[i]);
        borrow=0;
        if a < sub
            a += u64(4294967296);
            borrow=1;
        if end
        left[i]=u32(a-sub);
    for end
    local endAt:u64=left.length;
    while endAt > u64(0) && left[endAt-u64(1)] == u32(0)
        endAt--;
    while end
    left.resize(endAt,u32(0));
subtractWords end

// Combine two signed counts without losing cancellation in a very long exponent.
fn decimalOrder(whole:u64, first:u64, exponent:u64, negativeExponent:bool)->i32
    local negative:bool=whole <= first;
    local magnitude:u64=0;
    if negative
        magnitude=first-whole+u64(1);
    else
        magnitude=whole-first-u64(1);
    if end
    if negative==negativeExponent
        magnitude=math.min(magnitude,u64(10000))+math.min(exponent,u64(10000));
    elseif magnitude >= exponent
        magnitude-=exponent;
    else
        negative=negativeExponent;
        magnitude=exponent-magnitude;
    if end
    local bounded:i32=i32(math.min(magnitude,u64(10000)));
    if negative
        return -bounded;
    if end
    return bounded;
decimalOrder end

fn roundedDecimal(sign:bool, words:ref u32[], scale:i32, lost:bool, mode:Rounding)->Result
    local denominator:u32[]=[1];
    if scale >= 0
        scaleByFive(words,scale);
    else
        scaleByFive(ref(denominator),-scale);
    if end
    local shift:i32=wordBits(words)-wordBits(ref(denominator));
    if shift >= 0
        shiftWords(ref(denominator),shift);
    else
        shiftWords(words,-shift);
    if end
    if !atLeast(words,const ref(denominator))
        multiplyWords(words,u32(2),u32(0));
        shift--;
    if end
    local word:u64=0;
    for i:i32=0; i<64; i++
        // The quotient starts in [1,2), so no significant bit is shifted away.
        word=word << 1;
        if atLeast(words,const ref(denominator))
            word=word | u64(1);
            subtractWords(words,const ref(denominator));
        if end
        if words.length==u64(0)
            word=word << (63-i);
            break;
        if end
        multiplyWords(words,u32(2),u32(0));
    for end
    local tail:u64=0;
    if atLeast(words,const ref(denominator))
        tail=high();
        subtractWords(words,const ref(denominator));
    if end
    if lost || words.length!=u64(0)
        tail=tail | u64(1);
    if end
    return normalized(sign,shift+scale,pair(word,tail),mode);
roundedDecimal end

// A binary80 rounding boundary is a dyadic with denominator at most 2^16446.
// Its terminating decimal needs fewer than 12000 significant digits. The
// discarded suffix can therefore only distinguish equality from a higher value.
global fn tryParseDecimalPrefix(input:string, mode:Rounding, output:ref Result, consumed:ref u64)->bool
    local p:u64=0;
    scan.skipSpace(input,ref(p));
    local sign:bool=false;
    if p<input.bytes.length && (input.bytes[p]==u8(43) || input.bytes[p]==u8(45))
        sign=input.bytes[p]==u8(45);
        p++;
    if end
    local digitsStart:u64=p;
    local count:u64=0;
    local whole:u64=0;
    local first:u64=u64.maxValue();
    local last:u64=0;
    local point:bool=false;
    while p<input.bytes.length
        if decimalDigit(input,p)
            if input.bytes[p]!=u8(48)
                first=math.min(first,count);
                last=count;
            if end
            count++;
            if !point
                whole++;
            if end
        elseif !point && input.bytes[p]==u8(46)
            point=true;
        else
            break;
        if end
        p++;
    while end
    if count==u64(0)
        return false;
    if end
    local exponent:u64=0;
    local expSign:bool=false;
    if p<input.bytes.length && (input.bytes[p]==u8(101) || input.bytes[p]==u8(69))
        local q:u64=p+u64(1);
        if q<input.bytes.length && (input.bytes[q]==u8(43) || input.bytes[q]==u8(45))
            expSign=input.bytes[q]==u8(45);
            q++;
        if end
        if decimalDigit(input,q)
            local bound:u64=input.bytes.length+math.min(u64(10000),u64.maxValue()-input.bytes.length);
            while decimalDigit(input,q)
                local d:u64=u64(input.bytes[q])-u64(48);
                if exponent > (bound-d)/u64(10)
                    exponent=bound;
                else
                    exponent=exponent*u64(10)+d;
                if end
                q++;
            while end
            p=q;
        if end
    if end
    local answer:Result=result(make(sign,0,u64(0)));
    if first!=u64.maxValue()
        local order:i32=decimalOrder(whole,first,exponent,expSign);
        if order>=4933 || order <= -5000
            local binaryExponent:i32=16400;
            if order<0
                binaryExponent=-17000;
            if end
            answer=normalized(sign,binaryExponent,pair(high(),u64(1)),mode);
        else
            local kept:u64=math.min(last-first+u64(1),u64(12000));
            local words:u32[]=[];
            local q:u64=digitsStart;
            local seen:u64=0;
            local chunk:u32=0;
            local power:u32=1;
            while seen<first+kept
                local c:u8=input.bytes[q];
                q++;
                if c!=u8(46)
                    if seen>=first
                        chunk=chunk*u32(10)+u32(c)-u32(48);
                        power*=u32(10);
                        if power==u32(1000000000)
                            multiplyWords(ref(words),power,chunk);
                            chunk=0;
                            power=1;
                        if end
                    if end
                    seen++;
                if end
            while end
            if power!=u32(1)
                multiplyWords(ref(words),power,chunk);
            if end
            answer=roundedDecimal(sign,ref(words),order-i32(kept)+1,last-first>=kept,mode);
        if end
    if end
    output=answer;
    consumed=p;
    return true;
tryParseDecimalPrefix end
)litrity";
}
