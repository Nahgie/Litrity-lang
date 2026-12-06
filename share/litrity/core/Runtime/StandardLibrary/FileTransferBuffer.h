#pragma once

#include "Runtime/OperationFailure.h"
#include "Runtime/StandardLibrary/Kernel.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ios>
#include <limits>
#include <memory>
#include <streambuf>
#include <utility>

namespace litrity::runtime::stdlib::file_stream_detail
{
// One resource owns one payload allocation. Logical Stream cursors stay outside
// this object; an explicit seek restores the selected cursor before switching.
class TransferBuffer final : public std::streambuf
{
public:
    class WorkScope
    {
    public:
        template <class Checkpoint>
        WorkScope(TransferBuffer& owner, Checkpoint& checkpoint) noexcept
            : owner_(owner)
            , previousContext_(owner.context_)
            , previousCheckpoint_(owner.checkpoint_)
        {
            owner_.context_ = &checkpoint;
            owner_.checkpoint_ = [](void* context, std::uint64_t amount)
            {
                (*static_cast<Checkpoint*>(context))(amount);
            };
        }

        WorkScope(const WorkScope&) = delete;
        WorkScope& operator=(const WorkScope&) = delete;

        ~WorkScope()
        {
            owner_.context_ = previousContext_;
            owner_.checkpoint_ = previousCheckpoint_;
        }

    private:
        TransferBuffer& owner_;
        void* previousContext_;
        void (*previousCheckpoint_)(void*, std::uint64_t);
    };

    TransferBuffer() = default;
    TransferBuffer(const TransferBuffer&) = delete;
    TransferBuffer& operator=(const TransferBuffer&) = delete;

    void attach(std::streambuf& underlying, std::ios::openmode directions) noexcept
    {
        underlying_ = &underlying;
        directions_ = directions;
    }

    [[nodiscard]] std::size_t capacity() const noexcept
    {
        return capacity_;
    }

    [[nodiscard]] bool uncertain() const noexcept
    {
        return uncertain_;
    }

    void markUncertain() noexcept
    {
        uncertain_ = true;
        writeFailed_ = true;
    }

    void abandon() noexcept
    {
        markUncertain();
        offset_ = 0;
        length_ = 0;
        direction_ = Direction::None;
    }

    [[nodiscard]] bool writeFailed() const noexcept
    {
        return writeFailed_;
    }

    void beginWrite(std::size_t count = 0) noexcept
    {
        writeFailed_ = false;
        directWrite_ = capacity_ != 0 && count >= capacity_;
    }

    [[nodiscard]] bool pendingAt(std::uint64_t position) const noexcept
    {
        return direction_ == Direction::Write && position == logicalPosition();
    }

    [[nodiscard]] std::uint64_t logicalPosition() const noexcept
    {
        return base_ + (direction_ == Direction::Read ? offset_ : length_);
    }

    template <class Checkpoint> [[nodiscard]] WorkScope track(Checkpoint& checkpoint) noexcept
    {
        return WorkScope(*this, checkpoint);
    }

    [[nodiscard]] bool setCapacity(std::uint64_t requested)
    {
        return setCapacity(requested,
                           [](std::size_t capacity)
                           {
                               return std::make_unique_for_overwrite<char[]>(capacity);
                           });
    }

