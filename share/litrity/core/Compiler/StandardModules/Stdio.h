#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardStdioSource = R"litrity(
// C percent formatting for bounded byte arrays and streams.
global enum ArgKind -> u8
    Signed = 0, Unsigned = 1, Real = 2, Bytes = 3
ArgKind end

global struct Arg
    kind:ArgKind;
    integer:i64;
    magnitude:u64;
    number:f64;
    bytes:u8[];
Arg end

global fn signedValue(value:i64)->Arg
    local arg:Arg
        kind = ArgKind.Signed;
        integer = value;
        magnitude = 0;
        number = 0.0;
        bytes = [];
    arg end
    return arg;
signedValue end

global fn unsignedValue(value:u64)->Arg
    local arg:Arg
        kind = ArgKind.Unsigned;
        integer = 0;
        magnitude = value;
        number = 0.0;
        bytes = [];
    arg end
    return arg;
unsignedValue end

global fn realValue(value:f64)->Arg
    local arg:Arg
        kind = ArgKind.Real;
        integer = 0;
        magnitude = 0;
        number = value;
        bytes = [];
    arg end
    return arg;
realValue end

global fn bytesValue(value:u8[])->Arg
    local arg:Arg
        kind = ArgKind.Bytes;
        integer = 0;
        magnitude = 0;
        number = 0.0;
        bytes = value;
    arg end
    return arg;
bytesValue end

global fn stringValue(value:string)->Arg
    return bytesValue(text.encodeUtf8(value));
stringValue end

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

struct Sink
    prefix:u8[];
    limit:u64;
    total:u64;
Sink end

// Count the whole field, but materialize at most the requested byte prefix.
fn emitBytes(sink:ref Sink, source:const ref u8[], offset:u64, count:u64)
    local stored:u64 = math.min(count, sink.limit - sink.prefix.length);
    if stored != u64(0)
        local at:u64 = sink.prefix.length;
        sink.prefix.resize(at + stored,u8(0));
        sink.prefix.copyFrom(source,at,offset,stored);
    if end
    sink.total += count;
emitBytes end

fn padding(sink:ref Sink, count:u64, byte:u8)
    local stored:u64 = math.min(count,sink.limit-sink.prefix.length);
    if stored != u64(0)
        sink.prefix.resize(sink.prefix.length+stored,byte);
    if end
    sink.total += count;
padding end

struct Field
    left:bool = false;
    plus:bool = false;
    space:bool = false;
    alternate:bool = false;
    zero:bool = false;
    width:u64 = 0;
    precision:i64 = -1;
    narrowBits:u32 = 0;
    fractionZeros:u64 = 0;
    exponentOffset:u64 = 0;
Field end

fn peek(fmt:string, p:u64)->u8
    if p == fmt.bytes.length
        return 0;
    if end
    return fmt.bytes[p];
peek end

fn fieldSize(fmt:string, p:ref u64, args:const ref Arg[], index:ref u64, size:ref i64)->bool
    if p < fmt.bytes.length && fmt.bytes[p] == u8(42)
        if index == args.length || args[index].kind != ArgKind.Signed
            return false;
        if end
        size = args[index].integer;
        index++;
        p++;
        return size >= i64(i32.minValue()) && size <= i64(i32.maxValue());
    if end
    size = 0;
    while p < fmt.bytes.length && digit(fmt.bytes[p]) < u32(10)
        size = size*i64(10) + i64(digit(fmt.bytes[p]));
        if size > i64(2147483647)
            return false;
        if end
        p++;
    while end
    return true;
fieldSize end

