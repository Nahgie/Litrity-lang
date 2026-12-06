#include "VM/ContainerStorage.h"

#include <algorithm>
#include <exception>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace litrity::detail
{
namespace
{
template <std::size_t Index = 0>
VmContainerStorageData makeStorage(ContainerKind kind, std::pmr::memory_resource* resource)
{
    using Alternative = std::variant_alternative_t<Index, VmContainerStorageData>;
    if (kind == Alternative::kind)
    {
        return VmContainerStorageData(std::in_place_index<Index>, resource);
    }
    if constexpr (Index + 1 < std::variant_size_v<VmContainerStorageData>)
    {
        return makeStorage<Index + 1>(kind, resource);
    }
    else
    {
        throw std::logic_error("invalid VM container family");
    }
}

// Return the group start only for operations whose result depends on duplicate order.
template <bool First, class Alternative> auto findKey(Alternative& alternative, const VmValue& key)
{
    constexpr auto kind = std::remove_cvref_t<Alternative>::kind;
    auto& cells = alternative.cells;
    if constexpr (First && kind == ContainerKind::HashMultimap)
    {
        const auto [first, last] = cells.equal_range(key);
        return first != last ? first : cells.end();
    }
    else if constexpr (kind >= ContainerKind::HashMap && kind <= ContainerKind::HashMultiset)
    {
        return cells.find(key);
    }
    else
    {
        const auto position = cells.lower_bound(key);
        if (position == cells.end())
        {
            return position;
        }
        // lower_bound already excluded stored keys strictly less than the search key.
        if constexpr (isMapContainerKind(kind))
        {
            return VmKeyLess{}(key, position->first) ? cells.end() : position;
        }
        else
        {
            return VmKeyLess{}(key, *position) ? cells.end() : position;
        }
    }
}

template <bool First> const VmValue* findStoredValue(const VmContainerStorage& storage, const VmValue& key)
{
    return storage.visit(
        [&key](const auto& alternative) -> const VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMapContainerKind(kind) || isSetContainerKind(kind))
            {
                const auto position = findKey<First>(alternative, key);
                if (position == alternative.cells.end())
                {
                    return nullptr;
                }
                if constexpr (isMapContainerKind(kind))
                {
                    return &position->second;
                }
                else
                {
                    return &*position;
                }
            }
            else
            {
                return nullptr;
            }
        });
}

template <class Cells> auto listPosition(Cells& cells, std::size_t index)
{
    if (index <= cells.size() / 2)
    {
        auto iterator = cells.begin();
        std::advance(iterator, static_cast<typename Cells::difference_type>(index));
        return iterator;
    }
    auto iterator = cells.end();
    std::advance(iterator, -static_cast<typename Cells::difference_type>(cells.size() - index));
    return iterator;
}

void reserveOne(VmCells& cells)
{
    if (cells.size() == cells.max_size())
    {
        throw std::length_error("VM container size limit");
    }
    if (cells.size() == cells.capacity())
    {
        const auto capacity = cells.capacity();
        const auto next =
            capacity > cells.max_size() / 2 ? cells.max_size() : std::max<std::size_t>(std::size_t{4}, capacity * 2);
        cells.reserve(std::min(next, cells.max_size()));
    }
}

template <class Map> bool insertFlatMap(Map& map, const VmValue& key, const VmValue& value, bool replace)
{
    constexpr bool multi = std::is_same_v<Map, VmFlatMultimap>;
    const auto position = multi ? map.upper_bound(key) : map.lower_bound(key);
    if constexpr (!multi)
    {
        if (position != map.end() && VmKeyEqual{}(position->first, key))
        {
            if (replace)
            {
                VmValue prepared(value);
                position->second = std::move(prepared);
            }
            return false;
        }
    }
    const auto index = static_cast<std::size_t>(position - map.begin());
    VmValue preparedKey(key);
    VmValue preparedValue(value);
    auto extracted = std::move(map).extract();
    try
    {
        reserveOne(extracted.keys);
        reserveOne(extracted.values);
    }
    catch (...)
    {
        // Both arrays remain complete when either allocation fails. The
        // publication restores the key/value invariant before unwinding.
        map.replace(std::move(extracted.keys), std::move(extracted.values));
        throw;
    }
    extracted.keys.insert(extracted.keys.begin() + static_cast<VmCells::difference_type>(index),
                          std::move(preparedKey));
    extracted.values.insert(extracted.values.begin() + static_cast<VmCells::difference_type>(index),
                            std::move(preparedValue));
    map.replace(std::move(extracted.keys), std::move(extracted.values));
    return true;
}

