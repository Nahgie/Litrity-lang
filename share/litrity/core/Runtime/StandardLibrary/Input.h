#pragma once

#include "Runtime/StandardLibrary/File.h"
#include "Runtime/StandardLibrary/FileStream.h"

namespace litrity::runtime::stdlib
{
namespace input_detail
{
// Bounded persistent blocks keep copies O(1), detach at most one small block
// per push and release consumed blocks without an allocation on the read path.
class Pending
{
public:
    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return top_ ? top_->memory : nullptr;
    }

    [[nodiscard]] std::uint8_t peek() const noexcept
    {
        return top_->bytes[used_ - 1];
    }

    [[nodiscard]] std::uint8_t pop() noexcept
    {
        const auto value = top_->bytes[--used_];
        --size_;
        if (used_ == 0)
        {
            used_ = top_->previousUsed;
            // Retain the successor before releasing the exhausted block.
            auto previous = top_->previous;
            top_ = std::move(previous);
        }
        return value;
    }

    template <class Checkpoint>
    [[nodiscard]] Pending cloneTo(std::pmr::memory_resource* memory, Checkpoint checkpoint) const
    {
        Pending copy;
        auto source = top_;
        auto count = used_;
        std::shared_ptr<Block>* destination = &copy.top_;
        while (source)
        {
            checkpoint(static_cast<std::uint64_t>(count));
            auto block = std::allocate_shared<Block>(std::pmr::polymorphic_allocator<Block>(memory), memory);
            std::copy_n(source->bytes.begin(), count, block->bytes.begin());
            block->previousUsed = source->previousUsed;
            *destination = std::move(block);
            destination = &(*destination)->previous;
            count = source->previousUsed;
            source = source->previous;
        }
        copy.used_ = used_;
        copy.size_ = size_;
        return copy;
    }

    template <class Checkpoint> void push(std::uint8_t value, std::pmr::memory_resource* memory, Checkpoint checkpoint)
    {
        if (size_ == std::numeric_limits<std::size_t>::max())
        {
            throw std::length_error("input pending size exceeds addressable storage");
        }
        checkpoint(1);
        if (top_ && resource() != memory)
        {
            auto copy = cloneTo(memory, checkpoint);
            copy.push(value, memory, checkpoint);
            *this = std::move(copy);
            return;
        }
        if (!top_ || used_ == kBlockSize)
        {
            auto block = std::allocate_shared<Block>(std::pmr::polymorphic_allocator<Block>(memory), memory);
            block->previous = top_;
            block->previousUsed = used_;
            block->bytes[0] = value;
            top_ = std::move(block);
            used_ = 1;
        }
        else
        {
            if (top_.use_count() != 1)
            {
                checkpoint(static_cast<std::uint64_t>(used_));
                auto block = std::allocate_shared<Block>(std::pmr::polymorphic_allocator<Block>(memory), memory);
                std::copy_n(top_->bytes.begin(), used_, block->bytes.begin());
                block->previous = top_->previous;
                block->previousUsed = top_->previousUsed;
                top_ = std::move(block);
            }
            top_->bytes[used_++] = value;
        }
        ++size_;
    }

private:
    static constexpr std::size_t kBlockSize = 256;

    struct Block
    {
        // Only the written prefix [0, used_) is read or copied. A previous link
        // records that prefix in previousUsed; the unused suffix needs no fill.
        std::array<std::uint8_t, kBlockSize> bytes;
        std::shared_ptr<Block> previous;
        std::size_t previousUsed = 0;
        std::pmr::memory_resource* memory;

        explicit Block(std::pmr::memory_resource* resource) noexcept
            : memory(resource)
        {
        }

        ~Block()
        {
            // Destruct unique tails iteratively, so a large pushback stack can
            // never turn shared_ptr member destruction into unbounded recursion.
            while (previous && previous.use_count() == 1)
            {
                auto next = std::move(previous->previous);
                previous.reset();
                previous = std::move(next);
            }
        }
    };

    std::shared_ptr<Block> top_;
    std::size_t used_ = 0;
    std::size_t size_ = 0;
};

// Never installs a putback area on the external stream. A logical input owns
// its pending cursor independently; shared immutable blocks detach on a push.
class PrefixBuffer final : public std::streambuf
{
public:
    PrefixBuffer(std::streambuf& source, Pending& pending, std::uint64_t maximum) noexcept
        : source_(source)
        , pending_(pending)
        , maximum_(maximum)
    {
    }

