# Atlas NVMe 2.0 Specification Traceability & Validation Matrix

This document maps the portable zero-allocation NVMe storage protocol implementation in `src/nvme/` (`atlas_nvme` / `atlas::nvme`) to the **NVM Express Base Specification 2.0** and **NVM Express NVM Command Set Specification 1.0**, and explicitly distinguishes what has been validated in simulation, what has been validated against QEMU's emulated PCIe NVMe controller, and what remains to be validated on physical PCIe/NVMe silicon.

## Architecture & Portability Guarantees

- **Zero OS / Bus / Controller Coupling**: `atlas_nvme` depends only on `atlas::core`, `atlas::block`, and the platform-injected abstract `atlas::nvme::nvme_transport` interface (`read32`/`write32`/`read64`/`write64`, `clean_dcache`/`invalidate_dcache`, `wmb`/`rmb`/`mb`, `wait_for_event`, `monotonic_us`).
- **Strict Embedded Profile**: Zero dynamic allocation (`new`/`delete`/`malloc`/`std::vector`/`std::string` forbidden), `-fno-exceptions -fno-rtti`, `noexcept` APIs, caller-owned DMA buffers (`dma_buffer`) and fixed-capacity command slot tables (`queue_slot_storage<Depth>`), and `protected` non-virtual destructors on abstract interfaces (`~nvme_transport() = default;`).
- **Explicit Endianness**: All 64-byte SQEs, 16-byte CQEs, PRP list entries, and Identify payloads are serialized/deserialized through explicit little-endian helpers (`atlas/core/byte_order.hpp`).

---

## Specification Traceability Matrix

### 1. Controller Registers & Lifecycle (NVMe Base Spec 2.0 §3.1, §7.6)

| Feature | Spec Reference | Atlas Symbol / File | Validation Status |
| :--- | :--- | :--- | :--- |
| `CAP` (MQES, CQR, AMS, TO, DSTRD, NSSRS, CSS, BPS, MPSMIN, MPSMAX) | Base 2.0 §3.1.4.1 | `reg::cap`, `controller_capabilities::decode` (`nvme_types.hpp`) | Simulated + QEMU 8.2.7 NVMe |
| `VS` (MJR, MNR, TER) | Base 2.0 §3.1.4.2 | `reg::vs`, `controller_capabilities::version_*` (`nvme_types.hpp`) | Simulated + QEMU 8.2.7 NVMe (`v1.4.0`) |
| `INTMS` / `INTMC` | Base 2.0 §3.1.4.3–4 | `reg::intms`, `reg::intmc` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated + QEMU 8.2.7 NVMe |
| `CC` (EN, CSS, MPS, AMS, SHN, IOSQES, IOCQES) | Base 2.0 §3.1.4.5 | `reg::cc`, `cc_bits::*` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated + QEMU 8.2.7 NVMe |
| `CSTS` (RDY, CFS, SHST, NSSRO, PP) | Base 2.0 §3.1.4.6 | `reg::csts`, `csts_bits::*` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated + QEMU 8.2.7 NVMe |
| `AQA`, `ASQ`, `ACQ` | Base 2.0 §3.1.4.8–10 | `reg::aqa`, `reg::asq`, `reg::acq` (`nvme_controller.cpp`) | Simulated + QEMU 8.2.7 NVMe |
| Doorbells (`SQyTDBL`, `CQyHDBL`, `DSTRD` stride) | Base 2.0 §3.1.4.15–16 | `reg::sq_tail_doorbell`, `reg::cq_head_doorbell` (`nvme_types.hpp`) | Simulated (`dstrd=0,2`) + QEMU 8.2.7 NVMe (`dstrd=0`) |
| Disable/Enable handshake (`CC.EN` ↔ `CSTS.RDY` within `CAP.TO`) | Base 2.0 §7.6.1 | `nvme_controller::init`, `wait_for_ready` (`nvme_controller.cpp`) | Simulated + QEMU 8.2.7 NVMe |
| Normal & Abrupt Shutdown (`CC.SHN` → `CSTS.SHST`) | Base 2.0 §7.6.2 | `nvme_controller::shutdown` (`nvme_controller.cpp`) | Simulated (normal & abrupt) + QEMU 8.2.7 NVMe (normal) |
| Controller Reset (`CC.EN=0` → `CSTS.RDY=0` → re-init) | Base 2.0 §7.6.1 | `nvme_controller::reset` (`nvme_controller.cpp`) | Simulated controller |

