#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ios>
#include <memory>
#include <streambuf>
#include <utility>

namespace litrity::runtime::stdlib::file_stream_detail
{
class TemporaryFileCloser
{
public:
    void operator()(std::FILE* file) const noexcept
    {
        if (file != nullptr)
        {
            static_cast<void>(std::fclose(file));
        }
    }
};

using TemporaryFile = std::unique_ptr<std::FILE, TemporaryFileCloser>;

// The standard FILE handle never escapes the closed Stream resource. Buffered
// reads preserve streambuf lookahead, while large reads/writes use fread/fwrite
// directly. No platform descriptor, filename, or raw pointer is exposed.
class TemporaryBuffer final : public std::streambuf
{
public:
    explicit TemporaryBuffer(TemporaryFile file) noexcept
        : file_(std::move(file))
    {
    }

    [[nodiscard]] bool close() noexcept
    {
        auto* file = file_.release();
        return file == nullptr || std::fclose(file) == 0;
    }

protected:
    int_type underflow() override
    {
        if (gptr() != nullptr && gptr() != egptr())
        {
            return traits_type::to_int_type(*gptr());
        }
        const auto count = std::fread(input_.data(), 1, input_.size(), file_.get());
        if (std::ferror(file_.get()) != 0)
        {
            throw std::ios_base::failure("temporary file read failed");
        }
        setg(input_.data(), input_.data(), input_.data() + count);
        return count == 0 ? traits_type::eof() : traits_type::to_int_type(*gptr());
    }

    std::streamsize xsgetn(char* output, std::streamsize count) override
    {
        if (count <= 0)
        {
            return 0;
        }
        const auto available = gptr() == nullptr ? std::streamsize{0} : static_cast<std::streamsize>(egptr() - gptr());
        const auto buffered = std::min(count, available);
        if (buffered != 0)
        {
            std::memcpy(output, gptr(), static_cast<std::size_t>(buffered));
            gbump(static_cast<int>(buffered));
        }
        const auto remaining = count - buffered;
        if (remaining == 0)
        {
            return buffered;
        }
        const auto received = std::fread(output + buffered, 1, static_cast<std::size_t>(remaining), file_.get());
        if (std::ferror(file_.get()) != 0)
        {
            throw std::ios_base::failure("temporary file read failed");
        }
        return buffered + static_cast<std::streamsize>(received);
    }

    std::streamsize xsputn(const char* input, std::streamsize count) override
    {
        if (count <= 0)
        {
            return 0;
        }
        writing_ = true;
        return static_cast<std::streamsize>(std::fwrite(input, 1, static_cast<std::size_t>(count), file_.get()));
    }

    int sync() override
    {
        // ISO fflush does not accept a stream whose last operation was input.
        return writing_ ? std::fflush(file_.get()) : 0;
    }

    pos_type seekpos(pos_type position, std::ios::openmode) override
    {
        const auto offset = static_cast<off_type>(position);
        if (offset < 0 || !std::in_range<long>(offset))
        {
            return failure();
        }
        resetInput();
        if (std::fseek(file_.get(), static_cast<long>(offset), SEEK_SET) != 0)
        {
            return failure();
        }
        std::clearerr(file_.get());
        writing_ = false;
        return position;
    }

    pos_type seekoff(off_type offset, std::ios::seekdir direction, std::ios::openmode) override
    {
        // The Stream kernel requests only end-position queries. Other native
        // streambuf operations are deliberately unsupported private operations.
        if (offset != 0 || direction != std::ios::end)
        {
            return failure();
        }
        resetInput();
        if (std::fseek(file_.get(), 0, SEEK_END) != 0)
        {
            return failure();
        }
        std::clearerr(file_.get());
        writing_ = false;
        const auto position = std::ftell(file_.get());
        if (position < 0 || !std::in_range<off_type>(position))
        {
            return failure();
        }
        return pos_type(static_cast<off_type>(position));
    }

private:
    [[nodiscard]] static pos_type failure() noexcept
    {
        return pos_type(off_type{-1});
    }

    void resetInput() noexcept
    {
        setg(nullptr, nullptr, nullptr);
    }

    TemporaryFile file_;
    std::array<char, 16384> input_;
    bool writing_ = false;
};
}
