// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fixed_vector.hpp
/// @brief Bounded, inline-storage vector with zero dynamic allocation.

#pragma once

#include "atlas/core/error.hpp"

#include <cstddef>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

namespace atlas::core
{

template <typename T, std::size_t Capacity>
class fixed_vector
{
public:
    static_assert(Capacity > 0U, "fixed_vector Capacity must be > 0");

    fixed_vector() noexcept = default;
    fixed_vector(const fixed_vector&) = delete;
    fixed_vector& operator=(const fixed_vector&) = delete;
    fixed_vector(fixed_vector&&) = delete;
    fixed_vector& operator=(fixed_vector&&) = delete;

    ~fixed_vector() noexcept
    {
        clear();
    }

    template <typename... Args>
    [[nodiscard]] error emplace_back(Args&&... args) noexcept(
        std::is_nothrow_constructible_v<T, Args...>)
    {
        if (m_size >= Capacity)
        {
            return error::pool_exhausted;
        }
        ::new (slot_ptr(m_size)) T(std::forward<Args>(args)...);
        ++m_size;
        return error::ok;
    }

    [[nodiscard]] error push_back(const T& val) noexcept(std::is_nothrow_copy_constructible_v<T>)
    {
        return emplace_back(val);
    }

    [[nodiscard]] error push_back(T&& val) noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        return emplace_back(std::move(val));
    }

    void pop_back() noexcept
    {
        if (m_size > 0U)
        {
            --m_size;
            elem(m_size)->~T();
        }
    }

    void erase_swap(std::size_t idx) noexcept
    {
        if (idx >= m_size)
        {
            return;
        }
        if (idx + 1U < m_size)
        {
            *elem(idx) = std::move(*elem(m_size - 1U));
        }
        pop_back();
    }

    void clear() noexcept
    {
        while (m_size > 0U)
        {
            pop_back();
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_size;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept
    {
        return Capacity;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_size == 0U;
    }

    [[nodiscard]] bool full() const noexcept
    {
        return m_size >= Capacity;
    }

    [[nodiscard]] T& operator[](std::size_t idx) noexcept
    {
        return *elem(idx);
    }

    [[nodiscard]] const T& operator[](std::size_t idx) const noexcept
    {
        return *elem(idx);
    }

    [[nodiscard]] T* begin() noexcept
    {
        return elem(0U);
    }

    [[nodiscard]] T* end() noexcept
    {
        return elem(m_size);
    }

    [[nodiscard]] const T* begin() const noexcept
    {
        return elem(0U);
    }

    [[nodiscard]] const T* end() const noexcept
    {
        return elem(m_size);
    }

    [[nodiscard]] std::span<T> span() noexcept
    {
        return std::span<T>(begin(), m_size);
    }

    [[nodiscard]] std::span<const T> span() const noexcept
    {
        return std::span<const T>(begin(), m_size);
    }

private:
    void* slot_ptr(std::size_t idx) noexcept
    {
        return m_storage + (idx * sizeof(T));
    }

    [[nodiscard]] T* elem(std::size_t idx) noexcept
    {
        return std::launder(reinterpret_cast<T*>(m_storage + (idx * sizeof(T))));
    }

    [[nodiscard]] const T* elem(std::size_t idx) const noexcept
    {
        return std::launder(reinterpret_cast<const T*>(m_storage + (idx * sizeof(T))));
    }

    alignas(T) unsigned char m_storage[Capacity * sizeof(T)]{};
    std::size_t m_size{0U};
};

} // namespace atlas::core