    template <class Allocate> [[nodiscard]] bool setCapacity(std::uint64_t requested, Allocate allocate)
    {
        if (uncertain_)
        {
            return false;
        }
        if (!std::in_range<std::size_t>(requested) || !std::in_range<std::ptrdiff_t>(requested) ||
            !std::in_range<std::streamsize>(requested))
        {
            throw OperationFailure{OperationFailureKind::ResourceLimit, "file transfer capacity is not representable"};
        }
        const auto capacity = static_cast<std::size_t>(requested);
        if (capacity == capacity_)
        {
            return true;
        }
        // Prepare before any external write. Allocation failure leaves both the
        // old capacity and pending bytes intact; confirmed writes do not roll back.
        checkpoint(1);
        auto prepared = capacity == 0 ? nullptr : allocate(capacity);
        if (!flushPending())
        {
            return false;
        }
        checkpoint(1);
        if (underlying_->pubsync() != 0 || !discardRead())
        {
            return false;
        }
        storage_ = std::move(prepared);
        capacity_ = capacity;
        return true;
    }

protected:
    int_type underflow() override
    {
        if (uncertain_)
        {
            throw std::ios_base::failure("uncertain file write");
        }
        if (direction_ == Direction::Write && !flushPending())
        {
            throw std::ios_base::failure("pending file write failed");
        }
        if (direction_ == Direction::Read && offset_ != length_)
        {
            return traits_type::to_int_type(storage_[offset_]);
        }
        if (direction_ == Direction::Read)
        {
            base_ += length_;
        }
        offset_ = 0;
        length_ = 0;
        direction_ = Direction::Read;
        checkpoint(static_cast<std::uint64_t>(capacity_));
        const auto received = underlying_->sgetn(storage_.get(), static_cast<std::streamsize>(capacity_));
        if (received < 0 || received > static_cast<std::streamsize>(capacity_))
        {
            throw std::ios_base::failure("invalid file read count");
        }
        length_ = static_cast<std::size_t>(received);
        if (length_ > std::numeric_limits<std::uint64_t>::max() - base_)
        {
            throw std::ios_base::failure("file position overflow");
        }
        return length_ == 0 ? traits_type::eof() : traits_type::to_int_type(storage_[0]);
    }

    int_type uflow() override
    {
        const auto result = underflow();
        if (!traits_type::eq_int_type(result, traits_type::eof()))
        {
            ++offset_;
        }
        return result;
    }

    std::streamsize xsgetn(char* output, std::streamsize count) override
    {
        std::streamsize received = 0;
        while (received < count)
        {
            if (traits_type::eq_int_type(underflow(), traits_type::eof()))
            {
                break;
            }
            const auto length = static_cast<std::size_t>(
                std::min<std::uint64_t>(static_cast<std::uint64_t>(count - received), length_ - offset_));
            checkpoint(static_cast<std::uint64_t>(length));
            std::memcpy(output + received, storage_.get() + offset_, length);
            offset_ += length;
            received += static_cast<std::streamsize>(length);
        }
        return received;
    }

    int_type overflow(int_type value = traits_type::eof()) override
    {
        if (traits_type::eq_int_type(value, traits_type::eof()))
        {
            return flushPending() ? traits_type::not_eof(value) : traits_type::eof();
        }
        const auto byte = traits_type::to_char_type(value);
        return xsputn(&byte, 1) == 1 && !writeFailed_ ? value : traits_type::eof();
    }

    std::streamsize xsputn(const char* input, std::streamsize count) override
    {
        if (uncertain_)
        {
            throw std::ios_base::failure("uncertain file write");
        }
        if (!discardRead())
        {
            writeFailed_ = true;
            return 0;
        }
        const auto remaining = static_cast<std::size_t>(count);
        // Drain earlier accepted bytes before beginning the current call. No
        // checkpoint follows accepting this call's bytes into owned storage.
        if (directWrite_ || remaining >= capacity_)
        {
            if (!flushPending())
            {
                return 0;
            }
            const auto written = transmit(input, count);
            base_ += static_cast<std::uint64_t>(written);
            if (written != count)
            {
                writeFailed_ = true;
            }
            return written;
        }
        if (direction_ == Direction::Write && remaining > capacity_ - offset_ - length_)
        {
            if (!flushPending())
            {
                return 0;
            }
        }
        if (direction_ != Direction::Write)
        {
            direction_ = Direction::Write;
            offset_ = 0;
            length_ = 0;
        }
        checkpoint(static_cast<std::uint64_t>(remaining));
        std::memcpy(storage_.get() + offset_ + length_, input, remaining);
        length_ += remaining;
        return count;
    }

    int sync() override
    {
        if (uncertain_ || !flushPending() || !discardRead())
        {
            return -1;
        }
        checkpoint(1);
        return underlying_->pubsync();
    }

