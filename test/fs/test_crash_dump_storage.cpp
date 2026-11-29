// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/crash_dump_storage.hpp"
#include "hal/sdio.hpp"

#include <gtest/gtest.h>

#include <cstring>

namespace elysium
{
namespace test
{
void set_mock_sdio_write_error_at(std::int32_t block);
}
} // namespace elysium

// ── fixture ──────────────────────────────────────────────────
class crash_dump_storage_test : public ::testing::Test
{
protected:
    static constexpr std::uint32_t k_start_block = 100;

    void SetUp() override
    {
        // Reset mock disk
        ASSERT_EQ(::elysium::hal::sdio_init(), ::elysium::hal::sdio_error::ok);

        ::elysium::fs::crash_dump_storage_init(k_start_block);
    }

    ::elysium::fs::crash_dump_entry make_entry(std::uint32_t tick, std::uint32_t thread_id,
                                               const char* thread_name, const char* fault_type)
    {
        ::elysium::fs::crash_dump_entry entry;
        std::memset(&entry, 0, sizeof(entry));
        entry.tick = tick;
        entry.thread_id = thread_id;
        std::strncpy(entry.thread_name, thread_name, sizeof(entry.thread_name) - 1);
        std::strncpy(entry.fault_type, fault_type, sizeof(entry.fault_type) - 1);
        entry.pc = 0x08001000 + tick;
        entry.lr = 0x08002000 + tick;
        entry.sp = 0x20010000;
        return entry;
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(crash_dump_storage_test, initial_count_is_zero)
{
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 0u);
}

TEST_F(crash_dump_storage_test, init_rejects_start_block_that_would_overflow_range)
{
    ::elysium::fs::crash_dump_storage_init(0xFFFFFFFFu - ::elysium::fs::k_crash_dump_sectors + 1u);

    ::elysium::fs::crash_dump_entry entry = make_entry(1000, 2, "thread-a", "HardFault");
    EXPECT_NE(::elysium::fs::crash_dump_write(&entry), 0);
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 0u);
}

TEST_F(crash_dump_storage_test, write_one_dump)
{
    ::elysium::fs::crash_dump_entry entry = make_entry(1000, 2, "thread-a", "HardFault");

    EXPECT_EQ(::elysium::fs::crash_dump_write(&entry), 0);
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 1u);
}

TEST_F(crash_dump_storage_test, write_and_read_back)
{
    ::elysium::fs::crash_dump_entry entry = make_entry(5000, 3, "app", "BusFault");

    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);

    ::elysium::fs::crash_dump_entry read_back;
    ASSERT_EQ(::elysium::fs::crash_dump_read(0, &read_back), 0);

    EXPECT_EQ(read_back.tick, 5000u);
    EXPECT_EQ(read_back.thread_id, 3u);
    EXPECT_STREQ(read_back.thread_name, "app");
    EXPECT_STREQ(read_back.fault_type, "BusFault");
    EXPECT_EQ(read_back.pc, 0x08001000u + 5000u);
}

TEST_F(crash_dump_storage_test, write_multiple_dumps)
{
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        ::elysium::fs::crash_dump_entry entry = make_entry(i * 100, i + 1, "thr", "Fault");
        ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);
    }

    EXPECT_EQ(::elysium::fs::crash_dump_count(), 5u);

    // Read them back in order
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        ::elysium::fs::crash_dump_entry read_back;
        ASSERT_EQ(::elysium::fs::crash_dump_read(i, &read_back), 0);
        EXPECT_EQ(read_back.tick, i * 100);
    }
}

TEST_F(crash_dump_storage_test, ring_buffer_wraps)
{
    // Fill all 31 slots
    for (std::uint32_t i = 0; i < ::elysium::fs::k_crash_dump_max_entries; ++i)
    {
        ::elysium::fs::crash_dump_entry entry = make_entry(i, 1, "thr", "HF");
        ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);
    }

    EXPECT_EQ(::elysium::fs::crash_dump_count(), ::elysium::fs::k_crash_dump_max_entries);

    // Write one more (should overwrite oldest)
    ::elysium::fs::crash_dump_entry extra = make_entry(9999, 1, "thr", "HF");
    ASSERT_EQ(::elysium::fs::crash_dump_write(&extra), 0);

    // Count stays at max
    EXPECT_EQ(::elysium::fs::crash_dump_count(), ::elysium::fs::k_crash_dump_max_entries);

    // Oldest should now be tick=1 (the original index 0 was overwritten)
    ::elysium::fs::crash_dump_entry oldest;
    ASSERT_EQ(::elysium::fs::crash_dump_read(0, &oldest), 0);
    EXPECT_EQ(oldest.tick, 1u);

    // Newest should be tick=9999
    ::elysium::fs::crash_dump_entry newest;
    ASSERT_EQ(::elysium::fs::crash_dump_read(::elysium::fs::k_crash_dump_max_entries - 1, &newest),
              0);
    EXPECT_EQ(newest.tick, 9999u);
}