template <class Set> bool insertFlatSet(Set& set, const VmValue& key)
{
    constexpr bool multi = std::is_same_v<Set, VmFlatMultiset>;
    const auto position = multi ? set.upper_bound(key) : set.lower_bound(key);
    if constexpr (!multi)
    {
        if (position != set.end() && VmKeyEqual{}(*position, key))
        {
            return false;
        }
    }
    const auto index = static_cast<std::size_t>(position - set.begin());
    VmValue prepared(key);
    auto extracted = std::move(set).extract();
    try
    {
        reserveOne(extracted);
    }
    catch (...)
    {
        set.replace(std::move(extracted));
        throw;
    }
    extracted.insert(extracted.begin() + static_cast<VmCells::difference_type>(index), std::move(prepared));
    set.replace(std::move(extracted));
    return true;
}
} // namespace

bool VmKeyLess::operator()(const VmValue& left, const VmValue& right) const noexcept
{
    // Validated associative storage has one exact nominal key type. These two
    // comparisons also keep the internal predicate total for rejected fixtures.
    if (left.type != right.type)
    {
        return left.type < right.type;
    }
    if (left.enumType != right.enumType)
    {
        return left.enumType < right.enumType;
    }
    return sameType(left, right);
}

bool VmKeyLess::sameType(const VmValue& left, const VmValue& right) noexcept
{
    if (isSignedIntegerType(left.type))
    {
        return left.scalar.signedInteger() < right.scalar.signedInteger();
    }
    if (isUnsignedIntegerType(left.type))
    {
        return left.scalar.unsignedInteger() < right.scalar.unsignedInteger();
    }
    if (left.type == ValueType::Char)
    {
        return left.scalar.character() < right.scalar.character();
    }
    if (left.type == ValueType::String)
    {
        if (!left.stringValue() || !right.stringValue())
        {
            return !left.stringValue() && static_cast<bool>(right.stringValue());
        }
        return *left.stringValue() < *right.stringValue();
    }
    return false;
}

bool VmKeyEqual::operator()(const VmValue& left, const VmValue& right) const noexcept
{
    if (left.type != right.type || left.enumType != right.enumType)
    {
        return false;
    }
    if (isIntegerType(left.type))
    {
        // Both signed and unsigned integer payloads store the full 64-bit representation.
        return left.scalar.unsignedInteger() == right.scalar.unsignedInteger();
    }
    if (left.type == ValueType::Char)
    {
        return left.scalar.character() == right.scalar.character();
    }
    if (left.type == ValueType::String)
    {
        const auto& a = left.stringValue();
        const auto& b = right.stringValue();
        return a == b || (a && b && *a == *b);
    }
    // The ordering also considers unsupported values with identical tags equivalent.
    return true;
}

std::size_t VmKeyHash::operator()(const VmValue& key) const
{
    const auto hash = canonicalMapKeyHash(key);
    if (!hash)
    {
        throw std::logic_error("invalid VM associative key");
    }
    if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t))
    {
        return static_cast<std::size_t>(*hash ^ (*hash >> 32));
    }
    return static_cast<std::size_t>(*hash);
}

VmContainerStorage::VmContainerStorage(ContainerKind kind, std::pmr::memory_resource* resource)
    : resource_(resource)
    , data_(makeStorage(kind, resource))
{
}

VmContainerStorage::~VmContainerStorage()
{
    // Final shared ownership may be released by a cursor or a temporary handle,
    // without passing through a containing VmValue's disposal first.
    while (auto* value = nextOwnedValue())
    {
        value->managed.clear();
    }
}

VmValue* VmContainerStorage::nextOwnedContainerValue() noexcept
{
    return visit(
        [](auto& alternative) -> VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isSetContainerKind(kind))
            {
                // Validated keys are scalar or immutable strings; none owns a
                // recursive value graph. Their ordinary destruction is shallow.
                return nullptr;
            }
            else
            {
                auto& cells = alternative.iterable();
                while (!cells.empty())
                {
                    if constexpr (isMapContainerKind(kind))
                    {
                        const auto endpoint = [&cells]
                        {
                            if constexpr (kind == ContainerKind::HashMap || kind == ContainerKind::HashMultimap)
                            {
                                return cells.begin();
                            }
                            else
                            {
                                return std::prev(cells.end());
                            }
                        }();
                        if (!endpoint->second.managed.empty())
                        {
                            return &endpoint->second;
                        }
                        // Flat erase removes the last pair without moving survivors.
                        // Node-based containers erase the selected association by iterator.
                        cells.erase(endpoint);
                    }
                    else
                    {
                        auto& value = cells.back();
                        if (!value.managed.empty())
                        {
                            return &value;
                        }
                        cells.pop_back();
                    }
                }
                return nullptr;
            }
        });
}