fn writeField(sink:ref Sink, field:Field, prefix:string, data:const ref u8[], count:u64, zeros:u64)
    local marker:u64 = prefix.bytes.length;
    local length:u64 = marker + zeros + count + field.fractionZeros;
    local pad:u64 = 0;
    if field.width > length
        pad = field.width - length;
    if end
    if !field.left && !field.zero
        padding(sink,pad,u8(32));
    if end
    for i:u64=0; i<marker; i++
        padding(sink,u64(1),prefix.bytes[i]);
    for end
    if !field.left && field.zero
        padding(sink,pad,u8(48));
    if end
    padding(sink,zeros,u8(48));
    if field.fractionZeros == u64(0)
        emitBytes(sink,data,u64(0),count);
    else
        emitBytes(sink,data,u64(0),field.exponentOffset);
        padding(sink,field.fractionZeros,u8(48));
        emitBytes(sink,data,field.exponentOffset,count-field.exponentOffset);
    if end
    if field.left
        padding(sink,pad,u8(32));
    if end
writeField end

fn signPrefix(field:Field, negative:bool)->string
    if negative
        return "-";
    if end
    if field.plus
        return "+";
    if end
    if field.space
        return " ";
    if end
    return "";
signPrefix end

fn integerField(sink:ref Sink, field:Field, conv:u8, arg:const ref Arg)->bool
    local style:Field = field;
    local number:u64 = arg.magnitude;
    local prefix:string = "";
    local radix:u32 = 10;
    if conv == u8(100) || conv == u8(105)
        if arg.kind != ArgKind.Signed
            return false;
        if end
        local n:i64 = arg.integer;
        if style.narrowBits != u32(0)
            local modulus:i64 = i64(256);
            if style.narrowBits == u32(16)
                modulus = 65536;
            if end
            n = n % modulus;
            if n < i64(0)
                n += modulus;
            if end
            if n >= modulus/i64(2)
                n -= modulus;
            if end
        if end
        prefix = signPrefix(style,n < i64(0));
        if n < i64(0)
            number = u64(-(n+i64(1))) + u64(1);
        else
            number = u64(n);
        if end
    else
        if arg.kind != ArgKind.Unsigned
            return false;
        if end
        if style.narrowBits == u32(8)
            number = number % u64(256);
        elseif style.narrowBits == u32(16)
            number = number % u64(65536);
        if end
        if conv == u8(120) || conv == u8(88)
            radix = 16;
            if style.alternate && number != u64(0)
                prefix = "0x";
                if conv == u8(88)
                    prefix = "0X";
                if end
            if end
        else
            if conv == u8(111)
                radix = 8;
            if end
        if end
    if end
    local base:u64 = u64(radix);
    local shortNumber:bool = number < base * base;
    local spelling:string = "";
    local used:u64 = 1;
    if shortNumber
        if number >= base
            used = 2;
        if end
    else
        spelling = text.formatInteger(number,radix);
        if conv == u8(88)
            spelling = spelling.toUpper();
        if end
        used = spelling.bytes.length;
    if end
    if number == u64(0) && style.precision == i64(0)
        used = 0;
    if end
    local zeros:u64 = 0;
    if style.precision >= i64(0)
        style.zero = false;
        if u64(style.precision) > used
            zeros = u64(style.precision) - used;
        if end
    if end
    if radix == u32(8) && style.alternate && zeros == u64(0) && (number != u64(0) || used == u64(0))
        zeros = 1;
    if end
    if !shortNumber
        local raw:u8[] = text.encodeUtf8(spelling);
        writeField(sink,style,prefix,const ref(raw),used,zeros);
        return true;
    if end
    // Write at most two digits directly. Keep wide-number conversion in the native text kernel.
    local payload:u64 = prefix.bytes.length + zeros + used;
    local width:u64 = math.max(payload,style.width);
    sink.total += width;
    local pos:u64 = sink.prefix.length;
    local stop:u64 = pos + math.min(width,sink.limit-pos);
    if pos == stop
        return true;
    if end
    if !style.left && !style.zero && width > payload
        pos += math.min(stop-pos,width-payload);
        sink.prefix.resize(pos,u8(32));
    if end
    for i:u64=0; i<prefix.bytes.length && pos<stop; i++
        sink.prefix.push(prefix.bytes[i]);
        pos++;
    for end
    if style.zero && !style.left
        zeros += width-payload;
    if end
    if pos < stop && zeros != u64(0)
        pos += math.min(stop-pos,zeros);
        sink.prefix.resize(pos,u8(48));
    if end
    local digits:u64 = math.min(used,stop-pos);
    if digits != u64(0)
        local offset:u64 = pos;
        pos += digits;
        sink.prefix.resize(pos,u8(0));
        while used > digits
            number = number / base;
            used--;
        while end
        local alpha:u8 = 87;
        if conv == u8(88)
            alpha = 55;
        if end
        while digits > u64(0)
            digits--;
            local d:u8 = u8(number % base);
            number = number / base;
            if d < u8(10)
                sink.prefix[offset+digits] = d + u8(48);
            else
                sink.prefix[offset+digits] = d + alpha;
            if end
        while end
    if end
    if pos < stop
        sink.prefix.resize(stop,u8(32));
    if end
    return true;
