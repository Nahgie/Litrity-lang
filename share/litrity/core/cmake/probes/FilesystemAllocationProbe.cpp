#include "AlignedAllocation.h"

#include <cstdint>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
// Only allocations on the calling thread are injected. Setup, the explicit
// oracle, output and cleanup are outside the armed interval.
thread_local bool armed = false;
thread_local bool fired = false;
thread_local std::size_t attempts = 0;
thread_local std::size_t selected = 0;
const char* activeMode = "setup";

void injectFailure()
{
    if (armed && ++attempts == selected)
    {
        armed = false;
        fired = true;
        throw std::bad_alloc{};
    }
}

void arm(std::size_t ordinal) noexcept
{
    selected = ordinal;
    attempts = 0;
    fired = false;
    armed = true;
}

void* allocate(std::size_t size)
{
    injectFailure();
    for (;;)
    {
        if (auto* memory = std::malloc(size == 0 ? 1 : size))
        {
            return memory;
        }
        const auto handler = std::get_new_handler();
        if (!handler)
        {
            throw std::bad_alloc{};
        }
        handler();
    }
}

void* allocateAligned(std::size_t size, std::size_t alignment)
{
    injectFailure();
    for (;;)
    {
        try
        {
            return litrity::test::allocateAligned(size, alignment);
        }
        catch (const std::bad_alloc&)
        {
            const auto handler = std::get_new_handler();
            if (!handler)
            {
                throw;
            }
            handler();
        }
    }
}

[[noreturn]] void terminated() noexcept
{
    armed = false;
    std::fprintf(
        stderr, "TERMINATE filesystem-allocation mode=%s ordinal=%zu fired=%d\n", activeMode, selected, fired ? 1 : 0);
    std::_Exit(90);
}

void require(bool condition, const char* message)
{
    if (!condition)
    {
        armed = false;
        throw std::runtime_error(message);
    }
}

class Fixture
{
public:
    explicit Fixture(const std::filesystem::path& directory)
        : root(directory)
        , empty(root / "empty")
    {
        require(std::filesystem::create_directory(root), "fixture root must be newly created");
        require(std::filesystem::create_directory(empty), "cannot create empty fixture");
        const auto branch = root / "branch";
        const auto nested = branch / "nested";
        require(std::filesystem::create_directory(branch), "cannot create branch fixture");
        require(std::filesystem::create_directory(nested), "cannot create nested fixture");
        flat.push_back(empty);
        flat.push_back(branch);
        for (const char prefix : {'a', 'b', 'c'})
        {
            auto path = root / (std::string(1, prefix) + std::string(40, 'x') + ".lits");
            write(path);
            flat.push_back(std::move(path));
        }
        recursive = flat;
        recursive.push_back(nested);
        recursive.push_back(branch / "leaf.lits");
        recursive.push_back(nested / "leaf.lits");
        write(recursive[6]);
        write(recursive[7]);
    }

    std::filesystem::path root;
    std::filesystem::path empty;
    std::vector<std::filesystem::path> flat;
    std::vector<std::filesystem::path> recursive;

private:
    static void write(const std::filesystem::path& path)
    {
        std::ofstream stream(path, std::ios::binary);
        stream << "fixture\n";
        stream.close();
        require(bool(stream), "cannot write fixture");
    }
};

void observe(const std::filesystem::path& path,
             const std::vector<std::filesystem::path>& expected,
             std::array<bool, 8>& seen)
{
    // path::compare and these fixed-size observations allocate no storage.
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        if (path == expected[index])
        {
            require(!seen[index], "duplicate directory entry");
            seen[index] = true;
            return;
        }
    }
    require(false, "unexpected directory entry");
}

template <typename Iterator, bool ErrorCode>
void construct(std::optional<Iterator>& iterator, const std::filesystem::path& path, std::error_code& error)
{
    if constexpr (ErrorCode)
    {
        iterator.emplace(path, error);
    }
    else
    {
        iterator.emplace(path);
    }
}