VmContainerStorage::VmContainerStorage(const VmContainerStorage& source)
    : resource_(source.resource_)
    , data_(std::visit(
          [](const auto& alternative) -> VmContainerStorageData
          {
              using Alternative = std::remove_cvref_t<decltype(alternative)>;
              return VmContainerStorageData(std::in_place_type<Alternative>, alternative);
          },
          source.data_))
    , rows_(source.rows_)
    , columns_(source.columns_)
    , generation_(source.generation_)
    , mappedIdentity_(source.mappedIdentity_)
{
}

VmContainerStorage::VmContainerStorage(const VmContainerStorage& source, const VmValue& excludedMapped)
    : VmContainerStorage(source.kind(), source.resource_)
{
    using Alternative = VmContainerAlternative<ContainerKind::HashMultimap, VmHashMultimap>;
    const auto& original = source.as<Alternative>().cells;
    auto& replacement = as<Alternative>().cells;
    replacement.reserve(original.empty() ? 0 : original.size() - 1);
    bool excluded = false;
    for (const auto& [key, value] : original)
    {
        if (&value == &excludedMapped)
        {
            excluded = true;
        }
        else
        {
            replacement.emplace(key, value);
        }
    }
    if (!excluded)
    {
        throw std::logic_error("hash-multi removal lost its selected association");
    }
    generation_ = source.generation_;
    invalidateMappedOwners();
}

ContainerKind VmContainerStorage::kind() const noexcept
{
    return std::visit(
        [](const auto& alternative)
        {
            return alternative.kind;
        },
        data_);
}

std::pmr::memory_resource* VmContainerStorage::resource() const noexcept
{
    return resource_;
}

std::size_t VmContainerStorage::size() const noexcept
{
    return std::visit(
        [](const auto& alternative)
        {
            if constexpr (std::remove_cvref_t<decltype(alternative)>::kind == ContainerKind::Matrix)
            {
                return alternative.cells.size() + alternative.integers.size();
            }
            return alternative.cells.size();
        },
        data_);
}

std::size_t VmContainerStorage::rows() const noexcept
{
    return rows_;
}

std::size_t VmContainerStorage::columns() const noexcept
{
    return columns_;
}

VmValue* VmContainerStorage::indexed(std::size_t index)
{
    if (packedMatrix())
    {
        if (index >= size())
        {
            return nullptr;
        }
        materializeMatrix();
    }
    return visit(
        [index](auto& alternative) -> VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            auto& cells = alternative.cells;
            if constexpr (kind == ContainerKind::List || kind == ContainerKind::Deque || kind == ContainerKind::Matrix)
            {
                if (index >= cells.size())
                {
                    return nullptr;
                }
                if constexpr (kind == ContainerKind::List)
                {
                    return &*listPosition(cells, index);
                }
                else
                {
                    return &cells[index];
                }
            }
            else
            {
                return nullptr;
            }
        });
}

bool VmContainerStorage::packedMatrix() const noexcept
{
    const auto* matrix = std::get_if<VmMatrixStorage>(&data_);
    return matrix && !matrix->integers.empty();
}

const VmValue* VmContainerStorage::readMatrix(std::size_t index, VmValue& scratch) const
{
    const auto& matrix = std::get<VmMatrixStorage>(data_);
    if (matrix.integers.empty())
    {
        return index < matrix.cells.size() ? &matrix.cells[index] : nullptr;
    }
    if (index >= matrix.integers.size())
    {
        return nullptr;
    }
    scratch.type = ValueType::I32;
    scratch.initialized = true;
    scratch.scalar.setSignedInteger(matrix.integers[index]);
    return &scratch;
}

void VmContainerStorage::materializeMatrix()
{
    auto& matrix = std::get<VmMatrixStorage>(data_);
    if (matrix.integers.empty())
    {
        return;
    }
    VmCells values{runtime::ResourceAllocator<VmValue>(resource_)};
    values.reserve(matrix.integers.size());
    for (auto integer : matrix.integers)
    {
        auto& cell = values.emplace_back(
            VmValue{.type = ValueType::I32, .initialized = true, .managed = VmManagedPayload(resource_)});
        cell.scalar.setSignedInteger(integer);
    }
    matrix.cells.swap(values);
    decltype(matrix.integers)(matrix.integers.get_allocator()).swap(matrix.integers);
}