TEST_F(crash_dump_storage_test, read_invalid_index_fails)
{
    ::elysium::fs::crash_dump_entry entry;
    EXPECT_NE(::elysium::fs::crash_dump_read(0, &entry), 0); // No entries yet
    EXPECT_NE(::elysium::fs::crash_dump_read(99, &entry), 0);
}

TEST_F(crash_dump_storage_test, clear_dumps)
{
    ::elysium::fs::crash_dump_entry entry = make_entry(100, 1, "thr", "HF");
    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);
    ASSERT_EQ(::elysium::fs::crash_dump_count(), 1u);

    EXPECT_EQ(::elysium::fs::crash_dump_clear(), 0);
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 0u);
}

TEST_F(crash_dump_storage_test, persists_across_reinit)
{
    ::elysium::fs::crash_dump_entry entry = make_entry(4242, 5, "svc", "MemManage");
    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);

    // Re-init (simulates reboot)
    ::elysium::fs::crash_dump_storage_init(k_start_block);

    EXPECT_EQ(::elysium::fs::crash_dump_count(), 1u);

    ::elysium::fs::crash_dump_entry read_back;
    ASSERT_EQ(::elysium::fs::crash_dump_read(0, &read_back), 0);
    EXPECT_EQ(read_back.tick, 4242u);
    EXPECT_STREQ(read_back.fault_type, "MemManage");
}

TEST_F(crash_dump_storage_test, header_write_failure_does_not_advance_in_memory_count)
{
    ::elysium::fs::crash_dump_entry entry = make_entry(111, 1, "svc", "HardFault");
    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);
    ASSERT_EQ(::elysium::fs::crash_dump_count(), 1u);

    ::elysium::test::set_mock_sdio_write_error_at(static_cast<std::int32_t>(k_start_block));

    ::elysium::fs::crash_dump_entry second = make_entry(222, 2, "svc", "BusFault");
    EXPECT_NE(::elysium::fs::crash_dump_write(&second), 0);
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 1u);

    ::elysium::test::set_mock_sdio_write_error_at(-1);
}

TEST_F(crash_dump_storage_test, corrupt_header_resets)
{
    // Write some dumps
    ::elysium::fs::crash_dump_entry entry = make_entry(100, 1, "thr", "HF");
    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);

    // Corrupt the header sector by zeroing it
    std::uint8_t zero_buf[512];
    std::memset(zero_buf, 0, 512);
    ASSERT_EQ(::elysium::hal::sdio_write_block(k_start_block, zero_buf),
              ::elysium::hal::sdio_error::ok);

    // Re-init should detect corruption and reset
    ::elysium::fs::crash_dump_storage_init(k_start_block);
    EXPECT_EQ(::elysium::fs::crash_dump_count(), 0u);
}

TEST_F(crash_dump_storage_test, null_entry_fails)
{
    EXPECT_NE(::elysium::fs::crash_dump_write(nullptr), 0);
}

TEST_F(crash_dump_storage_test, write_preserves_all_fields)
{
    ::elysium::fs::crash_dump_entry entry;
    std::memset(&entry, 0, sizeof(entry));
    entry.tick = 12345;
    entry.thread_id = 7;
    std::strcpy(entry.thread_name, "my-thread");
    std::strcpy(entry.fault_type, "UsageFault");
    entry.pc = 0x08004000;
    entry.lr = 0x08004100;
    entry.sp = 0x20018000;
    entry.fault_regs[0] = 0xDEAD0001;
    entry.fault_regs[1] = 0xDEAD0002;
    entry.fault_regs[2] = 0xDEAD0003;
    entry.fault_regs[3] = 0xDEAD0004;

    ASSERT_EQ(::elysium::fs::crash_dump_write(&entry), 0);

    ::elysium::fs::crash_dump_entry read_back;
    ASSERT_EQ(::elysium::fs::crash_dump_read(0, &read_back), 0);

    EXPECT_EQ(read_back.tick, 12345u);
    EXPECT_EQ(read_back.thread_id, 7u);
    EXPECT_STREQ(read_back.thread_name, "my-thread");
    EXPECT_STREQ(read_back.fault_type, "UsageFault");
    EXPECT_EQ(read_back.pc, 0x08004000u);
    EXPECT_EQ(read_back.lr, 0x08004100u);
    EXPECT_EQ(read_back.sp, 0x20018000u);
    EXPECT_EQ(read_back.fault_regs[0], 0xDEAD0001u);
    EXPECT_EQ(read_back.fault_regs[1], 0xDEAD0002u);
    EXPECT_EQ(read_back.fault_regs[2], 0xDEAD0003u);
    EXPECT_EQ(read_back.fault_regs[3], 0xDEAD0004u);
}
