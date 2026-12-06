#pragma once

#include "Runtime/StandardLibrary/Kernel.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <streambuf>
#include <type_traits>

namespace litrity::runtime::stdlib
{
enum class WriteStatus : std::uint32_t
{
    Complete,
    IoError,
};

struct WriteResult
{
    WriteStatus status = WriteStatus::IoError;
    std::uint64_t confirmedBytes = 0;
    bool exact = true;
};

namespace stream_result_detail
{
inline constexpr std::size_t kTransferBytes = 16384;

class IgnoreUnknownWrite
{
public:
    void operator()() const noexcept
    {
    }
};

// Only sputn can make the current transfer count unknown. A subsequent cursor
// observation or flush failure preserves its already-confirmed count.
template <class Block, class Commit, class Checkpoint, class Unknown = IgnoreUnknownWrite>
[[nodiscard]] WriteResult writeBlocks(
    std::streambuf& buffer, std::size_t count, Block block, Commit commit, Checkpoint checkpoint, Unknown unknown = {})
{
    static_assert(std::is_nothrow_invocable_v<Unknown&>);
    WriteResult result;
    while (result.confirmedBytes < count)
    {
        const auto offset = static_cast<std::size_t>(result.confirmedBytes);
        const auto length = std::min(count - offset, kTransferBytes);
        checkpoint(static_cast<std::uint64_t>(length));
        const auto* data = block(offset, length);
        std::streamsize written = 0;
        try
        {
            written = buffer.sputn(data, static_cast<std::streamsize>(length));
        }
        catch (const std::ios_base::failure&)
        {
            unknown();
            result.exact = false;
            return result;
        }
        catch (...)
        {
            unknown();
            throw;
        }
        if (written < 0 || written > static_cast<std::streamsize>(length))
        {
            unknown();
            result.exact = false;
            return result;
        }
        result.confirmedBytes += static_cast<std::uint64_t>(written);
        try
        {
            if (!commit(static_cast<std::uint64_t>(written)))
            {
                return result;
            }
        }
        catch (const std::ios_base::failure&)
        {
            return result;
        }
        if (written != static_cast<std::streamsize>(length))
        {
            return result;
        }
    }
    result.status = WriteStatus::Complete;
    return result;
}

[[nodiscard]] inline WriteResult flush(std::streambuf& buffer, WriteResult result)
{
    if (result.status != WriteStatus::Complete)
    {
        return result;
    }
    try
    {
        if (buffer.pubsync() != 0)
        {
            result.status = WriteStatus::IoError;
        }
    }
    catch (const std::ios_base::failure&)
    {
        result.status = WriteStatus::IoError;
    }
    return result;
}
} // namespace stream_result_detail
} // namespace litrity::runtime::stdlib