void VmContainerStorage::writeMatrix(std::size_t index, const VmValue& value)
{
    auto& matrix = std::get<VmMatrixStorage>(data_);
    if (!matrix.integers.empty() && value.type == ValueType::I32 && value.initialized &&
        value.enumType == kInvalidIrEnumId && value.managed.empty())
    {
        matrix.integers.at(index) = static_cast<std::int32_t>(value.scalar.signedInteger());
        return;
    }
    materializeMatrix();
    matrix.cells.at(index) = value;
}

VmValue* VmContainerStorage::coordinate(std::size_t row, std::size_t column)
{
    if (kind() != ContainerKind::Matrix || row >= rows_ || column >= columns_)
    {
        return nullptr;
    }
    materializeMatrix();
    auto& cells = std::get<VmMatrixStorage>(data_).cells;
    std::mdspan<VmValue, std::dextents<std::size_t, 2>> view(cells.data(), rows_, columns_);
    return &view[row, column];
}

VmValue* VmContainerStorage::front()
{
    return visit(
        [](auto& alternative) -> VmValue*
        {
            if constexpr (isSequenceContainerKind(std::remove_cvref_t<decltype(alternative)>::kind))
            {
                return alternative.cells.empty() ? nullptr : &alternative.cells.front();
            }
            else
            {
                return nullptr;
            }
        });
}

const VmValue* VmContainerStorage::front() const
{
    return visit(
        [](const auto& alternative) -> const VmValue*
        {
            if constexpr (isSequenceContainerKind(std::remove_cvref_t<decltype(alternative)>::kind))
            {
                return alternative.cells.empty() ? nullptr : &alternative.cells.front();
            }
            else
            {
                return nullptr;
            }
        });
}

VmValue* VmContainerStorage::back()
{
    return visit(
        [](auto& alternative) -> VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (kind == ContainerKind::List || kind == ContainerKind::Deque)
            {
                return alternative.cells.empty() ? nullptr : &alternative.cells.back();
            }
            else
            {
                return nullptr;
            }
        });
}

const VmValue* VmContainerStorage::back() const
{
    return visit(
        [](const auto& alternative) -> const VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (kind == ContainerKind::List || kind == ContainerKind::Deque)
            {
                return alternative.cells.empty() ? nullptr : &alternative.cells.back();
            }
            else
            {
                return nullptr;
            }
        });
}

void VmContainerStorage::push(const VmValue& value, bool atFront)
{
    invalidateMappedOwners();
    visit(
        [&](auto& alternative)
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (kind == ContainerKind::List || kind == ContainerKind::Deque)
            {
                if (atFront)
                {
                    alternative.cells.push_front(value);
                }
                else
                {
                    alternative.cells.push_back(value);
                }
            }
            else if constexpr (kind == ContainerKind::Queue)
            {
                if (atFront)
                {
                    throw std::logic_error("queue has no front insertion");
                }
                alternative.cells.push(value);
            }
            else
            {
                throw std::logic_error("container has no sequence insertion");
            }
        });
}

void VmContainerStorage::pop(bool atFront)
{
    if (size() == 0)
    {
        throw std::out_of_range("empty VM sequence");
    }
    invalidateMappedOwners();
    visit(
        [atFront](auto& alternative)
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (kind == ContainerKind::List || kind == ContainerKind::Deque)
            {
                if (atFront)
                {
                    alternative.cells.pop_front();
                }
                else
                {
                    alternative.cells.pop_back();
                }
            }
            else if constexpr (kind == ContainerKind::Queue)
            {
                if (!atFront)
                {
                    throw std::logic_error("queue has no back removal");
                }
                alternative.cells.pop();
            }
            else
            {
                throw std::logic_error("container has no sequence removal");
            }
        });
}

void VmContainerStorage::clear()
{
    invalidateMappedOwners();
    visit(
        [](auto& alternative)
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            auto& cells = alternative.iterable();
            if constexpr (isMapContainerKind(kind) && kind != ContainerKind::HashMap &&
                          kind != ContainerKind::HashMultimap)
            {
                // Empty mapped owners in logical reverse order before the STL
                // releases nodes or compacts its parallel arrays.
                for (auto position = cells.end(); position != cells.begin();)
                {
                    --position;
                    position->second.managed.clear();
                }
                cells.clear();
            }
            else if constexpr (isMapContainerKind(kind) || isSetContainerKind(kind))
            {
                cells.clear();
            }
            else
            {
                while (!cells.empty())
                {
                    cells.pop_back();
                }
            }
        });
    if (auto* matrix = std::get_if<VmMatrixStorage>(&data_))
    {
        matrix->integers.clear();
    }
    rows_ = 0;
    columns_ = 0;
}