integerField end
)litrity"
                                                         R"litrity(
// The exact binary64 mantissa occupies at most 13 hex fractional digits.
fn hexField(value:f64, precision:i64, alternate:bool, extra:ref u64)->string
    local exact:string = text.formatHex(value);
    if !value.isFinite()
        return exact;
    if end
    local exponent:u64 = 3;
    local mantissa:u64 = u64(digit(exact.bytes[2]));
    local fraction:u64 = 0;
    if exact.bytes[exponent] == u8(46)
        exponent++;
        while exact.bytes[exponent] != u8(112)
            mantissa = mantissa*u64(16)+u64(digit(exact.bytes[exponent]));
            exponent++;
            fraction++;
        while end
    if end
    local kept:u64 = fraction;
    if precision >= i64(0)
        kept = math.min(fraction,u64(precision));
        extra = u64(precision)-kept;
    if end
    if kept < fraction
        local divisor:u64 = 1;
        for i:u64=kept; i<fraction; i++
            divisor *= u64(16);
        for end
        local discarded:u64 = mantissa % divisor;
        mantissa = mantissa / divisor;
        if discarded > divisor/u64(2) || (discarded == divisor/u64(2) && mantissa % u64(2) == u64(1))
            mantissa++;
        if end
    if end
    local digits:string = text.formatInteger(mantissa,u32(16));
    local result:string = "0x" + digits.bytes.substring(u64(0),u64(1));
    if kept > u64(0) || extra > u64(0) || alternate
        result = result + "." + digits.bytes.substring(u64(1),digits.bytes.length-u64(1));
    if end
    return result + exact.bytes.substring(exponent,exact.bytes.length-exponent);
hexField end

fn floatField(sink:ref Sink, field:Field, conv:u8, arg:const ref Arg)->bool
    if arg.kind != ArgKind.Real
        return false;
    if end
    local style:text.NumberStyle = text.numberStyle();
    style.alternate = field.alternate;
    local precision:u32 = 6;
    if field.precision >= i64(0)
        precision = u32(field.precision);
    if end
    local lower:u8 = conv;
    if lower >= u8(65) && lower <= u8(90)
        lower += u8(32);
    if end
    local absolute:f64 = math.copySign(arg.number,1.0);
    local rendered:string = "";
    local layout:Field = field;
    // Beyond 1100 digits every binary64 decimal expansion has terminated.
    // Count remaining zeroes without building potentially gigabytes of scratch.
    local bounded:u32 = math.min(precision,u32(1100));
    if lower == u8(102)
        rendered = text.formatFixed(absolute,bounded,const ref(style));
    elseif lower == u8(101)
        rendered = text.formatScientific(absolute,bounded,const ref(style));
    elseif lower == u8(103)
        if bounded == u32(0)
            bounded = 1;
        if end
        rendered = text.formatGeneral(absolute,bounded,const ref(style));
    else
        rendered = hexField(absolute,field.precision,field.alternate,ref(layout.fractionZeros));
    if end
    if lower != u8(97) && precision > bounded && absolute.isFinite() && (lower != u8(103) || field.alternate)
        layout.fractionZeros = u64(precision - bounded);
    if end
    if lower != conv
        rendered = rendered.toUpper();
    if end
    local prefix:string = signPrefix(field,math.signBit(arg.number));
    if rendered.bytes.length >= u64(2) && rendered.bytes[0] == u8(48) &&
        (rendered.bytes[1] == u8(120) || rendered.bytes[1] == u8(88))
        prefix = prefix + rendered.bytes.substring(u64(0),u64(2));
        rendered = rendered.bytes.substring(u64(2),rendered.bytes.length-u64(2));
    if end
    if !arg.number.isFinite()
        layout.zero = false;
    if end
    local raw:u8[] = text.encodeUtf8(rendered);
    if layout.fractionZeros != u64(0)
        layout.exponentOffset = raw.length;
        if lower != u8(102)
            local marker:u8 = u8(101);
            if lower == u8(97)
                marker = u8(112);
            if end
            for i:u64=0; i<raw.length; i++
                if raw[i] == marker || raw[i] == marker-u8(32)
                    layout.exponentOffset = i;
                    break;
                if end
            for end
        if end
    if end
    writeField(sink,layout,prefix,const ref(raw),raw.length,u64(0));
    return true;
