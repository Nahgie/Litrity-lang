#pragma once

#include <array>
#include <charconv>
#include <concepts>
#include <iostream>
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>

namespace litrity::support
{

// Failure reporting must preserve the original failure even if an output sink
// throws. Formatting uses stack storage and never consults the host locale.
class DiagnosticOutput
{
public:
    explicit DiagnosticOutput(std::ostream& stream = std::cerr) noexcept
        : stream_(stream)
    {
    }

    void write(std::string_view text) noexcept
    {
        try
        {
            const std::scoped_lock lock(outputMutex_);
            auto* buffer = stream_.rdbuf();
            if (buffer == nullptr)
            {
                return;
            }
            while (!text.empty())
            {
                const auto count = std::in_range<std::streamsize>(text.size())
                                       ? static_cast<std::streamsize>(text.size())
                                       : std::numeric_limits<std::streamsize>::max();
                const auto written = buffer->sputn(text.data(), count);
                if (written <= 0 || written > count)
                {
                    return;
                }
                text.remove_prefix(static_cast<std::size_t>(written));
            }
        }
        catch (...)
        {
            // The caller still returns its failure status or terminates.
        }
    }

    template <std::integral Integer>
        requires(!std::same_as<Integer, bool>)
    void write(Integer value) noexcept
    {
        std::array<char, std::numeric_limits<Integer>::digits10 + 3> storage;
        const auto result = std::to_chars(storage.data(), storage.data() + storage.size(), value);
        if (result.ec == std::errc{})
        {
            write(std::string_view(storage.data(), static_cast<std::size_t>(result.ptr - storage.data())));
        }
    }

    void flush() noexcept
    {
        try
        {
            const std::scoped_lock lock(outputMutex_);
            if (auto* buffer = stream_.rdbuf())
            {
                static_cast<void>(buffer->pubsync());
            }
        }
        catch (...)
        {
            // Output failure must not replace the diagnosed failure.
        }
    }

private:
    inline static std::mutex outputMutex_;
    std::ostream& stream_;
};

} // namespace litrity::support
