#pragma once

#include <concepts>
#include <initializer_list>
#include <iterator>
#include <memory_resource>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>

namespace litrity::cpp_runtime
{

template <typename Iterator>
concept ContainerInputIterator = requires {
    typename std::iterator_traits<Iterator>::iterator_category;
} && std::derived_from<typename std::iterator_traits<Iterator>::iterator_category, std::input_iterator_tag>;

// A standard vector sequence with fallible empty/move construction. Checked
// libraries may allocate iterator bookkeeping even when no elements are added.
// Keep those allocations outside vector's allocator-only and ordinary move
// constructors, whose noexcept declarations cannot report their failure.
template <typename T> class ContainerVector
{
    using Storage = std::pmr::vector<T>;

public:
    using value_type = typename Storage::value_type;
    using allocator_type = typename Storage::allocator_type;
    using size_type = typename Storage::size_type;
    using difference_type = typename Storage::difference_type;
    using reference = typename Storage::reference;
    using const_reference = typename Storage::const_reference;
    using pointer = typename Storage::pointer;
    using const_pointer = typename Storage::const_pointer;
    using iterator = typename Storage::iterator;
    using const_iterator = typename Storage::const_iterator;
    using reverse_iterator = typename Storage::reverse_iterator;
    using const_reverse_iterator = typename Storage::const_reverse_iterator;

    ContainerVector()
        : ContainerVector(allocator_type{})
    {
    }

    explicit ContainerVector(const allocator_type& allocator)
        : values_(emptyStorage(allocator))
    {
    }

    explicit ContainerVector(std::pmr::memory_resource* resource)
        : ContainerVector(allocator_type(resource))
    {
    }

    explicit ContainerVector(size_type count, const allocator_type& allocator = {})
        : values_(count, allocator)
    {
    }

    ContainerVector(size_type count, const T& value, const allocator_type& allocator = {})
        : values_(count, value, allocator)
    {
    }

    template <ContainerInputIterator Iterator>
    ContainerVector(Iterator first, Iterator last, const allocator_type& allocator = {})
        : values_(first, last, allocator)
    {
    }

    template <std::ranges::input_range Range>
        requires std::convertible_to<std::ranges::range_reference_t<Range>, T>
    ContainerVector(std::from_range_t tag, Range&& range, const allocator_type& allocator = {})
        : values_(tag, std::forward<Range>(range), allocator)
    {
    }

    ContainerVector(std::initializer_list<T> values, const allocator_type& allocator = {})
        : values_(values, allocator)
    {
    }

    ContainerVector(const ContainerVector& other)
        : values_(std::as_const(other.values_))
    {
    }

    ContainerVector(const ContainerVector& other, const allocator_type& allocator)
        : values_(std::as_const(other.values_), allocator)
    {
    }

    ContainerVector(ContainerVector&& other)
        : values_(std::move(other.values_), other.values_.get_allocator())
    {
    }

    ContainerVector(ContainerVector&& other, const allocator_type& allocator)
        : values_(std::move(other.values_), allocator)
    {
    }

    ContainerVector& operator=(const ContainerVector& other)
    {
        values_ = std::as_const(other.values_);
        return *this;
    }

    ContainerVector& operator=(ContainerVector&&) = default;

    ContainerVector& operator=(std::initializer_list<T> values)
    {
        values_ = values;
        return *this;
    }

    [[nodiscard]] allocator_type get_allocator() const noexcept
    {
        return std::as_const(values_).get_allocator();
    }

    [[nodiscard]] iterator begin() noexcept
    {
        return values_.begin();
    }

    [[nodiscard]] const_iterator begin() const noexcept
    {
        return std::as_const(values_).begin();
    }

    [[nodiscard]] const_iterator cbegin() const noexcept
    {
        return std::as_const(values_).cbegin();
    }

    [[nodiscard]] iterator end() noexcept
    {
        return values_.end();
    }

    [[nodiscard]] const_iterator end() const noexcept
    {
        return std::as_const(values_).end();
    }

    [[nodiscard]] const_iterator cend() const noexcept
    {
        return std::as_const(values_).cend();
    }

    [[nodiscard]] reverse_iterator rbegin() noexcept
    {
        return values_.rbegin();
    }

    [[nodiscard]] const_reverse_iterator rbegin() const noexcept
    {
        return std::as_const(values_).rbegin();
    }

    [[nodiscard]] const_reverse_iterator crbegin() const noexcept
    {
        return std::as_const(values_).crbegin();
    }

    [[nodiscard]] reverse_iterator rend() noexcept
    {
        return values_.rend();
    }

    [[nodiscard]] const_reverse_iterator rend() const noexcept
    {
        return std::as_const(values_).rend();
    }

    [[nodiscard]] const_reverse_iterator crend() const noexcept
    {
        return std::as_const(values_).crend();
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return std::as_const(values_).empty();
    }

    [[nodiscard]] size_type size() const noexcept
    {
        return std::as_const(values_).size();
    }

    [[nodiscard]] size_type max_size() const noexcept
    {
        return std::as_const(values_).max_size();
    }

    [[nodiscard]] size_type capacity() const noexcept
    {
        return std::as_const(values_).capacity();
    }

    [[nodiscard]] reference operator[](size_type index)
    {
        return values_[index];
    }

    [[nodiscard]] const_reference operator[](size_type index) const
    {
        return std::as_const(values_)[index];
    }

    [[nodiscard]] reference at(size_type index)
    {
        return values_.at(index);
    }

    [[nodiscard]] const_reference at(size_type index) const
    {
        return std::as_const(values_).at(index);
    }

    [[nodiscard]] reference front()
    {
        return values_.front();
    }

    [[nodiscard]] const_reference front() const
    {
        return std::as_const(values_).front();
    }

    [[nodiscard]] reference back()
    {
        return values_.back();
    }

    [[nodiscard]] const_reference back() const
    {
        return std::as_const(values_).back();
    }

    [[nodiscard]] T* data() noexcept
    {
        return values_.data();
    }

    [[nodiscard]] const T* data() const noexcept
    {
        return std::as_const(values_).data();
    }

    void reserve(size_type count)
    {
        values_.reserve(count);
    }

    void resize(size_type count)
    {
        values_.resize(count);
    }

    void resize(size_type count, const T& value)
    {
        values_.resize(count, value);
    }

    void clear() noexcept
    {
        values_.clear();
    }

    void push_back(const T& value)
    {
        values_.push_back(value);
    }

    void push_back(T&& value)
    {
        values_.push_back(std::move(value));
    }

    void pop_back()
    {
        values_.pop_back();
    }

    // Called only after the owning container admits an exclusive mutation.
    // The flat adaptor exposes its sequences as const; capacity changes preserve
    // its element counts, sorted keys and key/value pairing. Mutable storage
    // makes this independent of the adaptor's physical representation.
    void reserveCapacity(size_type count) const
    {
        values_.reserve(count);
    }

    template <typename... Arguments> reference emplace_back(Arguments&&... arguments)
    {
        return values_.emplace_back(std::forward<Arguments>(arguments)...);
    }

    template <typename... Arguments> iterator emplace(const_iterator position, Arguments&&... arguments)
    {
        return values_.emplace(position, std::forward<Arguments>(arguments)...);
    }

    iterator insert(const_iterator position, const T& value)
    {
        return values_.insert(position, value);
    }

    iterator insert(const_iterator position, T&& value)
    {
        return values_.insert(position, std::move(value));
    }

    iterator insert(const_iterator position, size_type count, const T& value)
    {
        return values_.insert(position, count, value);
    }

    template <ContainerInputIterator Iterator> iterator insert(const_iterator position, Iterator first, Iterator last)
    {
        return values_.insert(position, first, last);
    }

    iterator insert(const_iterator position, std::initializer_list<T> values)
    {
        return values_.insert(position, values);
    }

    template <std::ranges::input_range Range>
        requires std::convertible_to<std::ranges::range_reference_t<Range>, T>
    iterator insert_range(const_iterator position, Range&& range)
    {
        return values_.insert_range(position, std::forward<Range>(range));
    }

    template <std::ranges::input_range Range>
        requires std::convertible_to<std::ranges::range_reference_t<Range>, T>
    void append_range(Range&& range)
    {
        values_.append_range(std::forward<Range>(range));
    }

    iterator erase(const_iterator position)
    {
        return values_.erase(position);
    }

    iterator erase(const_iterator first, const_iterator last)
    {
        return values_.erase(first, last);
    }

    void assign(size_type count, const T& value)
    {
        values_.assign(count, value);
    }

    template <ContainerInputIterator Iterator> void assign(Iterator first, Iterator last)
    {
        values_.assign(first, last);
    }

    void assign(std::initializer_list<T> values)
    {
        values_.assign(values);
    }

    template <std::ranges::input_range Range>
        requires std::convertible_to<std::ranges::range_reference_t<Range>, T>
    void assign_range(Range&& range)
    {
        values_.assign_range(std::forward<Range>(range));
    }

    void swap(ContainerVector& other) noexcept(noexcept(values_.swap(other.values_)))
    {
        values_.swap(other.values_);
    }

    friend void swap(ContainerVector& first, ContainerVector& second) noexcept(noexcept(first.swap(second)))
    {
        first.swap(second);
    }

    friend bool operator==(const ContainerVector& first, const ContainerVector& second)
    {
        return std::as_const(first.values_) == std::as_const(second.values_);
    }

    friend auto operator<=>(const ContainerVector& first, const ContainerVector& second)
    {
        return std::as_const(first.values_) <=> std::as_const(second.values_);
    }

private:
    template <typename Key, typename Value> friend class LocalScalarMap;

    // flat_map exposes a const reference to its mapped sequence. The owning
    // local map fills only those existing cells, without changing keys or size.
    template <typename LogicalValue, typename Generator>
        requires std::is_integral_v<T> && std::is_integral_v<LogicalValue> &&
                 std::is_nothrow_invocable_r_v<LogicalValue, Generator&>
    void generateMapped(Generator& next) const noexcept
    {
        for (auto& value : values_)
        {
            const LogicalValue mapped = next();
            value = mapped;
        }
    }

    mutable Storage values_;

    [[nodiscard]] static Storage emptyStorage(const allocator_type& allocator)
    {
        if constexpr (std::is_default_constructible_v<T>)
        {
            return Storage(0, allocator);
        }
        else
        {
            // A zero-size range also supports non-default-constructible mapped
            // cells. Null/null pointer distance is zero; no element is accessed.
            const std::move_iterator<T*> empty;
            return Storage(empty, empty, allocator);
        }
    }
};

} // namespace litrity::cpp_runtime