floatField end

fn wideField(sink:ref Sink, field:Field, conv:u8, arg:const ref Arg)->bool
    local layout:Field = field;
    layout.zero = false;
    if conv == u8(99)
        local scalar:u64 = arg.magnitude;
        if arg.kind == ArgKind.Signed
            if arg.integer < i64(0)
                return false;
            if end
            scalar = u64(arg.integer);
        else
            if arg.kind != ArgKind.Unsigned
                return false;
            if end
        if end
        if field.precision >= i64(0) || scalar > u64(1114111) || (scalar >= u64(55296) && scalar <= u64(57343))
            return false;
        if end
        local bytes:u8[] = text.encodeUtf8(string(char(u32(scalar))));
        writeField(sink,layout,"",const ref(bytes),bytes.length,u64(0));
        return true;
    if end
    if arg.kind != ArgKind.Bytes
        return false;
    if end
    local limit:u64 = arg.bytes.length;
    if field.precision >= i64(0)
        limit = math.min(limit,u64(field.precision));
    if end
    local at:u64 = 0;
    while at < limit
        local b:u8 = arg.bytes[at];
        if b == u8(0)
            break;
        if end
        local width:u64 = 1;
        if b >= u8(128)
            if b < u8(194) || b > u8(244)
                return false;
            if end
            width = u64(2);
            if b >= u8(224)
                width = u64(3);
                if b >= u8(240)
                    width = u64(4);
                if end
            if end
            if width > arg.bytes.length - at
                return false;
            if end
            if width > limit - at
                break;
            if end
            local second:u8 = arg.bytes[at + u64(1)];
            if (b == u8(224) && second < u8(160)) || (b == u8(237) && second > u8(159))
                return false;
            if end
            if (b == u8(240) && second < u8(144)) || (b == u8(244) && second > u8(143))
                return false;
            if end
            for i:u64=u64(1); i<width; i++
                local next:u8 = arg.bytes[at + i];
                if next < u8(128) || next > u8(191)
                    return false;
                if end
            for end
        if end
        at += width;
    while end
    writeField(sink,layout,"",const ref(arg.bytes),at,u64(0));
    return true;
wideField end

fn conversion(sink:ref Sink, field:Field, conv:u8, wide:bool, arg:const ref Arg)->bool
    if wide
        return wideField(sink,field,conv,arg);
    if end
    if conv == u8(100) || conv == u8(105) || conv == u8(117) || conv == u8(111) ||
        conv == u8(120) || conv == u8(88)
        return integerField(sink,field,conv,arg);
    if end
    if conv == u8(102) || conv == u8(70) || conv == u8(101) || conv == u8(69) ||
        conv == u8(103) || conv == u8(71) || conv == u8(97) || conv == u8(65)
        return floatField(sink,field,conv,arg);
    if end
    local layout:Field = field;
    layout.zero = false;
    if conv == u8(115) && arg.kind == ArgKind.Bytes
        local limit:u64 = arg.bytes.length;
        if field.precision >= i64(0)
            limit = math.min(limit,u64(field.precision));
        if end
        local count:u64 = 0;
        while count < limit && arg.bytes[count] != u8(0)
            count++;
        while end
        writeField(sink,layout,"",const ref(arg.bytes),count,u64(0));
        return true;
    if end
    if conv == u8(99) && arg.kind == ArgKind.Signed
        local byte:i64 = arg.integer % i64(256);
        if byte < i64(0)
            byte += i64(256);
        if end
        local raw:u8[] = [u8(byte)];
        writeField(sink,layout,"",const ref(raw),u64(1),u64(0));
        return true;
    if end
    return false;
