// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file ring_buffer.hpp
/// @brief Fixed-capacity power-of-two FIFO ring buffer with zero dynamic allocation.

#pragma once

#include "atlas/core/error.hpp"

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace atlas::core
{

template <typename T, std::size_t Capacity>
class ring_buffer
{
public:
    static_assert(Capacity > 0U && ((Capacity & (Capacity - 1U)) == 0U),
                  "ring_buffer Capacity must be a power of two");

    ring_buffer() noexcept = default;
    ring_buffer(const ring_buffer&) = delete;
    ring_buffer& operator=(const ring_buffer&) = delete;

    ~ring_buffer() noexcept
    {
        clear();
    }

    template <typename... Args>
    [[nodiscard]] error emplace(Args&&... args) noexcept(
        std::is_nothrow_constructible_v<T, Args...>)
    {
        if (m_count >= Capacity)
        {
            return error::queue_full;
        }
        ::new (slot_ptr(m_tail)) T(std::forward<Args>(args)...);
        m_tail = (m_tail + 1U) & k_mask;
        ++m_count;
        return error::ok;
    }

    [[nodiscard]] error push(const T& val) noexcept(std::is_nothrow_copy_constructible_v<T>)
    {
        return emplace(val);
    }

    [[nodiscard]] error push(T&& val) noexcept(std::is_nothrow_move_constructible_v<T>)
    {
        return emplace(std::move(val));
    }

    [[nodiscard]] bool pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>)
    {
        if (m_count == 0U)
        {
            return false;
        }
        T* front = elem(m_head);
        out = std::move(*front);
        front->~T();
        m_head = (m_head + 1U) & k_mask;
        --m_count;
        return true;
    }

    void clear() noexcept
    {
        while (m_count > 0U)
        {
            elem(m_head)->~T();
            m_head = (m_head + 1U) & k_mask;
            --m_count;
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_count;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept
    {
        return Capacity;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_count == 0U;
    }

    [[nodiscard]] bool full() const noexcept
    {
        return m_count >= Capacity;
    }

private:
    static constexpr std::size_t k_mask = Capacity - 1U;

    void* slot_ptr(std::size_t idx) noexcept
    {
        return m_storage + (idx * sizeof(T));
    }

    [[nodiscard]] T* elem(std::size_t idx) noexcept
    {
        return std::launder(reinterpret_cast<T*>(m_storage + (idx * sizeof(T))));
    }

    alignas(T) unsigned char m_storage[Capacity * sizeof(T)]{};
    std::size_t m_head{0U};
    std::size_t m_tail{0U};
    std::size_t m_count{0U};
};

} // namespace atlas::core