template <typename Iterator, bool ErrorCode>
std::size_t
sweep(const Fixture& fixture, bool increment, bool empty, const std::vector<std::filesystem::path>& expected)
{
    constexpr std::size_t kMaximumOrdinal = 4096;
    for (std::size_t ordinal = 1; ordinal <= kMaximumOrdinal; ++ordinal)
    {
        std::optional<Iterator> iterator;
        std::error_code error;
        std::array<bool, 8> seen{};
        if (increment)
        {
            construct<Iterator, ErrorCode>(iterator, fixture.root, error);
            require(!error && *iterator != Iterator{}, "increment fixture construction failed");
        }
        bool caught = false;
        arm(ordinal);
        try
        {
            if (increment)
            {
                while (*iterator != Iterator{})
                {
                    observe((*iterator)->path(), expected, seen);
                    if constexpr (ErrorCode)
                    {
                        iterator->increment(error);
                    }
                    else
                    {
                        ++*iterator;
                    }
                    require(!error, "increment returned a filesystem error");
                }
            }
            else
            {
                construct<Iterator, ErrorCode>(iterator, empty ? fixture.empty : fixture.root, error);
            }
        }
        catch (const std::bad_alloc&)
        {
            caught = true;
        }
        armed = false;
        require(caught == fired, "injected allocation failure was lost or an unrelated failure occurred");
        if (!fired)
        {
            require(!error && iterator.has_value(), "constructor returned an error");
            if (increment)
            {
                for (std::size_t index = 0; index < expected.size(); ++index)
                {
                    require(seen[index], "missing directory entry");
                }
            }
            else
            {
                require((*iterator == Iterator{}) == empty, "wrong empty-directory result");
                if (!empty)
                {
                    observe((*iterator)->path(), fixture.flat, seen);
                }
            }
            // Destruction is part of completion. Never reuse a failed iterator.
            iterator.reset();
            require(attempts == ordinal - 1, "inconsistent final allocation count");
            return attempts;
        }
        iterator.reset();
        std::fprintf(stderr, "CAUGHT filesystem-allocation mode=%s ordinal=%zu\n", activeMode, ordinal);
    }
    throw std::runtime_error("allocation sweep exceeded its bounded ordinal budget");
}

template <bool ErrorCode> std::size_t run(const Fixture& fixture, bool recursive, bool increment, bool empty)
{
    if (recursive)
    {
        return sweep<std::filesystem::recursive_directory_iterator, ErrorCode>(
            fixture, increment, empty, fixture.recursive);
    }
    return sweep<std::filesystem::directory_iterator, ErrorCode>(fixture, increment, empty, fixture.flat);
}

template <bool Aligned, bool Array, bool NoThrow> void* allocateHook(std::size_t size)
{
    constexpr auto alignment = std::align_val_t{64};
    if constexpr (Aligned && Array && NoThrow)
    {
        return ::operator new[](size, alignment, std::nothrow);
    }
    else if constexpr (Aligned && Array)
    {
        return ::operator new[](size, alignment);
    }
    else if constexpr (Aligned && NoThrow)
    {
        return ::operator new(size, alignment, std::nothrow);
    }
    else if constexpr (Aligned)
    {
        return ::operator new(size, alignment);
    }
    else if constexpr (Array && NoThrow)
    {
        return ::operator new[](size, std::nothrow);
    }
    else if constexpr (Array)
    {
        return ::operator new[](size);
    }
    else if constexpr (NoThrow)
    {
        return ::operator new(size, std::nothrow);
    }
    else
    {
        return ::operator new(size);
    }
}

template <bool Aligned, bool Array> void freeHook(void* memory, std::size_t size, std::int32_t form) noexcept
{
    constexpr auto alignment = std::align_val_t{64};
    if constexpr (Aligned && Array)
    {
        switch (form)
        {
        case 0:
            ::operator delete[](memory, alignment);
            break;
        case 1:
            ::operator delete[](memory, size, alignment);
            break;
        default:
            ::operator delete[](memory, alignment, std::nothrow);
            break;
        }
    }
    else if constexpr (Aligned)
    {
        switch (form)
        {
        case 0:
            ::operator delete(memory, alignment);
            break;
        case 1:
            ::operator delete(memory, size, alignment);
            break;
        default:
            ::operator delete(memory, alignment, std::nothrow);
            break;
        }
    }
    else if constexpr (Array)
    {
        switch (form)
        {
        case 0:
            ::operator delete[](memory);
            break;
        case 1:
            ::operator delete[](memory, size);
            break;
        default:
            ::operator delete[](memory, std::nothrow);
            break;
        }
    }
    else
    {
        switch (form)
        {
        case 0:
            ::operator delete(memory);
            break;
        case 1:
            ::operator delete(memory, size);
            break;
        default:
            ::operator delete(memory, std::nothrow);
            break;
        }
    }
}

