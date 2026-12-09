// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/block/block_device.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace
{

constexpr uint32_t k_fat16_sectors = 8192U; // 4 MiB (> 4,085 FAT16 clusters)

const std::vector<uint8_t>& baseline_fat16_image()
{
    static std::vector<uint8_t> img = []()
    {
        std::vector<uint8_t> buf(static_cast<size_t>(k_fat16_sectors) * 512U, 0U);
        atlas::sim::span_ram_block_device dev(buf);
        atlas::fat::fat_volume vol(dev);
        (void)vol.format(atlas::partition::destructive_authorization::authorize());
        if (vol.mount() == atlas::core::error::ok)
        {
            auto h = vol.open("/seed_long_filename.txt", atlas::fs::open_flags::write |
                                                             atlas::fs::open_flags::create |
                                                             atlas::fs::open_flags::truncate);
            if (h.has_value())
            {
                const std::array<uint8_t, 16> msg = {'a', 't', 'l', 'a', 's', '-', 'f', 'u',
                                                     'z', 'z', '-', 's', 'e', 'e', 'd', '\n'};
                (void)vol.write(h.value(), msg);
                (void)vol.close(h.value());
            }
            (void)vol.unmount();
        }
        return buf;
    }();
    return img;
}

/// Zero-copy overlay block device exposing 8,192 sectors (4 MiB) so FAT16 volumes pass mount()
/// while libFuzzer mutates BPB, FAT tables, and VFAT LFN root directory sectors directly.
class fuzz_fat_device final : public atlas::block::block_device
{
public:
    fuzz_fat_device(const uint8_t* base, const uint8_t* overlay, size_t overlay_len,
                    uint32_t overlay_start_lba) noexcept
        : m_base(base)
        , m_overlay(overlay)
        , m_overlay_len(overlay_len)
        , m_overlay_start_lba(overlay_start_lba)
    {
    }

    atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = k_fat16_sectors,
            .sector_size = 512U,
        };
    }

    atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                    std::span<uint8_t> dst) noexcept override
    {
        if (lba + count > k_fat16_sectors || dst.size() < static_cast<size_t>(count) * 512U)
        {
            return atlas::core::error::out_of_range;
        }
        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint64_t sec = lba + i;
            uint8_t* out = dst.data() + static_cast<size_t>(i) * 512U;
            if (m_base != nullptr)
            {
                std::memcpy(out, m_base + static_cast<size_t>(sec) * 512U, 512U);
            }
            else
            {
                std::memset(out, 0, 512U);
            }
            if (sec >= m_overlay_start_lba)
            {
                const size_t rel_off = static_cast<size_t>(sec - m_overlay_start_lba) * 512U;
                if (rel_off < m_overlay_len)
                {
                    const size_t n =
                        (m_overlay_len - rel_off < 512U) ? (m_overlay_len - rel_off) : 512U;
                    std::memcpy(out, m_overlay + rel_off, n);
                }
            }
        }
        return atlas::core::error::ok;
    }

    atlas::core::error write_sectors(uint64_t, uint32_t, std::span<const uint8_t>) noexcept override
    {
        return atlas::core::error::read_only;
    }

    atlas::core::error sync() noexcept override
    {
        return atlas::core::error::ok;
    }

private:
    const uint8_t* m_base;
    const uint8_t* m_overlay;
    size_t m_overlay_len;
    uint32_t m_overlay_start_lba;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 64U || size > 65536U)
    {
        return 0;
    }

    const uint8_t mode = data[0];
    const uint8_t* payload = data + 1U;
    const size_t payload_len = size - 1U;

    const auto& base = baseline_fat16_image();
    // Mode 0: raw unseeded 4 MiB image (fuzzes BPB/mount validation)
    // Mode 1: seeded FAT16 image with mutated FAT/root-dir sectors (fuzzes post-mount
    // LFN/readdir/read) Mode 2: seeded FAT16 image with mutated BPB + FAT (fuzzes BPB boundary
    // cases)
    const uint8_t* base_ptr = ((mode % 3U) == 0U) ? nullptr : base.data();
    const uint32_t start_lba = ((mode % 3U) == 1U) ? 1U : 0U;

    fuzz_fat_device dev(base_ptr, payload, payload_len, start_lba);
    atlas::fat::fat_volume vol(dev);
    if (vol.mount(true) == atlas::core::error::ok)
    {
        (void)vol.statvfs();
        auto dh = vol.opendir("/");
        if (dh.has_value())
        {
            atlas::fs::dir_entry ent{};
            std::array<uint8_t, 256> rbuf{};
            for (int i = 0; i < 32; ++i)
            {
                auto r = vol.readdir(dh.value(), ent);
                if (!r.has_value() || !r.value())
                {
                    break;
                }
                if (ent.type == atlas::fs::file_type::regular && !ent.name.empty())
                {
                    atlas::core::fixed_string<atlas::fs::k_max_path_len> p;
                    if (p.push_back('/') == atlas::core::error::ok &&
                        p.append(ent.name.view()) == atlas::core::error::ok)
                    {
                        (void)vol.stat(p.view());
                        auto fh = vol.open(p.view(), atlas::fs::open_flags::read);
                        if (fh.has_value())
                        {
                            (void)vol.read(fh.value(), rbuf);
                            (void)vol.close(fh.value());
                        }
                    }
                }
            }
            (void)vol.closedir(dh.value());
        }
        (void)vol.unmount();
    }
    return 0;
}
