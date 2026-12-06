#include "CLI/CliGuard.h"
#include "CLI/CommandLine.h"

#include <cstddef>
#include <string_view>
#include <vector>

namespace
{

int runArguments(int argumentCount, char** arguments)
{
    if (argumentCount < 0 || (argumentCount != 0 && arguments == nullptr))
    {
        return litrity::cli::reportInternalFailure();
    }

    std::vector<std::string_view> argumentViews;
    argumentViews.reserve(static_cast<std::size_t>(argumentCount));
    for (int index = 0; index < argumentCount; ++index)
    {
        if (arguments[index] == nullptr)
        {
            return litrity::cli::reportInternalFailure();
        }
        argumentViews.emplace_back(arguments[index]);
    }
    return litrity::cli::runCommandLine(argumentViews);
}

} // namespace

int main(int argumentCount, char** arguments) noexcept
{
    return litrity::cli::runGuarded(argumentCount, arguments, runArguments);
}