void VmContainerStorage::resize(std::size_t rows, std::size_t columns, const VmValue& fill)
{
    auto& cells = std::get<VmContainerAlternative<ContainerKind::Matrix, VmCells>>(data_).cells;
    if (rows > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        columns > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        (columns != 0 &&
         rows > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(VmValue) / columns))
    {
        throw std::out_of_range("matrix shape is not representable");
    }
    if (rows == rows_ && columns == columns_)
    {
        return;
    }
    auto& matrix = std::get<VmMatrixStorage>(data_);
    if (cells.empty() && fill.initialized && fill.type == ValueType::I32 && fill.enumType == kInvalidIrEnumId &&
        fill.managed.empty())
    {
        const auto fillValue = static_cast<std::int32_t>(fill.scalar.signedInteger());
        const auto count = rows * columns;
        if (count != 0 && count == matrix.integers.size())
        {
            // Validate the structural change before touching the live buffer.
            invalidateMappedOwners();
            auto* const values = matrix.integers.data();
            if (columns > columns_)
            {
                // Widen from the last row so a destination cannot replace a pending source.
                for (std::size_t row = rows; row != 0;)
                {
                    --row;
                    auto* const destination = values + row * columns;
                    if (row != 0)
                    {
                        const auto* const source = values + row * columns_;
                        std::copy_backward(source, source + columns_, destination + columns_);
                    }
                    std::fill(destination + columns_, destination + columns, fillValue);
                }
            }
            else
            {
                // Narrow from the first row, then fill complete rows outside the overlap.
                for (std::size_t row = 1; row < rows_; ++row)
                {
                    const auto* const source = values + row * columns_;
                    std::copy_n(source, columns, values + row * columns);
                }
                std::fill(values + rows_ * columns, values + count, fillValue);
            }
            rows_ = rows;
            columns_ = columns;
            return;
        }

        decltype(matrix.integers) changed(count, fillValue, matrix.integers.get_allocator());
        const auto width = std::min(columns_, columns);
        for (std::size_t row = 0; width != 0 && row < std::min(rows_, rows); ++row)
        {
            std::copy_n(matrix.integers.data() + row * columns_, width, changed.data() + row * columns);
        }
        invalidateMappedOwners();
        matrix.integers.swap(changed);
        rows_ = rows;
        columns_ = columns;
        return;
    }
    materializeMatrix();
    VmCells replacement{runtime::ResourceAllocator<VmValue>(resource_)};
    replacement.reserve(rows * columns);
    // Prepare all fallible fill copies before transferring surviving cells.
    // Unique struct payloads retain their field storage instead of being copied
    // once more after a possible enclosing COW separation.
    for (std::size_t row = 0; columns != 0 && row < rows; ++row)
    {
        for (std::size_t column = 0; column < columns; ++column)
        {
            if (row < rows_ && column < columns_)
            {
                replacement.push_back(VmValue{.managed = VmManagedPayload(resource_)});
            }
            else
            {
                replacement.push_back(fill);
            }
        }
    }
    invalidateMappedOwners();
    static_assert(std::is_nothrow_move_constructible_v<VmValue>);
    const std::mdspan<VmValue, std::dextents<std::size_t, 2>> old(cells.data(), rows_, columns_);
    const std::mdspan<VmValue, std::dextents<std::size_t, 2>> changed(replacement.data(), rows, columns);
    const auto sharedRows = std::min(rows, rows_);
    const auto sharedColumns = std::min(columns, columns_);
    for (std::size_t row = 0; sharedColumns != 0 && row < sharedRows; ++row)
    {
        for (std::size_t column = 0; column < sharedColumns; ++column)
        {
            // The destination is an empty placeholder in a distinct buffer.
            // Replace its lifetime directly; generic assignment must also handle
            // live destinations and a source nested inside the destination.
            auto* destination = std::addressof(changed[row, column]);
            std::destroy_at(destination);
            std::construct_at(destination, std::move(old[row, column]));
        }
    }
    cells.swap(replacement);
    rows_ = rows;
    columns_ = columns;
    // Surviving coordinates were moved above; only removed owners remain.
    while (!replacement.empty())
    {
        replacement.pop_back();
    }
}

