// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fixed_string.hpp
/// @brief Bounded, null-terminated, allocation-free string container.

#pragma once

#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace atlas::core
{

/// Fixed-capacity null-terminated string storing up to MaxLen characters (plus '\0').
template <std::size_t MaxLen>
class fixed_string
{
public:
    static_assert(MaxLen > 0U, "fixed_string MaxLen must be > 0");

    constexpr fixed_string() noexcept = default;

    [[nodiscard]] error assign(std::string_view sv) noexcept
    {
        if (sv.size() > MaxLen)
        {
            return error::name_too_long;
        }
        if (!sv.empty())
        {
            std::memcpy(m_buf.data(), sv.data(), sv.size());
        }
        m_len = sv.size();
        m_buf[m_len] = '\0';
        return error::ok;
    }

    [[nodiscard]] error append(std::string_view sv) noexcept
    {
        if (sv.size() > MaxLen - m_len)
        {
            return error::name_too_long;
        }
        if (!sv.empty())
        {
            std::memcpy(m_buf.data() + m_len, sv.data(), sv.size());
            m_len += sv.size();
            m_buf[m_len] = '\0';
        }
        return error::ok;
    }

    [[nodiscard]] error push_back(char ch) noexcept
    {
        if (m_len >= MaxLen)
        {
            return error::name_too_long;
        }
        m_buf[m_len++] = ch;
        m_buf[m_len] = '\0';
        return error::ok;
    }

    void clear() noexcept
    {
        m_len = 0U;
        m_buf[0] = '\0';
    }

    void resize_shrink(std::size_t new_len) noexcept
    {
        if (new_len < m_len)
        {
            m_len = new_len;
            m_buf[m_len] = '\0';
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_len;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept
    {
        return MaxLen;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_len == 0U;
    }

    [[nodiscard]] const char* c_str() const noexcept
    {
        return m_buf.data();
    }

    [[nodiscard]] const char* data() const noexcept
    {
        return m_buf.data();
    }

    [[nodiscard]] std::string_view view() const noexcept
    {
        return std::string_view(m_buf.data(), m_len);
    }

    [[nodiscard]] operator std::string_view() const noexcept
    {
        return view();
    }

    [[nodiscard]] char operator[](std::size_t idx) const noexcept
    {
        return m_buf[idx];
    }

    [[nodiscard]] bool operator==(std::string_view rhs) const noexcept
    {
        return view() == rhs;
    }

    [[nodiscard]] bool operator==(const fixed_string& rhs) const noexcept
    {
        return view() == rhs.view();
    }

private:
    std::array<char, MaxLen + 1U> m_buf{};
    std::size_t m_len{0U};
};

} // namespace atlas::core
