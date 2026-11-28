// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// In-flight write + reset recovery marker (Phase 33).
// Marker lives in the last crash-dump reserved sector. No heap.

#include <cstdint>

namespace fs
{
static constexpr std::uint32_t k_power_cut_magic = 0x50435554u;
static constexpr std::uint32_t k_power_cut_marker_offset = 31;
static constexpr char k_power_cut_path[] = "/pcut.bin";
static constexpr std::uint8_t k_power_cut_pattern = 0x5Au;

enum class power_cut_state : std::uint32_t
{
    idle = 0,
    armed = 1,
    in_flight = 2,
    evaluated = 3,
};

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

void power_cut_bind(std::uint32_t marker_block);
std::uint32_t power_cut_marker_block();

[[nodiscard]] std::int32_t power_cut_write_marker(const power_cut_marker& marker);
[[nodiscard]] std::int32_t power_cut_read_marker(power_cut_marker& marker);

[[nodiscard]] std::int32_t power_cut_arm(std::uint32_t nbytes, std::uint8_t pattern,
                                       std::uint32_t bytes_before_reset);
bool power_cut_is_armed();
void power_cut_note_written(std::uint32_t bytes);
bool power_cut_should_reset();
void power_cut_set_reset_fn(void (*fn)());
void power_cut_reset_if_needed();

// After reboot: true if a marker is InFlight and should be scored.
bool power_cut_needs_evaluation();
// fileConsistent: missing/empty or a clean 0x5A prefix of any length.
[[nodiscard]] std::int32_t power_cut_evaluate(bool volume_mounted, bool file_consistent, bool* pass);
[[nodiscard]] bool power_cut_file_is_consistent(const std::uint8_t* buf, std::uint32_t len,
                                            std::uint8_t pattern);

} // namespace fs