    [[nodiscard]] std::uint64_t consumed() const noexcept
    {
        return consumed_;
    }

protected:
    int_type underflow() override
    {
        if (pending_.size() != 0)
        {
            return traits_type::to_int_type(static_cast<char>(pending_.peek()));
        }
        const auto value = source_.sgetc();
        if (!traits_type::eq_int_type(value, traits_type::eof()) && consumed_ == maximum_)
        {
            throw std::ios_base::failure("input file position exceeds u64");
        }
        return value;
    }

    int_type uflow() override
    {
        if (pending_.size() != 0)
        {
            return traits_type::to_int_type(static_cast<char>(pending_.pop()));
        }
        const auto next = underflow();
        if (traits_type::eq_int_type(next, traits_type::eof()))
        {
            return next;
        }
        const auto value = source_.sbumpc();
        if (!traits_type::eq_int_type(value, traits_type::eof()))
        {
            ++consumed_;
        }
        return value;
    }

    std::streamsize xsgetn(char* output, std::streamsize count) override
    {
        std::streamsize copied = 0;
        while (copied < count && pending_.size() != 0)
        {
            output[copied++] = static_cast<char>(pending_.pop());
        }
        if (copied == count)
        {
            return copied;
        }
        const auto requested = static_cast<std::uint64_t>(count - copied);
        const auto bounded = static_cast<std::streamsize>(std::min(requested, maximum_ - consumed_));
        if (bounded == 0)
        {
            static_cast<void>(underflow());
            return copied;
        }
        const auto received = source_.sgetn(output + copied, bounded);
        if (received < 0 || received > bounded)
        {
            throw std::ios_base::failure("input stream returned an invalid count");
        }
        consumed_ += static_cast<std::uint64_t>(received);
        return copied + received;
    }

private:
    std::streambuf& source_;
    Pending& pending_;
    std::uint64_t maximum_;
    std::uint64_t consumed_ = 0;
};
}

class Input
{
public:
    class ReadTransaction;

    Input() noexcept = default;

    [[nodiscard]] static Input standard(StandardStreams& streams = standardStreams()) noexcept
    {
        Input input;
        input.standard_ = &streams;
        return input;
    }

    [[nodiscard]] static Input file(const FileStream& stream)
    {
        Input input;
        input.file_ = stream;
        input.requireReadable();
        return input;
    }

    [[nodiscard]] bool isStandard() const noexcept
    {
        return standard_ != nullptr;
    }

    [[nodiscard]] std::pmr::memory_resource* resource() const noexcept
    {
        return pending_.resource();
    }

    [[nodiscard]] std::size_t snapshotSize() const noexcept
    {
        return pending_.size();
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] Input cloneTo(std::pmr::memory_resource* memory, Checkpoint checkpoint = {}) const
    {
        Input copy;
        copy.standard_ = standard_;
        copy.file_ = file_;
        copy.pending_ = pending_.cloneTo(memory, checkpoint);
        return copy;
    }