std::shared_ptr<VmContainerStorage>
VmContainerStorage::resizedCopy(std::size_t rows, std::size_t columns, const VmValue& fill) const
{
    const auto& cells = std::get<VmContainerAlternative<ContainerKind::Matrix, VmCells>>(data_).cells;
    if (rows > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        columns > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        (columns != 0 &&
         rows > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(VmValue) / columns))
    {
        throw std::out_of_range("matrix shape is not representable");
    }
    // Complete the owner first so its destructor drains partial preparation in
    // reverse row-major order if a later owned-field copy fails.
    auto replacement = std::allocate_shared<VmContainerStorage>(
        std::pmr::polymorphic_allocator<VmContainerStorage>(resource_), ContainerKind::Matrix, resource_);
    if (cells.empty())
    {
        auto& output = replacement->as<VmMatrixStorage>();
        if (fill.initialized && fill.type == ValueType::I32 && fill.enumType == kInvalidIrEnumId &&
            fill.managed.empty())
        {
            output.integers.assign(rows * columns, static_cast<std::int32_t>(fill.scalar.signedInteger()));
            const auto& old = as<VmMatrixStorage>().integers;
            const auto width = std::min(columns_, columns);
            for (std::size_t row = 0; width != 0 && row < std::min(rows_, rows); ++row)
            {
                std::copy_n(old.data() + row * columns_, width, output.integers.data() + row * columns);
            }
        }
        else
        {
            output.cells.reserve(rows * columns);
            VmValue scratch{.managed = VmManagedPayload(resource_)};
            for (std::size_t row = 0; columns && row < rows; ++row)
            {
                for (std::size_t column = 0; column < columns; ++column)
                {
                    output.cells.push_back(
                        row < rows_ && column < columns_ ? *readMatrix(row * columns_ + column, scratch) : fill);
                }
            }
        }
    }
    else
    {
        auto& changed = std::get<VmContainerAlternative<ContainerKind::Matrix, VmCells>>(replacement->data_).cells;
        changed.reserve(rows * columns);
        const std::mdspan<const VmValue, std::dextents<std::size_t, 2>> old(cells.data(), rows_, columns_);
        for (std::size_t row = 0; columns != 0 && row < rows; ++row)
        {
            for (std::size_t column = 0; column < columns; ++column)
            {
                changed.push_back(row < rows_ && column < columns_ ? old[row, column] : fill);
            }
        }
    }
    replacement->rows_ = rows;
    replacement->columns_ = columns;
    replacement->generation_ = generation_;
    replacement->mappedIdentity_ = mappedIdentity_;
    if (rows != rows_ || columns != columns_)
    {
        replacement->invalidateMappedOwners();
    }
    return replacement;
}

const VmValue* VmContainerStorage::find(const VmValue& key) const
{
    return findStoredValue<false>(*this, key);
}

const VmValue* VmContainerStorage::findFirst(const VmValue& key) const
{
    return findStoredValue<true>(*this, key);
}

VmValue* VmContainerStorage::findMapped(const VmValue& key)
{
    return visit(
        [&key](auto& alternative) -> VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMapContainerKind(kind))
            {
                const auto position = findKey<false>(alternative, key);
                return position == alternative.cells.end() ? nullptr : &position->second;
            }
            else
            {
                return nullptr;
            }
        });
}

std::size_t VmContainerStorage::count(const VmValue& key) const
{
    return visit(
        [&key](const auto& alternative) -> std::size_t
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMapContainerKind(kind) || isSetContainerKind(kind))
            {
                return alternative.cells.count(key);
            }
            else
            {
                throw std::logic_error("container has no key lookup");
            }
        });
}