### 2. Queues, Wire Formats & Memory Translation (NVMe Base Spec 2.0 §4.1–4.4)

| Feature | Spec Reference | Atlas Symbol / File | Validation Status |
| :--- | :--- | :--- | :--- |
| 64-byte Submission Queue Entry (SQE) | Base 2.0 §4.2 | `sq_entry`, `encode_sqe`, `decode_sqe` (`nvme_types.hpp`) | Unit + Simulated + QEMU 8.2.7 NVMe |
| 16-byte Completion Queue Entry (CQE) & Phase Tag (`P`) | Base 2.0 §4.6 | `cq_entry`, `encode_cqe`, `decode_cqe` (`nvme_types.hpp`) | Unit + Simulated + QEMU 8.2.7 NVMe |
| CQE Status Field (`SC`, `SCT`, `CRD`, `M`, `DNR`) | Base 2.0 §4.6.1.2 | `completion_status`, `to_core_error` (`nvme_types.hpp`) | Unit + Simulated + QEMU 8.2.7 NVMe |
| Bounded circular SQ/CQ rings with wraparound & phase inversion | Base 2.0 §4.1.3 | `nvme_queue_pair` (`nvme_queue.hpp`) | Simulated (>10x wraparound) + QEMU 8.2.7 NVMe |
| ABA-safe CID allocation & outstanding command ownership table | Base 2.0 §4.2 | `nvme_queue_pair::enqueue`, `command_slot` (`nvme_queue.hpp`) | Simulated (out-of-order) + QEMU 8.2.7 NVMe |
| PRP1 only (1-page), PRP1 + PRP2 (2-page), PRP1 + PRP List (3+ pages) | Base 2.0 §4.4 | `build_prp` (`nvme_controller.cpp`) | Unit + Simulated + QEMU 8.2.7 NVMe (512B, 8KiB, 12KiB) |
| Multi-page chained PRP lists (>513 data pages) | Base 2.0 §4.4.1 | `build_prp` (`nvme_controller.cpp`) | Unit + Simulated controller (520 pages) |
| Cache maintenance & memory barrier ordering | Platform DMA contract | `nvme_transport::{clean,invalidate}_dcache`, `wmb`/`rmb`/`mb` | Simulated + QEMU 8.2.7 AArch64 (`dmb`/`dsb`) |

### 3. Admin Command Set (NVMe Base Spec 2.0 §5)

| Command | Opcode / CNS | Spec Reference | Atlas Symbol | Validation Status |
| :--- | :--- | :--- | :--- | :--- |
| Delete I/O Submission Queue | `0x00` | Base 2.0 §5.6 | `nvme_controller::delete_io_queue_pair` | Simulated + QEMU 8.2.7 NVMe |
| Create I/O Submission Queue | `0x01` | Base 2.0 §5.5 | `nvme_controller::create_io_queue_pair` | Simulated + QEMU 8.2.7 NVMe |
| Delete I/O Completion Queue | `0x04` | Base 2.0 §5.7 | `nvme_controller::delete_io_queue_pair` | Simulated + QEMU 8.2.7 NVMe |
| Create I/O Completion Queue | `0x05` | Base 2.0 §5.4 | `nvme_controller::create_io_queue_pair` | Simulated + QEMU 8.2.7 NVMe |
| Identify Namespace | `0x06` / CNS `0x00` | Base 2.0 §5.17.2.1 | `nvme_controller::identify_namespace` | Simulated (512B & 4096B) + QEMU 8.2.7 NVMe (512B) |
| Identify Controller | `0x06` / CNS `0x01` | Base 2.0 §5.17.2.1 | `nvme_controller::init` | Simulated + QEMU 8.2.7 NVMe (`ATLASNVME01`) |
| Active Namespace ID List | `0x06` / CNS `0x02` | Base 2.0 §5.17.2.2 | `nvme_controller::enumerate_active_namespaces` | Simulated + QEMU 8.2.7 NVMe (NSID 1) |
| Abort | `0x08` | Base 2.0 §5.1 | `nvme_controller::abort_command`, `recover_timeout` | Simulated controller |

