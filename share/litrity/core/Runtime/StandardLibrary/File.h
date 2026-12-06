#pragma once

#include "Runtime/StandardLibrary/Kernel.h"
#include "Runtime/StandardLibrary/FileToken.h"
#include "Runtime/StandardLibrary/StreamScalar.h"
#include "Runtime/StandardLibrary/StreamResult.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <istream>
#include <limits>
#include <locale>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <ostream>
#include <print>
#include <span>
#include <spanstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace litrity::runtime::stdlib
{
enum class FileLoadStatus : std::uint32_t
{
    Complete,
    Missing,
    PermissionDenied,
    InvalidPath,
    InvalidText,
    IoError,
};

namespace file_detail
{
[[nodiscard]] inline bool isAsciiChunk(std::string_view text) noexcept
{
    // Only the presence of a high bit matters. Combine complete words so long
    // ASCII spans can be classified without a branch for each eight bytes.
    constexpr std::size_t blockSize = 128;
    while (text.size() >= blockSize)
    {
        std::uint64_t combined = 0;
        for (std::size_t i = 0; i < blockSize; i += sizeof(combined))
        {
            std::uint64_t word;
            std::memcpy(&word, text.data() + i, sizeof(word));
            combined |= word;
        }
        if ((combined & 0x8080808080808080ULL) != 0)
        {
            return false;
        }
        text.remove_prefix(blockSize);
    }
    return unicode::asciiPrefixLength(text) == text.size();
}

[[nodiscard]] inline bool isMemoryBuffer(const std::streambuf& buffer) noexcept
{
    // Identical type_info objects prove the exact standard type. If an implementation supplies
    // different objects for the same type, the ordinary Unicode stream path is still correct.
    using PmrStringBuffer = std::basic_stringbuf<char, std::char_traits<char>, std::pmr::polymorphic_allocator<char>>;
    const auto* kind = &typeid(buffer);
    return kind == &typeid(std::stringbuf) || kind == &typeid(std::spanbuf) || kind == &typeid(PmrStringBuffer);
}

[[nodiscard]] inline bool validPath(std::string_view path) noexcept
{
    return path.find('\0') == std::string_view::npos && unicode::isValidUtf8(path);
}

[[nodiscard]] inline FileLoadStatus openInput(std::ifstream& stream, const std::filesystem::path& path)
{
    // Observe just this open. A separate filesystem status query can describe another file.
    int openError;
    {
        struct RestoreErrno
        {
            int& slot;
            int saved;

            ~RestoreErrno()
            {
                slot = saved;
            }
        };

        int& slot = errno;
        const RestoreErrno restore{slot, std::exchange(slot, 0)};
        stream.open(path, std::ios::in | std::ios::binary);
        openError = slot;
    }
    if (stream.is_open())
    {
        return FileLoadStatus::Complete;
    }
    const auto error = std::error_code(openError, std::generic_category());
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory)
    {
        return FileLoadStatus::Missing;
    }
    if (error == std::errc::permission_denied || error == std::errc::operation_not_permitted)
    {
        return FileLoadStatus::PermissionDenied;
    }
    return FileLoadStatus::IoError;
}

template <bool Detailed, class Buffer, class Checkpoint>
[[nodiscard]] FileLoadStatus readFile(std::string_view path, Buffer& output, Checkpoint checkpoint)
{
    if (!validPath(path))
    {
        return FileLoadStatus::InvalidPath;
    }
    Buffer temporary(output.get_allocator());
    try
    {
        std::ifstream stream;
        // Re-throw a stream-buffer allocation exception instead of losing it in badbit.
        stream.exceptions(std::ios::badbit);
        if constexpr (Detailed)
        {
            const auto opened = openInput(stream, pathFromUtf8(path));
            if (opened != FileLoadStatus::Complete)
            {
                return opened;
            }
        }
        else
        {
            stream.open(pathFromUtf8(path), std::ios::in | std::ios::binary);
            if (!stream.is_open())
            {
                return FileLoadStatus::IoError;
            }
        }
        std::array<char, 16384> chunk;
        for (;;)
        {
            checkpoint(1);
            stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto count = stream.gcount();
            if (count > 0)
            {
                checkpoint(static_cast<std::uint64_t>(count));
                temporary.insert(temporary.end(), chunk.data(), chunk.data() + count);
            }
            if (stream.eof())
            {
                break;
            }
            if (!stream)
            {
                return FileLoadStatus::IoError;
            }
        }
        stream.clear();
        stream.close();
        if (stream.fail())
        {
            return FileLoadStatus::IoError;
        }
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return FileLoadStatus::IoError;
    }
    catch (const std::ios_base::failure&)
    {
        return FileLoadStatus::IoError;
    }
    output.swap(temporary);
    return FileLoadStatus::Complete;
}

template <class Checkpoint>
[[nodiscard]] bool writeFile(std::string_view path, std::string_view bytes, Checkpoint checkpoint)
{
    if (!validPath(path))
    {
        return false;
    }
    try
    {
        std::ofstream stream;
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        checkpoint(1);
        stream.open(pathFromUtf8(path), std::ios::out | std::ios::binary | std::ios::trunc);
        while (!bytes.empty())
        {
            const std::size_t count = bytes.size() < 16384 ? bytes.size() : 16384;
            checkpoint(static_cast<std::uint64_t>(count));
            stream.write(bytes.data(), static_cast<std::streamsize>(count));
            bytes.remove_prefix(count);
        }
        stream.flush();
        stream.close();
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
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryReadBytes(std::string_view path, std::pmr::vector<std::uint8_t>& output, Checkpoint checkpoint = {})
{
    return file_detail::readFile<false>(path, output, checkpoint) == FileLoadStatus::Complete;
}

template <bool Detailed = true, class Checkpoint = UnmeteredWork>
[[nodiscard]] FileLoadStatus readTextStatus(std::string_view path, std::pmr::string& output, Checkpoint checkpoint = {})
{
    std::pmr::string temporary(output.get_allocator());
    const auto loaded = file_detail::readFile<Detailed>(path, temporary, checkpoint);
    if (loaded != FileLoadStatus::Complete)
    {
        return loaded;
    }
    if (!unicode::isValidUtf8(temporary))
    {
        return FileLoadStatus::InvalidText;
    }
    output.swap(temporary);
    return FileLoadStatus::Complete;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryReadText(std::string_view path, std::pmr::string& output, Checkpoint checkpoint = {})
{
    return readTextStatus<false>(path, output, checkpoint) == FileLoadStatus::Complete;
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryWriteText(std::string_view path, std::string_view text, Checkpoint checkpoint = {})
{
    return unicode::isValidUtf8(text) && file_detail::writeFile(path, text, checkpoint);
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryWriteBytes(std::string_view path, std::span<const std::uint8_t> bytes, Checkpoint checkpoint = {})
{
    const std::string_view view = bytes.empty()
                                      ? std::string_view{}
                                      : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return file_detail::writeFile(path, view, checkpoint);
}

// Runtime arrays have private element wrappers. Fill bounded transfer blocks
// directly, without assuming their scalar subobjects form a C++ byte array.
template <class Read, class Checkpoint>
[[nodiscard]] bool tryWriteElements(std::string_view path, std::size_t count, Read read, Checkpoint checkpoint)
{
    if (!file_detail::validPath(path))
    {
        return false;
    }
    try
    {
        std::ofstream stream;
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        checkpoint(1);
        stream.open(pathFromUtf8(path), std::ios::out | std::ios::binary | std::ios::trunc);
        std::array<char, 16384> block;
        for (std::size_t position = 0; position < count;)
        {
            const auto length = std::min(count - position, block.size());
            checkpoint(static_cast<std::uint64_t>(length));
            for (std::size_t index = 0; index < length; ++index)
            {
                block[index] = static_cast<char>(read(position + index));
            }
            stream.write(block.data(), static_cast<std::streamsize>(length));
            position += length;
        }
        stream.flush();
        stream.close();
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

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryJoinPath(std::string_view base, std::string_view child, std::pmr::string& output, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(base.size()));
    checkpoint(static_cast<std::uint64_t>(child.size()));
    if (!file_detail::validPath(base) || !file_detail::validPath(child))
    {
        return false;
    }
    try
    {
        const auto joined = pathToUtf8(pathFromUtf8(base) / pathFromUtf8(child));
        if (!unicode::isValidUtf8(joined))
        {
            return false;
        }
        std::pmr::string temporary(joined, output.get_allocator());
        output.swap(temporary);
        return true;
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return false;
    }
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryRemove(std::string_view path, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(path.size()));
    if (!file_detail::validPath(path))
    {
        return false;
    }
    try
    {
        std::error_code error;
        checkpoint(1);
        const bool removed = std::filesystem::remove(pathFromUtf8(path), error);
        return removed && !error;
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return false;
    }
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool tryRename(std::string_view oldPath, std::string_view newPath, Checkpoint checkpoint = {})
{
    checkpoint(static_cast<std::uint64_t>(oldPath.size()));
    checkpoint(static_cast<std::uint64_t>(newPath.size()));
    if (!file_detail::validPath(oldPath) || !file_detail::validPath(newPath))
    {
        return false;
    }
    try
    {
        std::error_code error;
        checkpoint(1);
        std::filesystem::rename(pathFromUtf8(oldPath), pathFromUtf8(newPath), error);
        return !error;
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return false;
    }
}

template <class Checkpoint = UnmeteredWork>
[[nodiscard]] bool
tryListDirectory(std::string_view path, std::pmr::vector<std::pmr::string>& output, Checkpoint checkpoint = {})
{
    if (!file_detail::validPath(path))
    {
        return false;
    }
    std::pmr::vector<std::pmr::string> temporary(output.get_allocator());
    try
    {
        std::error_code error;
        auto iterator = std::filesystem::directory_iterator(pathFromUtf8(path), error);
        if (error)
        {
            return false;
        }
        const std::filesystem::directory_iterator end;
        while (iterator != end)
        {
            checkpoint(1);
            const auto entry = pathToUtf8(iterator->path());
            if (!unicode::isValidUtf8(entry))
            {
                return false;
            }
            temporary.emplace_back(entry);
            iterator.increment(error);
            if (error)
            {
                return false;
            }
        }
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return false;
    }
    std::sort(temporary.begin(),
              temporary.end(),
              [&](const auto& left, const auto& right)
              {
                  checkpoint(1);
                  return left < right;
              });
    output.swap(temporary);
    return true;
}

// The caller owns the shared gate and streams for a runtime image. Distinct images
// and unrelated host writes are outside this serialization boundary.
class StandardStreams
{
    friend class Input;

public:
    StandardStreams(std::istream& input, std::ostream& output, std::ostream& error) noexcept
        : input_(input)
        , output_(output)
        , error_(error)
    {
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadByte(std::uint8_t& output, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!input_.good() || input_.rdbuf() == nullptr)
        {
            return false;
        }
        try
        {
            checkpoint(1);
            const auto value = input_.rdbuf()->sbumpc();
            if (std::char_traits<char>::eq_int_type(value, std::char_traits<char>::eof()))
            {
                return false;
            }
            output = static_cast<std::uint8_t>(std::char_traits<char>::to_char_type(value));
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadChar(std::uint32_t& output, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!input_.good() || input_.rdbuf() == nullptr)
        {
            return false;
        }
        try
        {
            std::uint64_t consumed = 0;
            return stream_scalar_detail::read<false>(*input_.rdbuf(), output, consumed, 4, checkpoint) ==
                   file_token_detail::Result::Data;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool
    tryReadChunk(std::uint64_t maximum, std::pmr::vector<std::uint8_t>& output, Checkpoint checkpoint = {})
    {
        std::pmr::vector<std::uint8_t> temporary(output.get_allocator());
        checkpoint(1);
        if (maximum == 0)
        {
            output.swap(temporary);
            return true;
        }
        const std::lock_guard lock(mutex_);
        if (!input_.good() || input_.rdbuf() == nullptr)
        {
            return false;
        }
        std::array<char, 16384> block;
        try
        {
            while (maximum != 0)
            {
                const auto count = static_cast<std::streamsize>(std::min<std::uint64_t>(maximum, block.size()));
                checkpoint(1);
                const auto received = input_.rdbuf()->sgetn(block.data(), count);
                if (received < 0 || received > count)
                {
                    return false;
                }
                checkpoint(static_cast<std::uint64_t>(received));
                temporary.insert(temporary.end(), block.data(), block.data() + received);
                if (received < count)
                {
                    break;
                }
                maximum -= static_cast<std::uint64_t>(received);
            }
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
        output.swap(temporary);
        return true;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryWriteByte(std::uint8_t value, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!output_.good() || output_.rdbuf() == nullptr)
        {
            return false;
        }
        try
        {
            checkpoint(1);
            auto* buffer = output_.rdbuf();
            return !std::char_traits<char>::eq_int_type(buffer->sputc(static_cast<char>(value)),
                                                        std::char_traits<char>::eof()) &&
                   buffer->pubsync() == 0;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    template <bool Flush = true, class Read, class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryWriteElements(std::size_t count, Read read, Checkpoint checkpoint = {})
    {
        return writeElementsResult<Flush>(count, read, checkpoint).status == WriteStatus::Complete;
    }

    template <bool Flush = true, class Read, class Checkpoint = UnmeteredWork>
    [[nodiscard]] WriteResult writeElementsResult(std::size_t count, Read read, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!output_.good() || output_.rdbuf() == nullptr)
        {
            return {};
        }
        std::array<char, 16384> block;
        auto& buffer = *output_.rdbuf();
        const auto result = stream_result_detail::writeBlocks(
            buffer,
            count,
            [&](std::size_t offset, std::size_t length)
            {
                for (std::size_t index = 0; index < length; ++index)
                {
                    block[index] = static_cast<char>(read(offset + index));
                }
                return block.data();
            },
            [](std::uint64_t)
            {
                return true;
            },
            checkpoint);
        if constexpr (Flush)
        {
            return stream_result_detail::flush(buffer, result);
        }
        return result;
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] WriteResult writeTextResult(std::string_view text, bool error = false, Checkpoint checkpoint = {})
    {
        checkpoint(static_cast<std::uint64_t>(text.size()));
        if (!unicode::isValidUtf8(text))
        {
            return {};
        }
        const std::lock_guard lock(mutex_);
        auto& stream = error ? error_ : output_;
        if (!stream.good() || stream.rdbuf() == nullptr)
        {
            return {};
        }
        auto& buffer = *stream.rdbuf();
        const auto result = stream_result_detail::writeBlocks(
            buffer,
            text.size(),
            [&](std::size_t offset, std::size_t)
            {
                return text.data() + offset;
            },
            [](std::uint64_t)
            {
                return true;
            },
            checkpoint);
        return stream_result_detail::flush(buffer, result);
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadToken(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!input_.good() || input_.rdbuf() == nullptr)
        {
            return false;
        }
        std::pmr::string temporary(output.get_allocator());
        try
        {
            std::uint64_t consumed = 0;
            checkpoint(1);
            if (file_token_detail::read(
                    *input_.rdbuf(), temporary, consumed, std::numeric_limits<std::uint64_t>::max(), checkpoint) !=
                file_token_detail::Result::Data)
            {
                return false;
            }
            output.swap(temporary);
            return true;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool tryReadLine(std::pmr::string& output, Checkpoint checkpoint = {})
    {
        const std::lock_guard lock(mutex_);
        if (!input_.good())
        {
            return false;
        }
        std::pmr::string temporary(output.get_allocator());
        try
        {
            auto* buffer = input_.rdbuf();
            if (buffer == nullptr)
            {
                return false;
            }
            bool terminated = false;
            for (;;)
            {
                checkpoint(1);
                // Direct stream-buffer access preserves bad_alloc/resource exceptions.
                const auto value = buffer->sbumpc();
                if (std::char_traits<char>::eq_int_type(value, std::char_traits<char>::eof()))
                {
                    break;
                }
                const char character = std::char_traits<char>::to_char_type(value);
                if (character == '\n')
                {
                    terminated = true;
                    break;
                }
                temporary.push_back(character);
            }
            if (!terminated && temporary.empty())
            {
                return false;
            }
            if (terminated && !temporary.empty() && temporary.back() == '\r')
            {
                temporary.pop_back();
            }
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
        if (!unicode::isValidUtf8(temporary))
        {
            return false;
        }
        output.swap(temporary);
        return true;
    }

    template <class Checkpoint = UnmeteredWork> [[nodiscard]] bool tryFlush(Checkpoint checkpoint = {})
    {
        checkpoint(1);
        return tryWrite({});
    }

    template <bool Flush = true, class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool
    tryWrite(std::string_view text, bool newline = false, bool error = false, Checkpoint checkpoint = {})
    {
        if (!unicode::isValidUtf8(text))
        {
            return false;
        }
        const std::lock_guard lock(mutex_);
        auto& stream = error ? error_ : output_;
        if (!stream.good() || stream.rdbuf() == nullptr)
        {
            return false;
        }
        try
        {
            auto* buffer = stream.rdbuf();
            while (!text.empty())
            {
                const std::size_t count = text.size() < 16384 ? text.size() : 16384;
                checkpoint(static_cast<std::uint64_t>(count));
                if (buffer->sputn(text.data(), static_cast<std::streamsize>(count)) !=
                    static_cast<std::streamsize>(count))
                {
                    return false;
                }
                text.remove_prefix(count);
            }
            if (newline && std::char_traits<char>::eq_int_type(buffer->sputc('\n'), std::char_traits<char>::eof()))
            {
                return false;
            }
            return !Flush || buffer->pubsync() == 0;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

    template <class Checkpoint = UnmeteredWork>
    [[nodiscard]] bool printText(std::string_view text, bool newline, Checkpoint checkpoint = {})
    {
        return unicode::isValidUtf8(text) && printValidatedText(text, newline, checkpoint);
    }

    // Language strings already satisfy the UTF-8 invariant at the source, artifact and host boundaries.
    // Raw bytes must go through printText so an invalid sequence never reaches a Unicode terminal.
    template <bool UninterruptedFile = false, class Checkpoint = UnmeteredWork, class LiteralFormat = std::nullptr_t>
    [[nodiscard]] bool printValidatedText(std::string_view text,
                                          bool newline,
                                          Checkpoint&& checkpoint = {},
                                          LiteralFormat literal = nullptr)
    {
        constexpr bool hasLiteral = std::is_same_v<LiteralFormat, std::format_string<>>;
        static_assert(hasLiteral || std::is_same_v<LiteralFormat, std::nullptr_t>);
        static_assert(!UninterruptedFile || std::is_same_v<std::remove_cvref_t<Checkpoint>, UnmeteredWork>);
        const std::lock_guard lock(mutex_);
        auto* const buffer = output_.rdbuf();
        if (!output_.good() || buffer == nullptr)
        {
            return false;
        }
        try
        {
            std::size_t blockSize = 16384;
            if constexpr (UninterruptedFile)
            {
                // Keep host buffer overrides and custom encoding facets on their usual transfer boundaries.
                // Even without interruption, bounded chunks limit the standard formatter's temporary storage.
                if (text.size() > blockSize && &typeid(*buffer) == &typeid(std::filebuf) &&
                    buffer->getloc() == std::locale::classic())
                {
                    blockSize = 32768;
                }
            }
            const bool multiChunk = text.size() > blockSize;
            const bool directMemory = multiChunk && file_detail::isMemoryBuffer(*buffer);
            std::ostream* unicodeStream = nullptr;
            do
            {
                std::size_t count = std::min(blockSize, text.size());
                if (count < text.size())
                {
                    // Keep a complete scalar at each transfer and cancellation boundary.
                    while ((static_cast<std::uint8_t>(text[count]) & 0xC0U) == 0x80U)
                    {
                        --count;
                    }
                }
                const auto chunk = text.substr(0, count);
                const bool line = newline && count == text.size();
                checkpoint(static_cast<std::uint64_t>(count) + static_cast<std::uint64_t>(line));
                if (directMemory || (!hasLiteral && file_detail::isAsciiChunk(chunk)) ||
                    (!multiChunk && file_detail::isMemoryBuffer(*buffer)))
                {
                    const auto length = static_cast<std::streamsize>(count);
                    if (count != 0 && buffer->sputn(chunk.data(), length) != length)
                    {
                        return false;
                    }
                    if (line && std::char_traits<char>::eq_int_type(buffer->sputc('\n'), std::char_traits<char>::eof()))
                    {
                        return false;
                    }
                }
                else
                {
                    if (!unicodeStream)
                    {
                        unicodeStream = &unicodeOutput(*buffer);
                    }
                    if constexpr (hasLiteral)
                    {
                        if (!multiChunk)
                        {
                            if (line)
                            {
                                std::println(*unicodeStream, literal);
                            }
                            else
                            {
                                std::print(*unicodeStream, literal);
                            }
                            break;
                        }
                    }
                    if (line)
                    {
                        std::println(*unicodeStream, "{}", chunk);
                    }
                    else
                    {
                        std::print(*unicodeStream, "{}", chunk);
                    }
                }
                text.remove_prefix(count);
            } while (!text.empty());
            return buffer->pubsync() == 0;
        }
        catch (const std::ios_base::failure&)
        {
            return false;
        }
    }

private:
    [[nodiscard]] std::ostream& unicodeOutput(std::streambuf& buffer)
    {
        // A private error mask propagates resource failures without changing host stream settings.
        if (!printStream_)
        {
            printStream_ = std::make_unique<std::ostream>(&buffer);
            printStream_->exceptions(std::ios::badbit | std::ios::failbit);
        }
        else
        {
            // Rebinding clears an earlier error without dereferencing the host's previous buffer.
            printStream_->rdbuf(&buffer);
        }
        return *printStream_;
    }

    std::istream& input_;
    std::ostream& output_;
    std::ostream& error_;
    std::unique_ptr<std::ostream> printStream_;
    std::mutex mutex_;
};

[[nodiscard]] inline StandardStreams& standardStreams()
{
    static StandardStreams streams(std::cin, std::cout, std::cerr);
    return streams;
}
}