bool VmContainerStorage::insert(const VmValue& key, const VmValue* value, bool replace)
{
    if (isMapContainerKind(kind()))
    {
        invalidateMappedOwners();
    }
    return visit(
        [&](auto& alternative) -> bool
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            auto& cells = alternative.cells;
            if constexpr (isMapContainerKind(kind))
            {
                if (!value)
                {
                    throw std::logic_error("map insertion has no mapped value");
                }
                if constexpr (kind == ContainerKind::FlatMap || kind == ContainerKind::FlatMultimap)
                {
                    return insertFlatMap(cells, key, *value, replace);
                }
                else if constexpr (!isMultiContainerKind(kind))
                {
                    const auto found = cells.find(key);
                    if (found != cells.end())
                    {
                        if (replace)
                        {
                            VmValue prepared(*value);
                            found->second = std::move(prepared);
                        }
                        return false;
                    }
                    cells.emplace(key, *value);
                    return true;
                }
                else
                {
                    if constexpr (kind == ContainerKind::TreeMultimap)
                    {
                        cells.emplace_hint(cells.upper_bound(key), key, *value);
                    }
                    else
                    {
                        cells.emplace(key, *value);
                    }
                    return true;
                }
            }
            else if constexpr (isSetContainerKind(kind))
            {
                if (value)
                {
                    throw std::logic_error("set insertion has a mapped value");
                }
                if constexpr (kind == ContainerKind::FlatSet || kind == ContainerKind::FlatMultiset)
                {
                    return insertFlatSet(cells, key);
                }
                else if constexpr (isMultiContainerKind(kind))
                {
                    if constexpr (kind == ContainerKind::TreeMultiset)
                    {
                        cells.emplace_hint(cells.upper_bound(key), key);
                    }
                    else
                    {
                        cells.emplace(key);
                    }
                    return true;
                }
                else
                {
                    return cells.emplace(key).second;
                }
            }
            else
            {
                throw std::logic_error("container has no associative insertion");
            }
        });
}

VmValue* VmContainerStorage::appendSnapshot(const VmValue& key, const VmValue& value)
{
    return visit(
        [&](auto& alternative) -> VmValue*
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            auto& cells = alternative.cells;
            if constexpr (kind == ContainerKind::TreeMap || kind == ContainerKind::TreeMultimap)
            {
                // Source tree traversal is sorted, with equivalent multimap keys
                // in their original FIFO order. The hint makes this linear overall.
                const auto position = cells.emplace_hint(cells.end(), key, value);
                return &position->second;
            }
            else if constexpr (kind == ContainerKind::HashMap)
            {
                const auto [position, inserted] = cells.emplace(key, value);
                if (!inserted)
                {
                    throw std::logic_error("duplicate unique map snapshot key");
                }
                return &position->second;
            }
            else if constexpr (kind == ContainerKind::HashMultimap)
            {
                return &cells.emplace(key, value)->second;
            }
            else
            {
                throw std::logic_error("snapshot append requires a node map");
            }
        });
}

std::size_t VmContainerStorage::remove(const VmValue& key, bool all)
{
    if (isMapContainerKind(kind()))
    {
        invalidateMappedOwners();
    }
    return visit(
        [&](auto& alternative) -> std::size_t
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMapContainerKind(kind) || isSetContainerKind(kind))
            {
                auto& cells = alternative.cells;
                if (all)
                {
                    if constexpr (isMapContainerKind(kind) && kind != ContainerKind::HashMap &&
                                  kind != ContainerKind::HashMultimap)
                    {
                        const auto range = cells.equal_range(key);
                        std::size_t removed = 0;
                        for (auto position = range.second; position != range.first; ++removed)
                        {
                            --position;
                            position->second.managed.clear();
                        }
                        // One range erase preserves flat-map linear compaction.
                        cells.erase(range.first, range.second);
                        return removed;
                    }
                    else
                    {
                        return cells.erase(key);
                    }
                }
                const auto range = cells.equal_range(key);
                if (range.first == range.second)
                {
                    return 0;
                }
                cells.erase(range.first);
                return 1;
            }
            else
            {
                throw std::logic_error("container has no key removal");
            }
        });
}

std::optional<VmValue> VmContainerStorage::takeMapped(const VmValue& key)
{
    return visit(
        [&](auto& alternative) -> std::optional<VmValue>
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMapContainerKind(kind))
            {
                auto& cells = alternative.cells;
                const auto position = findKey<true>(alternative, key);
                if (position == cells.end())
                {
                    return std::nullopt;
                }
                invalidateMappedOwners();
                VmValue result = std::move(position->second);
                cells.erase(position);
                return result;
            }
            else
            {
                throw std::logic_error("container has no mapped-value extraction");
            }
        });
}

void VmContainerStorage::appendMatches(const VmValue& key, VmCells& destination) const
{
    visit(
        [&](const auto& alternative)
        {
            constexpr auto kind = std::remove_cvref_t<decltype(alternative)>::kind;
            if constexpr (isMultiContainerKind(kind))
            {
                const auto range = alternative.cells.equal_range(key);
                for (auto iterator = range.first; iterator != range.second; ++iterator)
                {
                    if constexpr (isMapContainerKind(kind))
                    {
                        destination.push_back(iterator->second);
                    }
                    else
                    {
                        destination.push_back(*iterator);
                    }
                }
            }
            else
            {
                throw std::logic_error("container has no duplicate-value operation");
            }
        });
}