### 4. NVM Command Set & Block Adapter (NVM Command Set Spec 1.0 §3)

| Feature | Opcode | Spec Reference | Atlas Symbol | Validation Status |
| :--- | :--- | :--- | :--- | :--- |
| Flush | `0x00` | NVM 1.0 §3.2.3 | `nvme_controller::submit_flush`, `flush`, `nvme_block_device::sync` | Simulated + QEMU 8.2.7 NVMe |
| Write | `0x01` | NVM 1.0 §3.2.4 | `nvme_controller::submit_write`, `write_blocks` | Simulated + QEMU 8.2.7 NVMe (host-verified) |
| Read | `0x02` | NVM 1.0 §3.2.5 | `nvme_controller::submit_read`, `read_blocks` | Simulated + QEMU 8.2.7 NVMe |
| Block-device adapter | N/A | `atlas::block::block_device` | `nvme_block_device` (`nvme_block_device.hpp`) | Simulated (512B & 4096B) + QEMU 8.2.7 NVMe (512B) |

---

## Validation Boundary: Simulated vs. QEMU vs. Physical Hardware

### 1. Validated: Deterministic Simulated NVMe Controller (`sim_nvme_controller.hpp`)
All 16 test suites in `src/nvme/tests/test_nvme.cpp` run against `sim_nvme_controller`, which implements:
- Synthetic physical-to-virtual DMA address translation (`phys != virt`), proving the driver never dereferences physical addresses or places virtual addresses in `ASQ`, `ACQ`, `PRP1`, `PRP2`, or PRP lists.
- Real 64-byte SQE fetches from DMA memory on SQ tail doorbell writes and real 16-byte CQE writes with phase-bit inversion on CQ wraparound.
- Real PRP1/PRP2/chained-PRP-list scatter traversal into multi-namespace backing stores (512B and 4096B).
- Out-of-order completion deferral, error status injection, hung-command timeout + Admin Abort recovery, unabortable timeout + `CSTS.CFS` Controller Reset recovery, and normal/abrupt shutdown.
- Compiled under `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror` with ASan+UBSan and verified zero-allocation via `tools/check_no_alloc.py` on `libatlas_nvme.a`.

