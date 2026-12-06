// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file result.hpp
/// @brief Zero-allocation, exception-free expected result type.

#pragma once

#include "atlas/core/error.hpp"

#include <new>
#include <type_traits>
#include <utility>

namespace atlas::core
{

/// Discriminated value-or-error return type with zero dynamic allocation.
template <typename T>
class [[nodiscard]] result
{
public:
    // ── construction ─────────────────────────────────────────────

    result(const T& val) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
        : m_error(error::ok)
        , m_has_value(true)
    {
        ::new (static_cast<void*>(m_storage)) T(val);
    }

    result(T&& val) noexcept(std::is_nothrow_move_constructible_v<T>)
        requires std::is_move_constructible_v<T>
        : m_error(error::ok)
        , m_has_value(true)
    {
        ::new (static_cast<void*>(m_storage)) T(std::move(val));
    }

    result(error err) noexcept
        : m_error(err == error::ok ? error::internal_error : err)
        , m_has_value(false)
    {
    }

    result(const result& other) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
        : m_error(other.m_error)
        , m_has_value(other.m_has_value)
    {
        if (m_has_value)
        {
            ::new (static_cast<void*>(m_storage)) T(*other.ptr());
        }
    }

    result(result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
        requires std::is_move_constructible_v<T>
        : m_error(other.m_error)
        , m_has_value(other.m_has_value)
    {
        if (m_has_value)
        {
            ::new (static_cast<void*>(m_storage)) T(std::move(*other.ptr()));
        }
    }

    result& operator=(const result& other) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
    {
        if (this != &other)
        {
            destroy();
            m_error = other.m_error;
            m_has_value = other.m_has_value;
            if (m_has_value)
            {
                ::new (static_cast<void*>(m_storage)) T(*other.ptr());
            }
        }
        return *this;
    }

    result& operator=(result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
        requires std::is_move_constructible_v<T>
    {
        if (this != &other)
        {
            destroy();
            m_error = other.m_error;
            m_has_value = other.m_has_value;
            if (m_has_value)
            {
                ::new (static_cast<void*>(m_storage)) T(std::move(*other.ptr()));
            }
        }
        return *this;
    }

    ~result() noexcept
    {
        destroy();
    }

    // ── observers ────────────────────────────────────────────────

    [[nodiscard]] bool has_value() const noexcept
    {
        return m_has_value;
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return m_has_value;
    }

    [[nodiscard]] error err() const noexcept
    {
        return m_has_value ? error::ok : m_error;
    }

    [[nodiscard]] T& value() & noexcept
    {
        return *ptr();
    }

    [[nodiscard]] const T& value() const& noexcept
    {
        return *ptr();
    }

    [[nodiscard]] T&& value() && noexcept
    {
        return std::move(*ptr());
    }

    [[nodiscard]] T value_or(T fallback) const noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
    {
        return m_has_value ? *ptr() : std::move(fallback);
    }

private:
    [[nodiscard]] T* ptr() noexcept
    {
        return std::launder(reinterpret_cast<T*>(m_storage));
    }

    [[nodiscard]] const T* ptr() const noexcept
    {
        return std::launder(reinterpret_cast<const T*>(m_storage));
    }

    void destroy() noexcept
    {
        if (m_has_value)
        {
            ptr()->~T();
            m_has_value = false;
        }
    }

    alignas(T) unsigned char m_storage[sizeof(T)]{};
    error m_error{error::internal_error};
    bool m_has_value{false};
};

} // namespace atlas::core
