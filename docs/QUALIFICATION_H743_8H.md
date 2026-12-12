# STM32H743 eight-hour acquisition

The accepted campaign is the console log `h7b_zephyr_sd_lossless_8h.log`,
kept with the local evidence set and not in this repository. Its header
names commit `7b1f319`.
The final line is:

`gen=prod=drain=ver=phys_ver=3067824`, `ovr=0`, `dmiss=0`, `crc_err=0`,
`seq_err=0`, `rb_err=0`, `stalls=52`, `dma_fb=0`, `rot_max=30796us`.

The matching local ELF is `build/h7b_zephyr_sd_8h/zephyr/zephyr.elf`,
SHA-256 `92aaaefa5033c79629f6112b539cfb3cb49f72679c6f64f9bd5b6519e8253b22`.
That image compiled Hephaestus sources. Those sources in published
Hephaestus `v0.2.0` (`11b77d36`) are the same blobs as driver `ac3ecda`.
The published Hephaestus package checksums are in the Hephaestus `v0.2.0`
release:

| Archive | SHA-256 |
|---|---|
| `hephaestus-v0.2.0-stm32f207zgt6.tar.gz` | `f053689cdf6b9734250a95b60967d1851ceae9dae84e9e149a981f58f34d84e7` |
| `hephaestus-v0.2.0-stm32f407zgt6.tar.gz` | `79c5d3b354b273dabcb2be06f251ba781f80e9b9fd2b4edc248387ba8000972d` |
| `hephaestus-v0.2.0-stm32h743iit6.tar.gz` | `7816da362d83b5ed31a1aa9ba3a5d32cd3028f064f5a5a6834325defb7d0e0e1` |
| `hephaestus-v0.2.0-zynq7000.tar.gz` | `a5e27f1ce3c2a0d0163d37f5c1a64db095d8e51a9b4c5d935968b5c961713767` |

The MinSizeRel archive is built with `arm-none-eabi` and
`-mfloat-abi=soft`. The qualification image compiles the same driver
sources with the Zephyr toolchain (`-mcpu=cortex-m7 -mthumb -mabi=aapcs`,
picolibc). It does not link that soft-float archive. A host link of the
published `v0.2.0` tree (`stm32_sdmmc_h7.cpp` from that tag) produced
`zephyr.elf` with FLASH 219,244 B, AXI SRAM 518,400 B, and DTCM 113,160 B.
That image was not flashed. It is larger than the eight-hour ELF because
this tree includes the FAT failure-path fix and a 15 s endurance setting.
DTCM 113,160 B is 69 frames of 1,640 bytes.

## Rate

Each frame is 1,640 bytes and one 10 ms `k_uptime_get()` tick
(`CONFIG_SYS_CLOCK_TICKS_PER_SEC=1000`).

```
3,067,824 × 1,640 = 5,031,231,360 bytes = 4,913,311.875 KiB
3,067,824 × 0.010 = 30,678.24 s
5,031,231,360 / 30,678.24 = 164,000 B/s = 160.15625 KiB/s
```

The printed `+28800s` label counts 28,800 calls to `k_sleep(K_SECONDS(1))`
on the main thread. Those calls took 30,678 s of uptime, about 1.065 s
each, because acquisition, drain, and verify run at higher priority.
Dividing the payload by 28,800 s is that stretched loop, not the
acquisition rate. The acquisition rate is 160.16 KiB/s.

Wall clock from boot to the verdict is about 8 h 31 min. The extra time
is the stretched sleep loop, plus a few seconds of startup and the cold
readback. The log was not edited to hide that.

Stall 52 falls inside the 30,678 s window. A strict 28,800 s window would
have held 48 stalls. `52 × 2.5 s` is the injected stall time.

Physical writes were `5,043,579` KiB. Against the `4,913,311.875` KiB
payload that is `1.0265×`.

## Memory of that ELF

AXI SRAM is `0x24000000` for `0x80000` bytes. The image used `0x7c900`
(510,208) bytes, leaving 14,080. `g_idma_bounce` is at `0x24000400`.
`g_axi_pool` is at `0x24004400`. `g_dtcm_ring_ext` is at `0x20000000`.

`CONFIG_INIT_STACKS` is unset and the log has no stack watermark. The
task stacks in the ELF are reserved sizes plus the MPU guard, not a
measured high-water. `libapp.a` and the Atlas objects on this image do
not call `malloc` or `operator new`. The libc arena in the AXI tail is
not the qualification path.

## What this run does not prove

Two post-`7b1f319` maintenance changes modify `src/fs/fat/`:

1. `f4cbd0b` (`v0.2.0`) changed the `write()` and `close()` failure paths so a rejected write keeps accepted dirty bytes and a failed `close()` leaves the handle open for retry.
2. `v0.2.1` additionally hardens `write()` tail-cluster rollback, `truncate()` metadata ordering and dirty-state retention, `unlink()` delete-before-free ordering, `rename()`/`create_dir_entry()` same-sector batching and partial-failure rollback, and `mkdir()`/directory-growth cluster cleanup.

Because `src/fs/fat/fat_volume.cpp` and `src/fs/fat/include/atlas/fat/fat_volume.hpp` changed after `7b1f319`, `v0.2.1` is **not** claimed to be implementation-identical to the `7b1f319` endurance binary. The eight-hour H743 campaign recorded `io_err=0` and `fs_err=0` on `7b1f319` (exercising the error-free path) and was not repeated because the physical H743 board has been reassigned. Host `fsck.vfat -n` checks validate RAM images under fault injection rather than re-reading the physical endurance card.
FAT32 still loses an in-flight metadata update across power loss.
Synchronous FAT32 metadata inside the storage task is unchanged.
F207, F407, ZedBoard, eMMC, and NVMe were not this campaign.