### 2. Validated: Independent QEMU Emulated NVMe Controller (`tests/qemu_nvme/`)
`atlas::nvme::nvme_controller` and `atlas::nvme::nvme_block_device` were compiled unmodified into a freestanding zero-allocation AArch64 bare-metal ELF (`aarch64-unknown-linux-gnu-g++ 13.2.0`, `-std=c++20 -ffreestanding -nostdlib -fno-exceptions -fno-rtti -mstrict-align -mgeneral-regs-only -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror`) and executed directly against **QEMU 8.2.7**'s emulated PCIe NVMe controller (`qemu-system-aarch64 -M virt -cpu cortex-a72 -device nvme,drive=nvm,serial=ATLASNVME01`):
- **PCIe & Transport**: Real PCIe ECAM enumeration (`0x4010000000`), NVMe class `0x010802` discovery (`00:2.0`, `VID=0x1b36`, `DID=0x0010`), BAR0 MMIO assignment (`0x10000000`), Bus Master + Memory Space enable (`CMD |= 0x06`), real ARMv8 memory barriers (`dmb st`/`dmb ld`/`dmb sy`/`dsb sy`), and `CNTVCT_EL0` monotonic clock.
- **Controller Lifecycle & Identify**: `CAP`/`VS` discovery (`NVMe v1.4.0`, `MQES=2047`, `DSTRD=0`, `MDTS=7`), `CC.EN`/`CSTS.RDY` handshake, Admin SQ/CQ bring-up, `Identify Controller` returning `SN="ATLASNVME01"`, `MN="QEMU NVMe Ctrl"`, `FR="8.2.7"`, `NN=256`, `enumerate_active_namespaces()` discovering NSID `1`, and `identify_namespace(1)` reporting `4096` sectors x `512` bytes matching the 2 MiB backing disk image.
- **Live NVM I/O & Independent Host-Side Disk Verification**: Created I/O queue pair QID `1` and exercised `nvme_block_device::{write_sectors,sync,read_sectors}` across all three PRP transfer modes — single-sector `PRP1`-only (`LBA 0`, 512 B), 2-page `PRP1+PRP2` (`LBA 40`, 8,192 B), 3-page `PRP1+PRP list` (`LBA 16`, 12,288 B), and high-LBA (`LBA 4090`, 3,072 B) — followed by `delete_io_queue_pair()` and clean `shutdown()`. After QEMU exited cleanly via PSCI `SYSTEM_OFF`, an independent host-side Python verifier confirmed all 24,064 written bytes landed byte-for-byte at their exact LBA offsets in QEMU's raw backing image while unwritten sectors (`LBA 1..15`) remained zeroed.
- **Reproducibility**: Run `nix develop --command ./tests/qemu_nvme/run_qemu_nvme.sh`.

### 3. Not Yet Executed: Physical PCIe / NVMe Hardware Validation
QEMU's `-device nvme` validates real PCIe config space, BAR0 MMIO, DMA ring traversal, PRP parsing, and NVMe 1.4/2.0 wire-protocol compliance against an independent controller implementation, **not** physical PCIe NVMe silicon. Physical hardware validation has **not** been performed and will additionally require verifying:
- PCIe BAR0 64-bit register access atomicity (some platforms require split 32-bit `lo`/`hi` accesses on 64-bit MMIO registers such as `CAP`, `ASQ`, `ACQ`).
- Real CPU data-cache coherency (non-coherent ARM/RISC-V DMA masters with MMU + D-cache enabled) and PCIe posted-write flushing.
- Vendor-specific quirks (e.g., `CAP.TO` delays, APST power state transitions, controller MDTS/stripe boundaries).

---

## Known Limitations & Unsupported Features

The following NVMe features are intentionally out of scope for the current portable core and are not implemented:
- **Scatter Gather Lists (SGLs)**: Only PRP1/PRP2 and chained PRP lists are supported (`PSDT = 0`).
- **Interrupt-driven MSI-X / INTx dispatch**: Controller masks interrupts (`INTMS = 0xFFFFFFFF`) and uses `nvme_transport::wait_for_event` polling/wait hooks; MSI-X vector table setup and `Create I/O CQ` `IEN=1`/`IV` routing are not implemented.
- **Optional NVM Commands**: Dataset Management (`TRIM`/Deallocate), Write Zeroes, Compare, Copy, Verify, and `FUA` (Force Unit Access) bit on Write are not implemented.
- **Metadata & End-to-End Protection Information (PI)**: Only LBA formats with `MS = 0` are exercised; `MPTR` is set to 0.
- **Admin Management Commands**: Set/Get Features (e.g., Number of Queues `FID 0x07`, Volatile Write Cache toggle `FID 0x06`), Get Log Page (SMART/Health), Asynchronous Event Request, Firmware Download/Commit, Format NVM, Sanitize, and Namespace Management/Attachment are not implemented.
- **Multi-queue concurrency**: Multiple `nvme_queue_pair` instances can be created, but `nvme_controller` itself is single-threaded/caller-synchronized (no internal locks).
- **Non-contiguous I/O Queues**: `Create I/O CQ/SQ` sets `PC = 1` (physically contiguous queue rings required).
