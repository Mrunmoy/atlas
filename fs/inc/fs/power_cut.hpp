// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file power_cut.hpp
/// @brief Simulated power loss during filesystem tests.

// In-flight write + reset recovery marker (Phase 33).
// Marker lives in the last crash-dump reserved sector. No heap.

#include <cstdint>

namespace elysium
{
namespace fs
{
/// @brief Power cut magic.
// ── types ────────────────────────────────────────────────────
static constexpr std::uint32_t k_power_cut_magic = 0x50435554u;
/// @brief Power cut marker offset.
static constexpr std::uint32_t k_power_cut_marker_offset = 31;
/// @brief Power cut path.
static constexpr char k_power_cut_path[] = "/pcut.bin";
/// @brief Power cut pattern.
static constexpr std::uint8_t k_power_cut_pattern = 0x5Au;

/// @brief Power-cut test phase.
enum class power_cut_state : std::uint32_t
{
    idle = 0,
    armed = 1,
    in_flight = 2,
    evaluated = 3,
};

/// @brief On-disk marker for a power-cut test.
struct power_cut_marker
{
    std::uint32_t magic = 0;
    std::uint32_t state = 0;
    std::uint32_t nbytes = 0;
    std::uint32_t pattern = 0;
    std::uint32_t bytes_before_reset = 0;
    std::uint32_t written = 0;
    std::uint32_t crc32 = 0;
};

/// @brief Bind power cut.
/// @param marker_block Marker block number.
// ── marker ───────────────────────────────────────────────────
void power_cut_bind(std::uint32_t marker_block);
/// @brief Return the block that stores the power-cut marker.
/// @return The block that stores the power-cut marker.
[[nodiscard]] std::uint32_t power_cut_marker_block();

/// @brief Write the power-cut marker.
/// @param marker Marker value.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t power_cut_write_marker(const power_cut_marker& marker);
/// @brief Read the power-cut marker.
/// @param marker Marker value.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t power_cut_read_marker(power_cut_marker& marker);

/// @brief Arm a simulated power cut.
/// @param nbytes Number of bytes.
/// @param pattern Byte pattern.
/// @param bytes_before_reset Bytes written before the reset.
/// @return k_ok on success, or a negative error code.
// ── arm ──────────────────────────────────────────────────────
[[nodiscard]] std::int32_t power_cut_arm(std::uint32_t nbytes, std::uint8_t pattern,
                                         std::uint32_t bytes_before_reset);
/// @brief Report whether a power cut is armed.
/// @return True when it is armed.
[[nodiscard]] bool power_cut_is_armed();
/// @brief Count one write toward the armed power cut.
/// @param bytes Number of bytes.
void power_cut_note_written(std::uint32_t bytes);
/// @brief Reset power cut should.
/// @return True when the test should reset.
[[nodiscard]] bool power_cut_should_reset();
/// @brief Install the function that resets the machine.
/// @param fn Callback.
void power_cut_set_reset_fn(void (*fn)());
/// @brief Reset if the armed write count has been reached.
void power_cut_reset_if_needed();

/// @brief After reboot: true if a marker is in_flight and should be scored.
// ── evaluate ─────────────────────────────────────────────────
[[nodiscard]] bool power_cut_needs_evaluation();
/// @brief file_consistent: missing/empty or a clean 0x5A prefix of any length.
/// @param volume_mounted True when the volume is mounted.
/// @param file_consistent True when the file is consistent.
/// @param pass True when the check passed.
/// @return k_ok on success, or a negative error code.
[[nodiscard]] std::int32_t power_cut_evaluate(bool volume_mounted, bool file_consistent,
                                              bool* pass);
/// @brief Report whether the file survived the power cut.
/// @param buf Byte buffer.
/// @param len Number of bytes.
/// @param pattern Byte pattern.
/// @return True when it is consistent.
[[nodiscard]] bool power_cut_file_is_consistent(const std::uint8_t* buf, std::uint32_t len,
                                                std::uint8_t pattern);

} // namespace fs
} // namespace elysium
