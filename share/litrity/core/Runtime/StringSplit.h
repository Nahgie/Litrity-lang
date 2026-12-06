#pragma once

#include "Runtime/StringSearch.h"

namespace litrity::runtime
{
// Emit all pieces, including empty edge/adjacent pieces. Borrowed pieces last
// only as long as text; callers own construction/rollback of their result.
// Empty separators return false before any emission. Callback allocation
// failures propagate to the existing runtime infrastructure boundary.
template <class Emit>
[[nodiscard]] bool splitString(std::string_view text,
                               std::string_view separator,
                               Emit&& emit,
                               std::pmr::memory_resource* resource = std::pmr::get_default_resource())
{
    if (separator.empty())
    {
        return false;
    }
    if (separator.size() > text.size())
    {
        emit(text);
        return true;
    }
    const BytePattern prepared(separator, resource);
    std::size_t cursor = 0;
    for (auto match = prepared.find(text); match != std::string_view::npos; match = prepared.find(text, cursor))
    {
        emit(text.substr(cursor, match - cursor));
        cursor = match + separator.size();
    }
    emit(text.substr(cursor));
    return true;
}
}