    template <class Checkpoint = UnmeteredWork>
    void pushByte(std::uint8_t value, std::pmr::memory_resource* memory, Checkpoint checkpoint = {})
    {
        requireReadable();
        pending_.push(value, memory, checkpoint);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadByte(std::uint8_t& output, Checkpoint checkpoint = {})
    {
        std::uint8_t value = 0;
        const bool success = read(
            [&](std::streambuf& buffer)
            {
                checkpoint(1);
                const auto next = buffer.sbumpc();
                if (std::char_traits<char>::eq_int_type(next, std::char_traits<char>::eof()))
                {
                    return false;
                }
                value = static_cast<std::uint8_t>(std::char_traits<char>::to_char_type(next));
                return true;
            },
            checkpoint);
        if (success)
        {
            output = value;
        }
        return success;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadChar(std::uint32_t& output, Checkpoint checkpoint = {})
    {
        std::uint32_t value = 0;
        const bool success = read(
            [&](std::streambuf& buffer)
            {
                std::uint64_t ignored = 0;
                return stream_scalar_detail::read<false>(buffer, value, ignored, 4, checkpoint) ==
                       file_token_detail::Result::Data;
            },
            checkpoint);
        if (success)
        {
            output = value;
        }
        return success;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool
    tryReadChunk(std::uint64_t maximum, std::pmr::vector<std::uint8_t>& output, Checkpoint checkpoint = {})
    {
        std::pmr::vector<std::uint8_t> temporary(output.get_allocator());
        if (maximum == 0)
        {
            checkpoint(1);
            output.swap(temporary);
            return true;
        }
        const bool success = read(
            [&](std::streambuf& buffer)
            {
                std::array<char, 16384> block;
                while (maximum != 0)
                {
                    const auto count = static_cast<std::streamsize>(std::min<std::uint64_t>(maximum, block.size()));
                    checkpoint(1);
                    const auto received = buffer.sgetn(block.data(), count);
                    checkpoint(static_cast<std::uint64_t>(received));
                    temporary.insert(temporary.end(), block.data(), block.data() + received);
                    maximum -= static_cast<std::uint64_t>(received);
                    if (received < count)
                    {
                        break;
                    }
                }
                return true;
            },
            checkpoint);
        if (success)
        {
            output.swap(temporary);
        }
        return success;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadToken(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        std::pmr::string temporary(output.get_allocator());
        const bool success = read(
            [&](std::streambuf& buffer)
            {
                std::uint64_t consumed = 0;
                return file_token_detail::read(
                           buffer, temporary, consumed, std::numeric_limits<std::uint64_t>::max(), checkpoint) ==
                       file_token_detail::Result::Data;
            },
            checkpoint);
        if (success)
        {
            output.swap(temporary);
        }
        return success;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadLine(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        std::pmr::string temporary(output.get_allocator());
        const bool success = read(
            [&](std::streambuf& buffer)
            {
                bool terminated = false;
                for (;;)
                {
                    checkpoint(1);
                    const auto next = buffer.sbumpc();
                    if (std::char_traits<char>::eq_int_type(next, std::char_traits<char>::eof()))
                    {
                        break;
                    }
                    const auto value = std::char_traits<char>::to_char_type(next);
                    if (value == '\n')
                    {
                        terminated = true;
                        break;
                    }
                    temporary.push_back(value);
                }
                if (!terminated && temporary.empty())
                {
                    return false;
                }
                if (terminated && !temporary.empty() && temporary.back() == '\r')
                {
                    temporary.pop_back();
                }
                checkpoint(static_cast<std::uint64_t>(temporary.size()));
                return unicode::isValidUtf8(temporary);
            },
            checkpoint);
        if (success)
        {
            output.swap(temporary);
        }
        return success;
    }

private:
    void requireReadable() const
    {
        if (!standard_)
        {
            file_.requireOpen();
            if (file_.resource_->mode == FileOpenMode::Write || file_.resource_->mode == FileOpenMode::Append)
            {
                throw FileStreamArgumentError::WrongMode;
            }
        }
    }

    template <class Read, class Checkpoint> [[nodiscard]] bool read(Read operation, Checkpoint checkpoint)
    {
        requireReadable();
        checkpoint(1);
        if (standard_)
        {
            const std::lock_guard lock(standard_->mutex_);
            if (!standard_->input_.good() || standard_->input_.rdbuf() == nullptr)
            {
                return false;
            }
            input_detail::PrefixBuffer buffer(
                *standard_->input_.rdbuf(), pending_, std::numeric_limits<std::uint64_t>::max());
            try
            {
                return operation(buffer);
            }
            catch (const std::ios_base::failure&)
            {
                return false;
            }
        }
        const std::lock_guard lock(file_.resource_->mutex);
        const auto work = file_.resource_->transfer.track(checkpoint);
        auto pending = pending_;
        try
        {
            if (!file_.resource_->position(file_.position_, file_stream_detail::Direction::Read))
            {
                return false;
            }
            file_.resource_->positionValid = false;
            input_detail::PrefixBuffer buffer(
                *file_.resource_->buffer(), pending, std::numeric_limits<std::uint64_t>::max() - file_.position_);
            if (!operation(buffer))
            {
                return false;
            }
            file_.position_ += buffer.consumed();
            pending_ = std::move(pending);
            file_.resource_->positionValue = file_.position_;
            file_.resource_->positionValid = true;
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    StandardStreams* standard_ = nullptr;
    FileStream file_;
    input_detail::Pending pending_;
};

// The adapter keeps this transaction alive through allocation and ref output
// publication. File cursors and synthetic bytes roll back together; stdin has
// consumed external bytes and retains its actual local consumption on failure.
class Input::ReadTransaction
{
public:
    explicit ReadTransaction(Input& input) noexcept
        : input_(input)
        , saved_(input.isStandard() ? Input{} : input)
    {
    }

    ~ReadTransaction()
    {
        if (!committed_ && !input_.isStandard())
        {
            input_ = std::move(saved_);
        }
    }

    void commit() noexcept
    {
        committed_ = true;
    }

private:
    Input& input_;
    Input saved_;
    bool committed_ = false;
};
}