    pos_type seekpos(pos_type position, std::ios::openmode which) override
    {
        if (uncertain_ || !flushPending())
        {
            return pos_type(off_type{-1});
        }
        checkpoint(1);
        const auto result = underlying_->pubseekpos(position, which);
        if (result != pos_type(off_type{-1}))
        {
            resetPosition(result);
        }
        return result;
    }

    pos_type seekoff(off_type offset, std::ios::seekdir direction, std::ios::openmode which) override
    {
        if (uncertain_)
        {
            return pos_type(off_type{-1});
        }
        if (direction == std::ios::cur && offset == 0)
        {
            return std::in_range<off_type>(logicalPosition()) ? pos_type(static_cast<off_type>(logicalPosition()))
                                                              : pos_type(off_type{-1});
        }
        if (!flushPending() || !discardRead())
        {
            return pos_type(off_type{-1});
        }
        checkpoint(1);
        const auto result = underlying_->pubseekoff(offset, direction, which);
        if (result != pos_type(off_type{-1}))
        {
            resetPosition(result);
        }
        return result;
    }

private:
    enum class Direction : std::uint8_t
    {
        None,
        Read,
        Write
    };

    void checkpoint(std::uint64_t amount)
    {
        if (checkpoint_)
        {
            checkpoint_(context_, amount);
        }
    }

    void resetPosition(pos_type position)
    {
        const auto offset = static_cast<off_type>(position);
        if (!std::in_range<std::uint64_t>(offset))
        {
            throw std::ios_base::failure("invalid file position");
        }
        base_ = static_cast<std::uint64_t>(offset);
        offset_ = 0;
        length_ = 0;
        direction_ = Direction::None;
    }

    [[nodiscard]] bool discardRead()
    {
        if (direction_ != Direction::Read)
        {
            return true;
        }
        const auto position = logicalPosition();
        if (!std::in_range<off_type>(position))
        {
            return false;
        }
        checkpoint(1);
        const auto restored = underlying_->pubseekpos(pos_type(static_cast<off_type>(position)), directions_);
        if (restored == pos_type(off_type{-1}))
        {
            return false;
        }
        resetPosition(restored);
        return true;
    }

    [[nodiscard]] std::streamsize transmit(const char* input, std::streamsize count)
    {
        checkpoint(static_cast<std::uint64_t>(count));
        try
        {
            const auto written = underlying_->sputn(input, count);
            if (written < 0 || written > count)
            {
                markUncertain();
                throw std::ios_base::failure("invalid file write count");
            }
            return written;
        }
        catch (...)
        {
            // The callee may have transferred a prefix before any exception.
            // Preserve the original exception class while disabling replay.
            markUncertain();
            throw;
        }
    }

    [[nodiscard]] bool flushPending()
    {
        if (uncertain_)
        {
            return false;
        }
        if (direction_ != Direction::Write)
        {
            return true;
        }
        while (length_ != 0)
        {
            constexpr std::size_t kTransferBytes = 16384;
            const auto count = std::min(length_, kTransferBytes);
            const auto written = transmit(storage_.get() + offset_, static_cast<std::streamsize>(count));
            const auto transferred = static_cast<std::size_t>(written);
            base_ += static_cast<std::uint64_t>(transferred);
            offset_ += transferred;
            length_ -= transferred;
            if (transferred != count)
            {
                writeFailed_ = true;
                return false;
            }
        }
        offset_ = 0;
        direction_ = Direction::None;
        writeFailed_ = false;
        return true;
    }

    std::streambuf* underlying_ = nullptr;
    std::ios::openmode directions_{};
    std::unique_ptr<char[]> storage_;
    std::size_t capacity_ = 0;
    std::size_t offset_ = 0;
    std::size_t length_ = 0;
    std::uint64_t base_ = 0;
    Direction direction_ = Direction::None;
    bool uncertain_ = false;
    bool writeFailed_ = false;
    bool directWrite_ = false;
    void* context_ = nullptr;
    void (*checkpoint_)(void*, std::uint64_t) = nullptr;
};
} // namespace litrity::runtime::stdlib::file_stream_detail
