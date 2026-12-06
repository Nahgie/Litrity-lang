#pragma once

#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/StandardLibrary/FileToken.h"
#include "Runtime/StandardLibrary/StreamScalar.h"
#include "Runtime/StandardLibrary/StreamResult.h"
#include "Runtime/StandardLibrary/FileTemporaryBuffer.h"
#include "Runtime/StandardLibrary/FileTransferBuffer.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace litrity::runtime::stdlib
{
enum class FileOpenMode : std::uint32_t
{
    Read,
    Write,
    ReadWrite,
    Append,
    AppendReadWrite
};

enum class FileReadStatus : std::uint32_t
{
    NotRead,
    Data,
    End,
    IoError,
    InvalidText
};

// These private tokens identify programmer errors at the checked execution
// boundary. Ordinary environmental I/O failures remain false.
enum class FileStreamArgumentError : std::uint8_t
{
    Closed,
    WrongMode,
    InvalidReadCount,
    InvalidOpenMode
};

namespace file_stream_detail
{
enum class Direction : std::uint8_t
{
    None,
    Read,
    Write
};

class Resource
{
public:
    explicit Resource(FileOpenMode mode)
        : mode(mode)
        , buffer_(stream.rdbuf())
    {
        stream.imbue(std::locale::classic());
        stream.exceptions(std::ios::badbit);
        transfer.attach(*buffer_, openDirections());
    }

    ~Resource()
    {
        try
        {
            if (transfer.capacity() != 0 && !transfer.uncertain())
            {
                static_cast<void>(transfer.pubsync());
            }
        }
        catch (...)
        {
            // Destruction has no status channel. It attempts the owned pending
            // bytes once; no exception may escape cleanup of the final owner.
        }
        // basic_ios does not own its buffer. Restore the fstream's own buffer
        // before the separately owned temporary buffer is destroyed.
        static_cast<std::basic_ios<char>&>(stream).rdbuf(stream.rdbuf());
    }

    void useTemporary(TemporaryFile file)
    {
        temporary_ = std::make_unique<TemporaryBuffer>(std::move(file));
        buffer_ = temporary_.get();
        transfer.attach(*buffer_, openDirections());
        static_cast<std::basic_ios<char>&>(stream).rdbuf(buffer_);
    }

    [[nodiscard]] std::streambuf* buffer() noexcept
    {
        return transfer.capacity() == 0 ? buffer_ : &transfer;
    }

    [[nodiscard]] bool setBufferCapacity(std::uint64_t capacity)
    {
        if (capacity == transfer.capacity())
        {
            return !transfer.uncertain();
        }
        if (!transfer.setCapacity(capacity))
        {
            return false;
        }
        static_cast<std::basic_ios<char>&>(stream).rdbuf(buffer());
        positionValid = false;
        return true;
    }

    [[nodiscard]] bool close()
    {
        transfer.abandon();
        return temporary_ ? temporary_->close() : stream.rdbuf()->close() != nullptr;
    }

    [[nodiscard]] bool position(std::uint64_t offset, Direction direction)
    {
        if (transfer.uncertain() || !std::in_range<std::streamoff>(offset))
        {
            return false;
        }
        // Consecutive chunks through one logical cursor retain the native
        // buffer. A completed explicit seek permits either next direction.
        // Switching copies/directions otherwise restores position exactly once.
        if (positionValid && positionValue == offset && direction != Direction::None &&
            (direction == previousDirection || previousDirection == Direction::None))
        {
            stream.clear();
            previousDirection = direction;
            return true;
        }
        positionValid = false;
        stream.clear();
        const auto which = openDirections();
        const auto result = buffer()->pubseekpos(std::streampos(static_cast<std::streamoff>(offset)), which);
        if (result == std::streampos(std::streamoff{-1}))
        {
            return false;
        }
        positionValue = offset;
        previousDirection = direction;
        positionValid = true;
        return true;
    }

    [[nodiscard]] std::ios::openmode openDirections() const noexcept
    {
        return mode == FileOpenMode::Read                                    ? std::ios::in
               : mode == FileOpenMode::Write || mode == FileOpenMode::Append ? std::ios::out
                                                                             : std::ios::in | std::ios::out;
    }

    [[nodiscard]] bool endPosition(std::uint64_t& output)
    {
        if (transfer.uncertain())
        {
            return false;
        }
        positionValid = false;
        stream.clear();
        const auto end = buffer()->pubseekoff(0, std::ios::end, openDirections());
        if (end == std::streampos(std::streamoff{-1}))
        {
            return false;
        }
        const auto offset = static_cast<std::streamoff>(end);
        if (!std::in_range<std::uint64_t>(offset))
        {
            return false;
        }
        output = static_cast<std::uint64_t>(offset);
        return true;
    }

    std::fstream stream;
    std::mutex mutex;
    FileOpenMode mode;
    std::uint64_t positionValue = 0;
    Direction previousDirection = Direction::None;
    bool positionValid = false;
    TransferBuffer transfer;

private:
    std::streambuf* buffer_;
    std::unique_ptr<TemporaryBuffer> temporary_;
};

inline constexpr std::size_t kTransferBytes = 16384;
}

// A copy retains external file identity, but never shares source-visible cursor
// or close state. Resource storage must survive worker-local PMR domains; the
// standard allocator owns it just as it owns the standard filebuf's internals.
class FileStream
{
    friend class Input;

public:
    // The execution adapter publishes its language array after the kernel read.
    // An exclusive mutable borrow keeps this owner alive throughout that final
    // allocation/conversion, so rollback needs no shared_ptr copy or RC traffic.
    class ReadTransaction
    {
    public:
        explicit ReadTransaction(FileStream& owner) noexcept
            : owner_(owner)
            , savedPosition_(owner.position_)
            , savedStatus_(owner.readStatus_)
        {
        }

        ReadTransaction(const ReadTransaction&) = delete;
        ReadTransaction& operator=(const ReadTransaction&) = delete;

        ~ReadTransaction()
        {
            if (!committed_)
            {
                owner_.position_ = savedPosition_;
                owner_.readStatus_ = savedStatus_;
            }
        }

        void commit() noexcept
        {
            committed_ = true;
        }

    private:
        FileStream& owner_;
        std::uint64_t savedPosition_;
        FileReadStatus savedStatus_;
        bool committed_ = false;
    };

    FileStream() noexcept = default;

    [[nodiscard]] static FileStream closed() noexcept
    {
        return {};
    }

    [[nodiscard]] bool isOpen() const noexcept
    {
        return resource_ != nullptr;
    }

    [[nodiscard]] FileReadStatus lastReadStatus() const noexcept
    {
        return readStatus_;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] static bool tryTemporary(FileStream& output, Checkpoint checkpoint = {})
    {
        checkpoint(1);
        file_stream_detail::TemporaryFile file(std::tmpfile());
        if (!file)
        {
            return false;
        }
        checkpoint(1);
        auto resource = std::make_shared<file_stream_detail::Resource>(FileOpenMode::ReadWrite);
        resource->useTemporary(std::move(file));
        if (!resource->position(0, file_stream_detail::Direction::None))
        {
            return false;
        }
        output.resource_ = std::move(resource);
        output.position_ = 0;
        output.readStatus_ = FileReadStatus::NotRead;
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] static bool
    tryOpen(std::string_view path, FileOpenMode mode, FileStream& output, Checkpoint checkpoint = {})
    {
        if (mode > FileOpenMode::AppendReadWrite)
        {
            throw FileStreamArgumentError::InvalidOpenMode;
        }
        return openPath(path, mode, false, output, checkpoint);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] static bool tryCreateNew(std::string_view path, FileStream& output, Checkpoint checkpoint = {})
    {
        return openPath(path, FileOpenMode::ReadWrite, true, output, checkpoint);
    }

private:
    template <class Checkpoint>
    [[nodiscard]] static bool
    openPath(std::string_view path, FileOpenMode mode, bool exclusive, FileStream& output, Checkpoint& checkpoint)
    {
        checkpoint(static_cast<std::uint64_t>(path.size()));
        if (path.find('\0') != std::string_view::npos || !unicode::isValidUtf8(path))
        {
            return false;
        }
        try
        {
            auto resource = std::make_shared<file_stream_detail::Resource>(mode);
            auto flags = std::ios::binary;
            switch (mode)
            {
            case FileOpenMode::Read:
                flags |= std::ios::in;
                break;
            case FileOpenMode::Write:
                flags |= std::ios::out | std::ios::trunc;
                break;
            case FileOpenMode::ReadWrite:
                flags |= std::ios::in | std::ios::out;
                if (exclusive)
                {
                    flags |= std::ios::trunc | std::ios::noreplace;
                }
                break;
            case FileOpenMode::Append:
                flags |= std::ios::out | std::ios::app;
                break;
            case FileOpenMode::AppendReadWrite:
                flags |= std::ios::in | std::ios::out | std::ios::app;
                break;
            }
            checkpoint(1);
            resource->stream.open(pathFromUtf8(path), flags);
            if (!resource->stream.is_open())
            {
                return false;
            }
            // This API promises independent byte cursors, so opening a stream
            // that cannot honor absolute positioning is an ordinary failure.
            if (!resource->position(0, file_stream_detail::Direction::None))
            {
                return false;
            }
            output.resource_ = std::move(resource);
            output.position_ = 0;
            output.readStatus_ = FileReadStatus::NotRead;
            return true;
        }
        catch (const std::filesystem::filesystem_error&)
        {
            return false;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

public:
    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool
    tryReadBytes(std::uint64_t maximum, std::pmr::vector<std::uint8_t>& output, Checkpoint checkpoint = {})
    {
        requireOpen();
        if (resource_->mode == FileOpenMode::Write || resource_->mode == FileOpenMode::Append)
        {
            throw FileStreamArgumentError::WrongMode;
        }
        if (maximum == 0)
        {
            throw FileStreamArgumentError::InvalidReadCount;
        }
        std::pmr::vector<std::uint8_t> temporary(output.get_allocator());
        std::array<char, file_stream_detail::kTransferBytes> block;
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (!resource_->position(position_, file_stream_detail::Direction::Read))
            {
                return readFailed();
            }
            auto next = position_;
            while (maximum != 0)
            {
                const auto count = static_cast<std::size_t>(
                    std::min<std::uint64_t>(maximum, static_cast<std::uint64_t>(block.size())));
                checkpoint(1);
                resource_->positionValid = false;
                resource_->stream.read(block.data(), static_cast<std::streamsize>(count));
                const auto received = resource_->stream.gcount();
                if (received < 0 || received > static_cast<std::streamsize>(count))
                {
                    resource_->positionValid = false;
                    return readFailed();
                }
                const auto transferred = static_cast<std::uint64_t>(received);
                if (transferred > std::numeric_limits<std::uint64_t>::max() - next)
                {
                    resource_->positionValid = false;
                    return readFailed();
                }
                next += transferred;
                resource_->positionValue = next;
                resource_->positionValid = true;
                checkpoint(transferred);
                temporary.insert(temporary.end(), block.data(), block.data() + received);
                maximum -= transferred;
                if (resource_->stream.eof())
                {
                    break;
                }
                if (!resource_->stream)
                {
                    resource_->positionValid = false;
                    return readFailed();
                }
            }
            readStatus_ = temporary.empty() ? FileReadStatus::End : FileReadStatus::Data;
            output.swap(temporary);
            position_ = next;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return readFailed();
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadLine(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        requireOpen();
        if (resource_->mode == FileOpenMode::Write || resource_->mode == FileOpenMode::Append)
        {
            throw FileStreamArgumentError::WrongMode;
        }
        std::pmr::string temporary(output.get_allocator());
        std::array<char, file_stream_detail::kTransferBytes> block;
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (!resource_->position(position_, file_stream_detail::Direction::Read))
            {
                return readFailed();
            }
            auto next = position_;
            bool delimiter = false;
            for (;;)
            {
                resource_->positionValid = false;
                resource_->stream.get(block.data(), static_cast<std::streamsize>(block.size()), '\n');
                const auto count = resource_->stream.gcount();
                if (count < 0 || count >= static_cast<std::streamsize>(block.size()) ||
                    static_cast<std::uint64_t>(count) > std::numeric_limits<std::uint64_t>::max() - next ||
                    resource_->stream.bad())
                {
                    return readFailed();
                }
                checkpoint(static_cast<std::uint64_t>(count) + 1);
                temporary.append(block.data(), static_cast<std::size_t>(count));
                next += static_cast<std::uint64_t>(count);
                if (resource_->stream.eof())
                {
                    break;
                }
                // get leaves the delimiter unread and sets failbit for an empty line.
                resource_->stream.clear();
                if (resource_->stream.peek() == '\n')
                {
                    if (next == std::numeric_limits<std::uint64_t>::max() || resource_->stream.get() != '\n')
                    {
                        return readFailed();
                    }
                    ++next;
                    delimiter = true;
                    break;
                }
                if (resource_->stream.eof())
                {
                    break;
                }
                if (!resource_->stream)
                {
                    return readFailed();
                }
            }
            resource_->positionValue = next;
            resource_->positionValid = true;
            if (!delimiter && temporary.empty())
            {
                readStatus_ = FileReadStatus::End;
                return false;
            }
            if (delimiter && !temporary.empty() && temporary.back() == '\r')
            {
                temporary.pop_back();
            }
            checkpoint(static_cast<std::uint64_t>(temporary.size()));
            if (!unicode::isValidUtf8(temporary))
            {
                readStatus_ = FileReadStatus::InvalidText;
                return false;
            }
            readStatus_ = FileReadStatus::Data;
            output.swap(temporary);
            position_ = next;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return readFailed();
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadToken(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        requireOpen();
        if (resource_->mode == FileOpenMode::Write || resource_->mode == FileOpenMode::Append)
        {
            throw FileStreamArgumentError::WrongMode;
        }
        std::pmr::string temporary(output.get_allocator());
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (!resource_->position(position_, file_stream_detail::Direction::Read))
            {
                return readFailed();
            }
            resource_->positionValid = false;
            std::uint64_t consumed = 0;
            const auto status = file_token_detail::read(*resource_->buffer(),
                                                        temporary,
                                                        consumed,
                                                        std::numeric_limits<std::uint64_t>::max() - position_,
                                                        checkpoint);
            switch (status)
            {
            case file_token_detail::Result::End:
                readStatus_ = FileReadStatus::End;
                return false;
            case file_token_detail::Result::InvalidText:
                readStatus_ = FileReadStatus::InvalidText;
                return false;
            case file_token_detail::Result::IoError:
                return readFailed();
            case file_token_detail::Result::Data:
                break;
            }
            output.swap(temporary);
            position_ += consumed;
            resource_->positionValue = position_;
            resource_->positionValid = true;
            readStatus_ = FileReadStatus::Data;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return readFailed();
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadChar(std::uint32_t& output, Checkpoint checkpoint = {})
    {
        requireOpen();
        if (resource_->mode == FileOpenMode::Write || resource_->mode == FileOpenMode::Append)
        {
            throw FileStreamArgumentError::WrongMode;
        }
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (!resource_->position(position_, file_stream_detail::Direction::Read))
            {
                return readFailed();
            }
            resource_->positionValid = false;
            std::uint32_t value = 0;
            std::uint64_t consumed = 0;
            const auto status = stream_scalar_detail::read(*resource_->buffer(),
                                                           value,
                                                           consumed,
                                                           std::numeric_limits<std::uint64_t>::max() - position_,
                                                           checkpoint);
            switch (status)
            {
            case file_token_detail::Result::End:
                readStatus_ = FileReadStatus::End;
                return false;
            case file_token_detail::Result::InvalidText:
                readStatus_ = FileReadStatus::InvalidText;
                return false;
            case file_token_detail::Result::IoError:
                return readFailed();
            case file_token_detail::Result::Data:
                break;
            }
            output = value;
            position_ += consumed;
            resource_->positionValue = position_;
            resource_->positionValid = true;
            readStatus_ = FileReadStatus::Data;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return readFailed();
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryWriteText(std::string_view text, Checkpoint checkpoint = {})
    {
        return writeTextResult(text, checkpoint).status == WriteStatus::Complete;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] WriteResult writeTextResult(std::string_view text, Checkpoint checkpoint = {})
    {
        requireOpen();
        checkpoint(static_cast<std::uint64_t>(text.size()));
        if (!unicode::isValidUtf8(text))
        {
            return {};
        }
        return writeBlocksResult(
            text.size(),
            [&](std::size_t offset, std::size_t)
            {
                return text.data() + offset;
            },
            checkpoint);
    }

    template <class Read, class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryWriteElements(std::size_t count, Read read, Checkpoint checkpoint = {})
    {
        return writeElementsResult(count, read, checkpoint).status == WriteStatus::Complete;
    }

    template <class Read, class Checkpoint = UnmeteredWork>
    [[nodiscard]] WriteResult writeElementsResult(std::size_t count, Read read, Checkpoint checkpoint = {})
    {
        std::array<char, file_stream_detail::kTransferBytes> block;
        return writeBlocksResult(
            count,
            [&](std::size_t offset, std::size_t length)
            {
                for (std::size_t index = 0; index < length; ++index)
                {
                    block[index] = static_cast<char>(read(offset + index));
                }
                return block.data();
            },
            checkpoint);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryWriteBytes(std::span<const std::uint8_t> bytes, Checkpoint checkpoint = {})
    {
        return writeBytesResult(bytes, checkpoint).status == WriteStatus::Complete;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] WriteResult writeBytesResult(std::span<const std::uint8_t> bytes, Checkpoint checkpoint = {})
    {
        // The byte span has real contiguous storage; only wrapped VM/generated
        // elements need the gather buffer above.
        return writeBlocksResult(
            bytes.size(),
            [&](std::size_t offset, std::size_t)
            {
                return reinterpret_cast<const char*>(bytes.data() + offset);
            },
            checkpoint);
    }

private:
    template <class Block, class Checkpoint>
    [[nodiscard]] WriteResult writeBlocksResult(std::size_t count, Block block, Checkpoint checkpoint)
    {
        requireOpen();
        if (resource_->mode == FileOpenMode::Read)
        {
            throw FileStreamArgumentError::WrongMode;
        }
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            const bool append =
                resource_->mode == FileOpenMode::Append || resource_->mode == FileOpenMode::AppendReadWrite;
            auto next = position_;
            const bool pendingAppend = append && resource_->transfer.pendingAt(next);
            if ((append && !pendingAppend && !resource_->endPosition(next)) ||
                count > std::numeric_limits<std::uint64_t>::max() - next ||
                !resource_->position(next, file_stream_detail::Direction::Write))
            {
                return {.exact = !resource_->transfer.uncertain()};
            }
            position_ = next;
            resource_->transfer.beginWrite(count);
            auto result = stream_result_detail::writeBlocks(
                *resource_->buffer(),
                count,
                [&](std::size_t offset, std::size_t length)
                {
                    resource_->positionValid = false;
                    return block(offset, length);
                },
                [&](std::uint64_t written)
                {
                    position_ += written;
                    if (append)
                    {
                        const auto actual = resource_->buffer()->pubseekoff(0, std::ios::cur, std::ios::out);
                        const auto offset = static_cast<std::streamoff>(actual);
                        if (actual == std::streampos(std::streamoff{-1}) || !std::in_range<std::uint64_t>(offset))
                        {
                            return false;
                        }
                        position_ = static_cast<std::uint64_t>(offset);
                    }
                    resource_->positionValue = position_;
                    resource_->positionValid = true;
                    return true;
                },
                checkpoint,
                [&]() noexcept
                {
                    // The opt-in wrapper classifies its own raw transfer. Its
                    // preparatory cancellation/seek failure is still exact.
                    if (resource_->transfer.capacity() == 0)
                    {
                        resource_->transfer.markUncertain();
                    }
                });
            if (!result.exact)
            {
                result.exact = !resource_->transfer.uncertain();
            }
            if (resource_->transfer.uncertain() || resource_->transfer.writeFailed())
            {
                result.status = WriteStatus::IoError;
                result.exact = !resource_->transfer.uncertain();
            }
            if (result.status != WriteStatus::Complete)
            {
                resource_->positionValid = false;
            }
            return result;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return {.exact = !resource_->transfer.uncertain()};
        }
    }

public:
    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool trySeek(std::uint64_t absoluteByte, Checkpoint checkpoint = {})
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (!resource_->position(absoluteByte, file_stream_detail::Direction::None))
            {
                return false;
            }
            position_ = absoluteByte;
            readStatus_ = FileReadStatus::NotRead;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return false;
        }
    }

    [[nodiscard]] bool tryTell(std::uint64_t& output) const
    {
        requireOpen();
        output = position_;
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool trySeekRelative(std::int64_t offset, Checkpoint checkpoint = {})
    {
        requireOpen();
        std::uint64_t target = 0;
        return addOffset(position_, offset, target) && trySeek(target, checkpoint);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool trySeekEnd(std::int64_t offset, Checkpoint checkpoint = {})
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            std::uint64_t end = 0;
            std::uint64_t target = 0;
            if (!resource_->endPosition(end) || !addOffset(end, offset, target) ||
                !resource_->position(target, file_stream_detail::Direction::None))
            {
                return false;
            }
            position_ = target;
            readStatus_ = FileReadStatus::NotRead;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool trySize(std::uint64_t& output, Checkpoint checkpoint = {}) const
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            return resource_->endPosition(output);
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork> [[nodiscard]] bool tryFlush(Checkpoint checkpoint = {})
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            if (resource_->transfer.uncertain())
            {
                return false;
            }
            if (resource_->mode == FileOpenMode::Read)
            {
                return true;
            }
            if (resource_->buffer()->pubsync() != 0)
            {
                resource_->positionValid = false;
                return false;
            }
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork> [[nodiscard]] bool tryClose(Checkpoint checkpoint = {})
    {
        if (!resource_)
        {
            return true;
        }
        checkpoint(1);
        bool success = true;
        {
            const std::lock_guard lock(resource_->mutex);
            const auto work = resource_->transfer.track(checkpoint);
            try
            {
                if (resource_->transfer.uncertain())
                {
                    success = false;
                }
                else if (resource_->mode != FileOpenMode::Read)
                {
                    success = resource_->buffer()->pubsync() == 0;
                }
                // A mutable borrow excludes copying this wrapper. If its sole
                // private shared_ptr is the last owner, none can appear later.
                if (resource_.use_count() == 1)
                {
                    success = resource_->close() && success;
                }
                resource_->positionValid = false;
            }
            catch (const std::ios_base::failure&)
            {
                resource_->positionValid = false;
                success = false;
            }
        }
        // The last resource owns the mutex: release only after unlocking it.
        resource_.reset();
        position_ = 0;
        return success;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool trySetBufferCapacity(std::uint64_t capacity, Checkpoint checkpoint = {})
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        const auto work = resource_->transfer.track(checkpoint);
        try
        {
            checkpoint(1);
            return resource_->setBufferCapacity(capacity);
        }
        catch (const std::ios_base::failure&)
        {
            resource_->positionValid = false;
            return false;
        }
    }

    [[nodiscard]] std::uint64_t bufferCapacity() const
    {
        requireOpen();
        const std::lock_guard lock(resource_->mutex);
        return static_cast<std::uint64_t>(resource_->transfer.capacity());
    }

private:
    [[nodiscard]] bool readFailed() noexcept
    {
        readStatus_ = FileReadStatus::IoError;
        return false;
    }

    [[nodiscard]] static bool addOffset(std::uint64_t base, std::int64_t offset, std::uint64_t& output) noexcept
    {
        if (offset < 0)
        {
            const auto magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(offset);
            if (magnitude > base)
            {
                return false;
            }
            output = base - magnitude;
        }
        else
        {
            const auto magnitude = static_cast<std::uint64_t>(offset);
            if (magnitude > std::numeric_limits<std::uint64_t>::max() - base)
            {
                return false;
            }
            output = base + magnitude;
        }
        return true;
    }

    void requireOpen() const
    {
        if (!resource_)
        {
            throw FileStreamArgumentError::Closed;
        }
    }

    std::shared_ptr<file_stream_detail::Resource> resource_;
    std::uint64_t position_ = 0;
    FileReadStatus readStatus_ = FileReadStatus::NotRead;
};
}
