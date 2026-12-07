# Remote Embedded Endurance Validation (Raspberry Pi 2 Model B)

Atlas provides reusable, library-agnostic remote validation infrastructure (`scripts/remote_validate.sh`) for offloading long-duration stress, endurance, and native ARM validation workloads to a dedicated embedded Linux target (default node: **Raspberry Pi 2 Model B**, SSH alias `pi2b` / `192.168.8.231`).

> **Hardware Policy:** Only the **Raspberry Pi 2 Model B (`pi-2b-01`)** is used for Atlas validation. The Raspberry Pi 3B+ (`pi3b`) is reserved for another engineering project and is strictly excluded (`--expect-model "Raspberry Pi 2 Model B"` guard).

## 1. Design Principles

- **Zero Nix / Zero `sudo` Required on Target:** Uses conventional system tools (`g++`, `ar`, `python3`, `e2fsck`, `fsck.exfat`, `fsck.vfat`, `vcgencmd`).
- **RAM-Backed Isolation (`tmpfs`):** All job directories live under `/tmp/remote-val/<job_id>` on the Pi's `tmpfs` (`461 MiB`), avoiding unnecessary SD card wear and never touching boot storage.
- **Exclusive Node Reservation:** `/tmp/remote-val/.node.lock` prevents overlapping endurance runs from corrupting timing/memory measurements.
- **Survives Disconnects & Desktop Shutdown:** Jobs execute via `nohup setsid` with a companion telemetry loop logging CPU load, free RAM, job RSS, swap, `vcgencmd measure_temp`, and `vcgencmd get_throttled` to `telemetry.jsonl`, plus a machine-readable `manifest.json`.
- **Reusable Across Ecosystem Libraries:** `scripts/remote_validate.sh` has zero Atlas-specific paths or dependencies.

## 2. Quick Reference Commands

```bash
# Inspect Pi 2B hardware, RAM, temperature, throttling, and lock status
scripts/remote_validate.sh status pi2b

# Launch Atlas native ARMv7l qualification + 8-hour 6-FS endurance soak
scripts/pi2b_qualify.sh --ref HEAD --mode qualify-and-soak --duration-seconds 28800

# Monitor live progress, logs, and thermal/RAM telemetry
scripts/remote_validate.sh monitor pi2b --job <job-id>

# Retrieve manifest.json, job.log, and telemetry.jsonl to desktop
scripts/remote_validate.sh fetch pi2b --job <job-id> --out build/pi2b_<job-id>

# Controlled cancellation and safe cleanup
scripts/remote_validate.sh cancel pi2b --job <job-id>
scripts/remote_validate.sh cleanup pi2b --job <job-id>
```

## 3. Resource-Bounded Pi 2B Profile (`--profile pi2b`)

Because the Raspberry Pi 2 Model B has 4 Cortex-A7 cores and 920 MiB RAM (~713 MiB available), `atlas_soak --profile pi2b --threads 4` sizes its 6 RAM-backed volumes conservatively (~17 MiB total RAM: LittleFS 256 KiB, FAT16 4 MiB, HFS+ 2 MiB, ext2 2 MiB, ext4 2 MiB, exFAT 4 MiB) so zero swapping and zero SD card writes occur during 8-hour sustained runs. Always distinguish `--profile pi2b` (4 threads, compact volumes) from `--profile desktop` (8 threads, larger volumes) when reporting results.