conversion end

fn outputSink(limit:u64)->Sink
    local sink:Sink
        prefix = [];
        limit = limit;
        total = 0;
    sink end
    return sink;
outputSink end

fn render(sink:ref Sink, fmt:string, args:const ref Arg[])->i32
    local p:u64 = 0;
    local index:u64 = 0;
    while peek(fmt,p) != u8(0)
        local c:u8 = fmt.bytes[p];
        p++;
        if c != u8(37)
            padding(sink,u64(1),c);
        else
            if peek(fmt,p) == u8(37)
                padding(sink,u64(1),u8(37));
                p++;
            else
                local field:Field
                    default;
                field end
                while true
                    c = peek(fmt,p);
                    if c == u8(45)
                        field.left = true;
                    elseif c == u8(43)
                        field.plus = true;
                    elseif c == u8(32)
                        field.space = true;
                    elseif c == u8(35)
                        field.alternate = true;
                    elseif c == u8(48)
                        field.zero = true;
                    else
                        break;
                    if end
                    p++;
                while end
                local width:i64 = 0;
                if !fieldSize(fmt,ref(p),args,ref(index),ref(width))
                    return -1;
                if end
                if width < i64(0)
                    field.left = true;
                    width = -width;
                if end
                field.width = u64(width);
                if peek(fmt,p) == u8(46)
                    p++;
                    if !fieldSize(fmt,ref(p),args,ref(index),ref(field.precision))
                        return -1;
                    if end
                if end
                // Fixed-width values carry no C ABI. h/hh request explicit 16/8-bit conversion.
                c = peek(fmt,p);
                local length:u8 = 0;
                if c == u8(106) || c == u8(122) || c == u8(116)
                    length = 1;
                    p++;
                elseif c == u8(104)
                    length = 1;
                    field.narrowBits = 16;
                    p++;
                    if peek(fmt,p) == u8(104)
                        field.narrowBits = 8;
                        p++;
                    if end
                elseif c == u8(108)
                    p++;
                    length = 2;
                    if peek(fmt,p) == u8(108)
                        length = 1;
                        p++;
                    if end
                if end
                c = peek(fmt,p);
                if c == u8(0) || index == args.length
                    return -1;
                if end
                if length == u8(1) && c != u8(100) && c != u8(105) && c != u8(117) && c != u8(111) &&
                    c != u8(120) && c != u8(88)
                    return -1;
                if end
                local wide:bool = length == u8(2) && (c == u8(99) || c == u8(115));
                if !conversion(sink,field,c,wide,const ref(args[index]))
                    return -1;
                if end
                index++;
                p++;
            if end
        if end
        if sink.total > u64(2147483647)
            return -1;
        if end
    while end
    return i32(sink.total);
render end

)litrity"
                                                         R"litrity(
fn renderBounded(destination:ref u8[], fmt:string, args:const ref Arg[])->i32
    local limit:u64 = destination.length;
    if limit != u64(0)
        limit--;
    if end
    local sink:Sink = outputSink(limit);
    local count:i32 = render(ref(sink),fmt,args);
    if count >= 0 && destination.length != u64(0)
        if sink.prefix.length != u64(0)
            destination.copyFrom(const ref(sink.prefix),u64(0),u64(0),sink.prefix.length);
        if end
        destination[sink.prefix.length] = u8(0);
    if end
    return count;
