#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardCStreamSource = R"litrity(
global enum EndStatus -> u8
    None = 0, EndOrError = 1, Confirmed = 2
EndStatus end

global struct Stream
    handle:file.Stream;
    temporary:bool;
    readable:bool;
    observedEnd:EndStatus;
    observedError:bool;
Stream end

global fn closed()->Stream
    local value:Stream
        handle = file.closedStream();
        temporary = false;
        readable = false;
        observedEnd = EndStatus.None;
        observedError = false;
    value end
    return value;
closed end

global fn endStatus(stream:const ref Stream)->EndStatus
    return stream.observedEnd;
endStatus end

global fn hasError(stream:const ref Stream)->bool
    return stream.observedError;
hasError end

global fn clear(stream:ref Stream)
    stream.observedEnd = EndStatus.None;
    stream.observedError = false;
clear end

global fn isOpen(stream:const ref Stream)->bool
    return file.isOpen(const ref(stream.handle));
isOpen end

global fn tryOpen(path:string, mode:file.OpenMode, stream:ref Stream)->bool
    if !file.tryOpen(path,mode,ref(stream.handle))
        return false;
    if end
    stream.temporary = false;
    stream.readable = mode != file.OpenMode.Write && mode != file.OpenMode.Append;
    clear(stream);
    return true;
tryOpen end

global fn tryTemporary(stream:ref Stream)->bool
    if !file.tryTemporary(ref(stream.handle))
        return false;
    if end
    stream.temporary = true;
    stream.readable = true;
    clear(stream);
    return true;
tryTemporary end

fn recordEnd(stream:ref Stream)
    if stream.temporary
        stream.observedEnd = EndStatus.Confirmed;
    else
        stream.observedEnd = EndStatus.EndOrError;
    if end
recordEnd end

global fn tryRead(stream:ref Stream, maximum:u64, bytes:ref u8[])->bool
    if !file.tryReadChunk(ref(stream.handle),maximum,bytes)
        stream.observedError = true;
        return false;
    if end
    if bytes.length < maximum
        recordEnd(stream);
    if end
    return true;
tryRead end

global fn readLine(stream:ref Stream, line:ref string)->file.ReadStatus
    if file.tryReadLine(ref(stream.handle),line)
        return file.ReadStatus.Data;
    if end
    local status:file.ReadStatus = file.lastReadStatus(const ref(stream.handle));
    if status == file.ReadStatus.End
        recordEnd(stream);
    else
        stream.observedError = true;
    if end
    return status;
readLine end

global struct LineResult
    status:file.ReadStatus;
    count:u64;
LineResult end

fn lineResult(status:file.ReadStatus, count:u64)->LineResult
    local result:LineResult
        status = status;
        count = count;
    result end
    return result;
lineResult end

fn checkLineCapacity(stream:ref Stream, capacity:u64)
    assert(capacity > u64(0));
    if capacity == u64(1)
        // No underlying read checks mode or closed state on this path.
        assert(stream.readable && file.isOpen(const ref(stream.handle)));
    if end
checkLineCapacity end

global fn readLineBytes(stream:ref Stream, destination:ref u8[])->LineResult
    checkLineCapacity(stream,destination.length);
    local limit:u64 = destination.length-u64(1);
    if limit == u64(0)
        destination[0] = 0;
        return lineResult(file.ReadStatus.Data,u64(0));
    if end
    local reader:file.Stream = stream.handle;
    local data:u8[] = [];
    local chunk:u8[] = [];
    local sawEnd:bool = false;
    while data.length < limit
        local request:u64 = math.min(limit-data.length,u64(4096));
        if !file.tryReadChunk(ref(reader),request,ref(chunk))
            stream.observedError = true;
            return lineResult(file.ReadStatus.IoError,u64(0));
        if end
        local length:u64 = 0;
        local foundLF:bool = false;
        while length < chunk.length
            foundLF = chunk[length] == u8(10);
            length++;
            if foundLF
                break;
            if end
        while end
        if data.length == u64(0) && length == chunk.length
            data = chunk;
        else
            local start:u64 = data.length;
            data.resize(start+length,u8(0));
            data.copyFrom(const ref(chunk),start,u64(0),length);
        if end
        if foundLF
            local unread:u64 = chunk.length-length;
            if unread > u64(0) && !file.trySeekRelative(ref(reader),-i64(unread))
                stream.observedError = true;
                return lineResult(file.ReadStatus.IoError,u64(0));
            if end
            break;
        if end
        if chunk.length < request
            sawEnd = true;
            break;
        if end
    while end
    if sawEnd
        recordEnd(stream);
        if data.length == u64(0)
            return lineResult(file.ReadStatus.End,u64(0));
        if end
    if end
    destination.copyFrom(const ref(data),u64(0),u64(0),data.length);
    destination[data.length] = 0;
    stream.handle = reader;
    return lineResult(file.ReadStatus.Data,data.length);
