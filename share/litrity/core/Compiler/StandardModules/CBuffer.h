#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardCBufferSource = R"litrity(
global enum Mode -> u8
    Immediate = 0, Full = 1, Line = 2
Mode end

global enum Status -> u8
    Ready = 0, Closed = 1, Failed = 2
Status end

global struct Writer
    mode:Mode;
    capacity:u64;
    sinceFlush:u64;
    status:Status;
Writer end

global fn create(mode:Mode,capacity:u64)->Writer
    assert(mode == Mode.Immediate || capacity > u64(0));
    local writer:Writer
        mode = mode;
        capacity = capacity;
        sinceFlush = 0;
        status = Status.Ready;
    writer end
    return writer;
create end

fn ready(writer:ref Writer)->bool
    if writer.status != Status.Ready
        return false;
    if end
    if writer.mode == Mode.Immediate
        assert(writer.sinceFlush == u64(0));
    else
        assert(writer.capacity > u64(0) && writer.sinceFlush < writer.capacity);
    if end
    return true;
ready end

global fn tryFlush(writer:ref Writer)->bool
    if !ready(writer)
        return false;
    if end
    writer.status = Status.Failed;
    if !io.tryFlush()
        return false;
    if end
    writer.sinceFlush = 0;
    writer.status = Status.Ready;
    return true;
tryFlush end

global fn tryClose(writer:ref Writer)->bool
    if writer.status == Status.Closed
        return true;
    if end
    if !tryFlush(writer)
        return false;
    if end
    writer.status = Status.Closed;
    return true;
tryClose end

// No payload lives in the writer. Mark failures before performing external writes.
global fn tryWrite(writer:ref Writer,bytes:const ref u8[])->bool
    if !ready(writer)
        return false;
    if end
    if bytes.length == u64(0)
        return true;
    if end
    writer.status = Status.Failed;
    if writer.mode == Mode.Immediate
        if !io.tryWriteChunkBuffered(bytes) || !io.tryFlush()
            return false;
        if end
        writer.status = Status.Ready;
        return true;
    if end
    local scratch:u8[] = [];
    local start:u64 = 0;
    while start < bytes.length
        local count:u64 = math.min(bytes.length-start,writer.capacity-writer.sinceFlush);
        // For a partial source span, cap the transfer scratch. Complete inputs pass by reference.
        if start != u64(0) || count != bytes.length || writer.mode == Mode.Line
            count = math.min(count,u64(16384));
        if end
        local line:bool = false;
        if writer.mode == Mode.Line
            for i:u64=0; i<count; i++
                if bytes[start+i] == u8(10)
                    count = i+u64(1);
                    line = true;
                    break;
                if end
            for end
        if end
        if start == u64(0) && count == bytes.length
            if !io.tryWriteChunkBuffered(bytes)
                return false;
            if end
        else
            scratch.resize(count,u8(0));
            scratch.copyFrom(bytes,u64(0),start,count);
            if !io.tryWriteChunkBuffered(const ref(scratch))
                return false;
            if end
        if end
        writer.sinceFlush += count;
        if line || writer.sinceFlush == writer.capacity
            if !io.tryFlush()
                return false;
            if end
            writer.sinceFlush = 0;
        if end
        start += count;
    while end
    writer.status = Status.Ready;
    return true;
tryWrite end

global fn tryWriteText(writer:ref Writer,value:string)->bool
    if !ready(writer)
        return false;
    if end
    if value.bytes.length == u64(0)
        return true;
    if end
    if writer.mode == Mode.Immediate
        writer.status = Status.Failed;
        if !io.tryWriteBuffered(value) || !io.tryFlush()
            return false;
        if end
        writer.status = Status.Ready;
        return true;
    if end
    // Large text uses a bounded byte window; a threshold may bisect a UTF-8 scalar.
    local part:u8[] = [];
    local start:u64 = 0;
    while start < value.bytes.length
        local count:u64 = math.min(value.bytes.length-start,u64(16384));
        part.resize(count,u8(0));
        for i:u64=0; i<count; i++
            part[i] = value.bytes[start+i];
        for end
        if !tryWrite(writer,const ref(part))
            return false;
        if end
        start += count;
    while end
    return true;
tryWriteText end
)litrity";
}