renderBounded end

// A single fixed-width decimal conversion can be validated before writing
// directly into the destination. All other formats use the transactional sink.
global fn snprintf(destination:ref u8[], fmt:string, args:const ref Arg[])->i32
    local length:u64 = fmt.bytes.length;
    if length < u64(2) || length > u64(12) || fmt.bytes[0] != u8(37)
        return renderBounded(destination,fmt,args);
    if end
    local last:u64 = length-u64(1);
    local conv:u8 = fmt.bytes[last];
    if conv != u8(100) && conv != u8(105) && conv != u8(117)
        return renderBounded(destination,fmt,args);
    if end
    local width:u64 = 0;
    for at:u64=1; at<last; at++
        local c:u8 = fmt.bytes[at];
        if c < u8(48) || c > u8(57)
            return renderBounded(destination,fmt,args);
        if end
        width = width*u64(10)+u64(c-u8(48));
    for end
    if width > u64(2147483647)
        return -1;
    if end
    if args.length == u64(0)
        return -1;
    if end
    local negative:bool = false;
    local magnitude:u64 = 0;
    if conv == u8(117)
        if args[0].kind != ArgKind.Unsigned
            return -1;
        if end
        magnitude = args[0].magnitude;
    else
        if args[0].kind != ArgKind.Signed
            return -1;
        if end
        local value:i64 = args[0].integer;
        negative = value < i64(0);
        if negative
            magnitude = u64(-(value+i64(1)))+u64(1);
        else
            magnitude = u64(value);
        if end
    if end
    local digits:u64 = 1;
    local leading:u64 = magnitude;
    while leading >= u64(10)
        leading /= u64(10);
        digits++;
    while end
    local size:u64 = digits;
    if negative
        size++;
    if end
    local count:u64 = math.max(width,size);
    if destination.length == u64(0)
        return i32(count);
    if end
    local stop:u64 = math.min(count,destination.length-u64(1));
    local start:u64 = count-digits;
    local pad:u8 = 32;
    local sign:u64 = start;
    if fmt.bytes[1] == u8(48)
        pad = 48;
        sign = 0;
    elseif negative
        sign--;
    if end
    local padEnd:u64 = math.min(start,stop);
    if padEnd > u64(32)
        if padEnd > u64(1024) || stop < destination.length-u64(1)
            // The sink bulk-resizes large runs and preserves any untouched suffix.
            return renderBounded(destination,fmt,args);
        if end
        destination.fill(pad);
    else
        for p:u64=0; p<padEnd; p++
            destination[p] = pad;
        for end
    if end
    if negative && sign < stop
        destination[sign] = 45;
    if end
    if start < stop
        for p:u64=stop; p<count; p++
            magnitude /= u64(10);
        for end
        local endAt:u64 = stop;
        while endAt > start
            endAt--;
            destination[endAt] = u8(magnitude%u64(10))+u8(48);
            magnitude /= u64(10);
        while end
    if end
    destination[stop] = 0;
    return i32(count);
snprintf end

global fn formatBytes(fmt:string, args:const ref Arg[], output:ref u8[])->i32
    local sink:Sink = outputSink(u64(2147483647));
    local count:i32 = render(ref(sink),fmt,args);
    if count >= 0
        output = sink.prefix;
    if end
    return count;
formatBytes end

global fn printf(fmt:string, args:const ref Arg[])->i32
    local bytes:u8[] = [];
    local count:i32 = formatBytes(fmt,args,ref(bytes));
    if count >= 0 && !io.tryWriteChunkBuffered(const ref(bytes))
        return -1;
    if end
    return count;
printf end

global fn fprintf(stream:ref file.Stream, fmt:string, args:const ref Arg[])->i32
    local bytes:u8[] = [];
    local count:i32 = formatBytes(fmt,args,ref(bytes));
    if count >= 0 && !file.tryWriteChunk(stream,const ref(bytes))
        return -1;
    if end
    return count;
fprintf end
)litrity";
}