const VmCells& VmContainerStorage::flatKeys() const
{
    return std::get<VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>>(data_).cells.keys();
}

const VmCells& VmContainerStorage::flatMapped() const
{
    return std::get<VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>>(data_).cells.values();
}

std::optional<std::size_t> VmContainerStorage::flatIndex(const VmValue& key) const
{
    const auto& map = std::get<VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>>(data_).cells;
    const auto found = map.find(key);
    if (found == map.end())
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(found - map.begin());
}

std::optional<std::size_t> VmContainerStorage::flatStringIndex(std::string_view key) const
{
    const auto& keys = flatKeys();
    const auto found = std::lower_bound(keys.begin(),
                                        keys.end(),
                                        key,
                                        [](const VmValue& cell, std::string_view text)
                                        {
                                            if (!cell.stringValue())
                                            {
                                                throw std::logic_error("invalid format binding key");
                                            }
                                            return std::string_view(*cell.stringValue()) < text;
                                        });
    if (found == keys.end() || std::string_view(*found->stringValue()) != key)
    {
        return std::nullopt;
    }
    return static_cast<std::size_t>(found - keys.begin());
}

void VmContainerStorage::reserveFlat(std::size_t count)
{
    auto& map = std::get<VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>>(data_).cells;
    auto extracted = std::move(map).extract();
    try
    {
        extracted.keys.reserve(count);
        extracted.values.reserve(count);
    }
    catch (...)
    {
        map.replace(std::move(extracted.keys), std::move(extracted.values));
        throw;
    }
    map.replace(std::move(extracted.keys), std::move(extracted.values));
}

void VmContainerStorage::replaceFlat(VmCells keys, VmCells values)
{
    if (keys.size() != values.size() || keys.get_allocator().resource() != resource_ ||
        values.get_allocator().resource() != resource_)
    {
        throw std::logic_error("invalid flat-map publication");
    }
    for (std::size_t index = 1; index < keys.size(); ++index)
    {
        if (!VmKeyLess{}(keys[index - 1], keys[index]))
        {
            throw std::logic_error("flat-map publication is not sorted and unique");
        }
    }
    auto& map = std::get<VmContainerAlternative<ContainerKind::FlatMap, VmFlatMap>>(data_).cells;
    invalidateMappedOwners();
    map.replace(std::move(keys), std::move(values));
}

void VmContainerStorage::replaceMatrix(VmCells values, std::size_t rows, std::size_t columns)
{
    if (values.get_allocator().resource() != resource_ ||
        rows > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        columns > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) ||
        (columns != 0 && rows > values.max_size() / columns) || values.size() != rows * columns)
    {
        throw std::logic_error("invalid matrix publication");
    }
    auto& cells = std::get<VmContainerAlternative<ContainerKind::Matrix, VmCells>>(data_).cells;
    std::get<VmMatrixStorage>(data_).integers.clear();
    cells = std::move(values);
    rows_ = rows;
    columns_ = columns;
}

void VmContainerStorage::pin() noexcept
{
    pins_.fetch_add(1, std::memory_order_relaxed);
}

void VmContainerStorage::unpin() noexcept
{
    pins_.fetch_sub(1, std::memory_order_relaxed);
}

std::size_t VmContainerStorage::pins() const noexcept
{
    return pins_.load(std::memory_order_relaxed);
}

std::uint64_t VmContainerStorage::generation() const noexcept
{
    return generation_;
}

const std::shared_ptr<const std::byte>& VmContainerStorage::mappedIdentity()
{
    if (!mappedIdentity_)
    {
        mappedIdentity_ =
            std::allocate_shared<const std::byte>(std::pmr::polymorphic_allocator<std::byte>(resource_), std::byte{0});
    }
    return mappedIdentity_;
}

const std::shared_ptr<const std::byte>& VmContainerStorage::existingMappedIdentity() const noexcept
{
    return mappedIdentity_;
}

bool VmContainerStorage::matchesMappedOwner(const std::weak_ptr<const std::byte>& identity,
                                            std::uint64_t generation) const noexcept
{
    const auto retained = identity.lock();
    return retained && retained == mappedIdentity_ && generation == generation_;
}

void VmContainerStorage::invalidateMappedOwners()
{
    if (generation_ == std::numeric_limits<std::uint64_t>::max())
    {
        throw std::length_error("container structural generation exhausted");
    }
    ++generation_;
}
} // namespace litrity::detail