readLineBytes end

global fn readLineScalars(stream:ref Stream, destination:ref char[])->LineResult
    checkLineCapacity(stream,destination.length);
    local limit:u64 = destination.length-u64(1);
    if limit == u64(0)
        destination[0] = '\0';
        return lineResult(file.ReadStatus.Data,u64(0));
    if end
    local reader:file.Stream = stream.handle;
    local data:char[] = [];
    while data.length < limit
        local scalar:char = '\0';
        if !file.tryReadChar(ref(reader),ref(scalar))
            local status:file.ReadStatus = file.lastReadStatus(const ref(reader));
            if status != file.ReadStatus.End
                stream.observedError = true;
                return lineResult(status,u64(0));
            if end
            recordEnd(stream);
            if data.length == u64(0)
                return lineResult(status,u64(0));
            if end
            break;
        if end
        data.push(scalar);
        if scalar == '\n'
            break;
        if end
    while end
    destination.copyFrom(const ref(data),u64(0),u64(0),data.length);
    destination[data.length] = '\0';
    stream.handle = reader;
    return lineResult(file.ReadStatus.Data,data.length);
readLineScalars end

global fn write(stream:ref Stream, bytes:const ref u8[])->io.WriteResult
    local result:io.WriteResult = file.writeChunkResult(ref(stream.handle),bytes);
    if result.status == io.WriteStatus.IoError
        stream.observedError = true;
    if end
    return result;
write end

global fn writeText(stream:ref Stream, textValue:string)->io.WriteResult
    local result:io.WriteResult = file.writeTextResult(ref(stream.handle),textValue);
    if result.status == io.WriteStatus.IoError
        stream.observedError = true;
    if end
    return result;
writeText end

fn recordSeek(stream:ref Stream, success:bool)->bool
    if success
        stream.observedEnd = EndStatus.None;
    else
        stream.observedError = true;
    if end
    return success;
recordSeek end

global fn trySeek(stream:ref Stream, absoluteByte:u64)->bool
    local ok:bool = file.trySeek(ref(stream.handle),absoluteByte);
    return recordSeek(stream,ok);
trySeek end

global fn trySeekRelative(stream:ref Stream, offset:i64)->bool
    local ok:bool = file.trySeekRelative(ref(stream.handle),offset);
    return recordSeek(stream,ok);
trySeekRelative end

global fn trySeekEnd(stream:ref Stream, offset:i64)->bool
    local ok:bool = file.trySeekEnd(ref(stream.handle),offset);
    return recordSeek(stream,ok);
trySeekEnd end

global fn tryTell(stream:ref Stream, position:ref u64)->bool
    if !file.tryTell(const ref(stream.handle),position)
        stream.observedError = true;
        return false;
    if end
    return true;
tryTell end

global fn tryFlush(stream:ref Stream)->bool
    if !file.tryFlush(ref(stream.handle))
        stream.observedError = true;
        return false;
    if end
    return true;
tryFlush end

global fn tryClose(stream:ref Stream)->bool
    if !file.tryClose(ref(stream.handle))
        stream.observedError = true;
        return false;
    if end
    return true;
tryClose end
)litrity";
}