template <bool Aligned, bool Array, bool NoThrow> void checkHook()
{
    for (const std::size_t size : {std::size_t{0}, std::size_t{7}})
    {
        for (std::int32_t form = 0; form != 3; ++form)
        {
            auto* memory = allocateHook<Aligned, Array, NoThrow>(size);
            require(memory != nullptr, "allocation hook normal path failed");
            freeHook<Aligned, Array>(memory, size, form);
            freeHook<Aligned, Array>(nullptr, size, form);
        }
    }
    bool caught = false;
    void* memory = nullptr;
    arm(1);
    try
    {
        memory = allocateHook<Aligned, Array, NoThrow>(7);
    }
    catch (const std::bad_alloc&)
    {
        caught = true;
    }
    armed = false;
    freeHook<Aligned, Array>(memory, 7, 0);
    require(fired && attempts == 1 && memory == nullptr && caught != NoThrow, "allocation hook failure path failed");
}

void checkHooks()
{
    checkHook<false, false, false>();
    checkHook<false, false, true>();
    checkHook<false, true, false>();
    checkHook<false, true, true>();
    checkHook<true, false, false>();
    checkHook<true, false, true>();
    checkHook<true, true, false>();
    checkHook<true, true, true>();
}
} // namespace

void* operator new(std::size_t size)
{
    return allocate(size);
}

void* operator new[](std::size_t size)
{
    return allocate(size);
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete[](void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
    std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
    std::free(memory);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    return allocateAligned(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return ::operator new(size, alignment);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
    litrity::test::freeAligned(memory);
}

void operator delete[](void* memory, std::align_val_t alignment) noexcept
{
    ::operator delete(memory, alignment);
}

void operator delete(void* memory, std::size_t, std::align_val_t alignment) noexcept
{
    ::operator delete(memory, alignment);
}

void operator delete[](void* memory, std::size_t, std::align_val_t alignment) noexcept
{
    ::operator delete(memory, alignment);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try
    {
        return ::operator new(size);
    }
    catch (...)
    {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, tag);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    try
    {
        return ::operator new(size, alignment);
    }
    catch (...)
    {
        return nullptr;
    }
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, alignment, tag);
}

void operator delete(void* memory, const std::nothrow_t&) noexcept
{
    ::operator delete(memory);
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept
{
    ::operator delete[](memory);
}

void operator delete(void* memory, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    ::operator delete(memory, alignment);
}

void operator delete[](void* memory, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    ::operator delete[](memory, alignment);
}

int main(int argc, char** argv)
{
    std::set_terminate(terminated);
    std::set_new_handler(nullptr);
    try
    {
        checkHooks();
        require(argc == 3, "usage: filesystem-allocation-probe mode fresh-fixture-directory");
        activeMode = argv[1];
        std::string_view mode(argv[1]);
        const bool recursive = mode.starts_with("recursive-");
        require(recursive || mode.starts_with("ordinary-"), "unknown iterator mode");
        mode.remove_prefix(recursive ? 10 : 9);
        const bool increment = mode.starts_with("increment-");
        const bool empty = mode.starts_with("empty-");
        require(increment || empty || mode.starts_with("construct-"), "unknown operation mode");
        mode.remove_prefix(increment ? 10 : (empty ? 6 : 10));
        require(mode == "error" || mode == "throw", "unknown overload mode");
        const Fixture fixture{std::filesystem::path(argv[2])};
        const auto failures = mode == "error" ? run<true>(fixture, recursive, increment, empty)
                                              : run<false>(fixture, recursive, increment, empty);
        const auto entries = empty ? 0 : (increment ? (recursive ? fixture.recursive.size() : fixture.flat.size()) : 1);
        require(std::filesystem::remove_all(fixture.root) != 0, "fixture cleanup failed");
        std::printf("PASS filesystem-allocation mode=%s failures=%zu entries=%zu\n", activeMode, failures, entries);
        return std::fflush(stdout) == 0 ? 0 : 1;
    }
    catch (const std::exception& error)
    {
        armed = false;
        std::fprintf(stderr, "FAIL filesystem-allocation mode=%s: %s\n", activeMode, error.what());
        return 1;
    }
    catch (...)
    {
        armed = false;
        std::fprintf(stderr, "FAIL filesystem-allocation mode=%s: unknown exception\n", activeMode);
        return 1;
    }
}
