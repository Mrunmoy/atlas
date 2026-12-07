# Atlas NVMe 2.0 Specification Traceability & Validation Matrix

This document maps the portable zero-allocation NVMe storage protocol implementation in `src/nvme/` (`atlas_nvme` / `atlas::nvme`) to the **NVM Express Base Specification 2.0** and **NVM Express NVM Command Set Specification 1.0**, and explicitly distinguishes what has been validated in simulation from what remains to be validated on QEMU and physical PCIe/NVMe hardware.

## Architecture & Portability Guarantees

- **Zero OS / Bus / Controller Coupling**: `atlas_nvme` depends only on `atlas::core`, `atlas::block`, and the platform-injected abstract `atlas::nvme::nvme_transport` interface (`read32`/`write32`/`read64`/`write64`, `clean_dcache`/`invalidate_dcache`, `wmb`/`rmb`/`mb`, `wait_for_event`, `monotonic_us`).
- **Strict Embedded Profile**: Zero dynamic allocation (`new`/`delete`/`malloc`/`std::vector`/`std::string` forbidden), `-fno-exceptions -fno-rtti`, `noexcept` APIs, caller-owned DMA buffers (`dma_buffer`) and fixed-capacity command slot tables (`queue_slot_storage<Depth>`), and `protected` non-virtual destructors on abstract interfaces (`~nvme_transport() = default;`).
- **Explicit Endianness**: All 64-byte SQEs, 16-byte CQEs, PRP list entries, and Identify payloads are serialized/deserialized through explicit little-endian helpers (`atlas/core/byte_order.hpp`).

---

## Specification Traceability Matrix

### 1. Controller Registers & Lifecycle (NVMe Base Spec 2.0 §3.1, §7.6)

| Feature | Spec Reference | Atlas Symbol / File | Validation Status |
| :--- | :--- | :--- | :--- |
| `CAP` (MQES, CQR, AMS, TO, DSTRD, NSSRS, CSS, BPS, MPSMIN, MPSMAX) | Base 2.0 §3.1.4.1 | `reg::cap`, `controller_capabilities::decode` (`nvme_types.hpp`) | Simulated controller |
| `VS` (MJR, MNR, TER) | Base 2.0 §3.1.4.2 | `reg::vs`, `controller_capabilities::version_*` (`nvme_types.hpp`) | Simulated controller |
| `INTMS` / `INTMC` | Base 2.0 §3.1.4.3–4 | `reg::intms`, `reg::intmc` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated controller |
| `CC` (EN, CSS, MPS, AMS, SHN, IOSQES, IOCQES) | Base 2.0 §3.1.4.5 | `reg::cc`, `cc_bits::*` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated controller |
| `CSTS` (RDY, CFS, SHST, NSSRO, PP) | Base 2.0 §3.1.4.6 | `reg::csts`, `csts_bits::*` (`nvme_types.hpp`, `nvme_controller.cpp`) | Simulated controller |
| `AQA`, `ASQ`, `ACQ` | Base 2.0 §3.1.4.8–10 | `reg::aqa`, `reg::asq`, `reg::acq` (`nvme_controller.cpp`) | Simulated controller |
| Doorbells (`SQyTDBL`, `CQyHDBL`, `DSTRD` stride) | Base 2.0 §3.1.4.15–16 | `reg::sq_tail_doorbell`, `reg::cq_head_doorbell` (`nvme_types.hpp`) | Simulated controller (`dstrd=0` & `dstrd=2`) |
| Disable/Enable handshake (`CC.EN` ↔ `CSTS.RDY` within `CAP.TO`) | Base 2.0 §7.6.1 | `nvme_controller::init`, `wait_for_ready` (`nvme_controller.cpp`) | Simulated controller |
| Normal & Abrupt Shutdown (`CC.SHN` → `CSTS.SHST`) | Base 2.0 §7.6.2 | `nvme_controller::shutdown` (`nvme_controller.cpp`) | Simulated controller |
| Controller Reset (`CC.EN=0` → `CSTS.RDY=0` → re-init) | Base 2.0 §7.6.1 | `nvme_controller::reset` (`nvme_controller.cpp`) | Simulated controller |

### 2. Queues, Wire Formats & Memory Translation (NVMe Base Spec 2.0 §4.1–4.4)

| Feature | Spec Reference | Atlas Symbol / File | Validation Status |
| :--- | :--- | :--- | :--- |
| 64-byte Submission Queue Entry (SQE) | Base 2.0 §4.2 | `sq_entry`, `encode_sqe`, `decode_sqe` (`nvme_types.hpp`) | Unit + Simulated controller |
| 16-byte Completion Queue Entry (CQE) & Phase Tag (`P`) | Base 2.0 §4.6 | `cq_entry`, `encode_cqe`, `decode_cqe` (`nvme_types.hpp`) | Unit + Simulated controller |
| CQE Status Field (`SC`, `SCT`, `CRD`, `M`, `DNR`) | Base 2.0 §4.6.1.2 | `completion_status`, `to_core_error` (`nvme_types.hpp`) | Unit + Simulated controller |
| Bounded circular SQ/CQ rings with wraparound & phase inversion | Base 2.0 §4.1.3 | `nvme_queue_pair` (`nvme_queue.hpp`) | Simulated controller (>10x wraparound) |
| ABA-safe CID allocation & outstanding command ownership table | Base 2.0 §4.2 | `nvme_queue_pair::enqueue`, `command_slot` (`nvme_queue.hpp`) | Simulated controller (out-of-order) |
| PRP1 only (1-page), PRP1 + PRP2 (2-page), PRP1 + PRP List (3+ pages) | Base 2.0 §4.4 | `build_prp` (`nvme_controller.cpp`) | Unit + Simulated controller |
| Multi-page chained PRP lists (>513 data pages) | Base 2.0 §4.4.1 | `build_prp` (`nvme_controller.cpp`) | Unit + Simulated controller (520 pages) |
| Cache maintenance & memory barrier ordering | Platform DMA contract | `nvme_transport::{clean,invalidate}_dcache`, `wmb`/`rmb`/`mb` | Simulated controller call verification |

### 3. Admin Command Set (NVMe Base Spec 2.0 §5)

| Command | Opcode / CNS | Spec Reference | Atlas Symbol | Validation Status |
| :--- | :--- | :--- | :--- | :--- |
| Delete I/O Submission Queue | `0x00` | Base 2.0 §5.6 | `nvme_controller::delete_io_queue_pair` | Simulated controller |
| Create I/O Submission Queue | `0x01` | Base 2.0 §5.5 | `nvme_controller::create_io_queue_pair` | Simulated controller |
| Delete I/O Completion Queue | `0x04` | Base 2.0 §5.7 | `nvme_controller::delete_io_queue_pair` | Simulated controller |
| Create I/O Completion Queue | `0x05` | Base 2.0 §5.4 | `nvme_controller::create_io_queue_pair` | Simulated controller |
| Identify Namespace | `0x06` / CNS `0x00` | Base 2.0 §5.17.2.1 | `nvme_controller::identify_namespace` | Simulated controller (512B & 4096B) |
| Identify Controller | `0x06` / CNS `0x01` | Base 2.0 §5.17.2.1 | `nvme_controller::init` | Simulated controller |
| Active Namespace ID List | `0x06` / CNS `0x02` | Base 2.0 §5.17.2.2 | `nvme_controller::enumerate_active_namespaces` | Simulated controller |
| Abort | `0x08` | Base 2.0 §5.1 | `nvme_controller::abort_command`, `recover_timeout` | Simulated controller |

### 4. NVM Command Set & Block Adapter (NVM Command Set Spec 1.0 §3)

| Feature | Opcode | Spec Reference | Atlas Symbol | Validation Status |
| :--- | :--- | :--- | :--- | :--- |
| Flush | `0x00` | NVM 1.0 §3.2.3 | `nvme_controller::submit_flush`, `flush`, `nvme_block_device::sync` | Simulated controller |
| Write | `0x01` | NVM 1.0 §3.2.4 | `nvme_controller::submit_write`, `write_blocks` | Simulated controller |
| Read | `0x02` | NVM 1.0 §3.2.5 | `nvme_controller::submit_read`, `read_blocks` | Simulated controller |
| Block-device adapter | N/A | `atlas::block::block_device` | `nvme_block_device` (`nvme_block_device.hpp`) | Simulated controller (512B & 4096B, multi-chunk) |

---

## Validation Boundary: Simulated vs. QEMU vs. Physical Hardware

### 1. Validated: Deterministic Simulated NVMe Controller (`sim_nvme_controller.hpp`)
All 16 test suites in `src/nvme/tests/test_nvme.cpp` run against `sim_nvme_controller`, which implements:
- Synthetic physical-to-virtual DMA address translation (`phys != virt`), proving the driver never dereferences physical addresses or places virtual addresses in `ASQ`, `ACQ`, `PRP1`, `PRP2`, or PRP lists.
- Real 64-byte SQE fetches from DMA memory on SQ tail doorbell writes and real 16-byte CQE writes with phase-bit inversion on CQ wraparound.
- Real PRP1/PRP2/chained-PRP-list scatter traversal into multi-namespace backing stores (512B and 4096B).
- Out-of-order completion deferral, error status injection, hung-command timeout + Admin Abort recovery, unabortable timeout + `CSTS.CFS` Controller Reset recovery, and normal/abrupt shutdown.
- Compiled under `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror` with ASan+UBSan and verified zero-allocation via `tools/check_no_alloc.py` on `libatlas_nvme.a`.

### 2. Not Yet Executed: QEMU NVMe Emulation Feasibility
QEMU (`qemu-system-x86_64` / `qemu-system-aarch64`) includes a mature PCIe NVMe 1.4/2.0 controller model (`-device nvme,serial=...,drive=...`) backed by raw/qcow2 disk images. Validating `atlas_nvme` against QEMU requires only a thin platform `nvme_transport` implementation — zero changes to `atlas_nvme` itself:
- **Option A (Bare-metal / RTOS guest in QEMU)**: Enumerate the PCIe NVMe device (`class 0x01, subclass 0x08, prog-if 0x02`), enable PCI Bus Master + Memory Space, map BAR0 MMIO, allocate identity-mapped DMA pages, and implement `nvme_transport` over MMIO + `mfence`/`dmb`.
- **Option B (Linux userspace VFIO / UIO inside a QEMU guest)**: Bind the emulated NVMe PCIe function to `vfio-pci`, map BAR0 via `mmap`, pin hugepages via `VFIO_IOMMU_MAP_DMA` for IOVA DMA addresses, and run `atlas_nvme` directly from userspace.

**Status**: QEMU NVMe validation is feasible and architecturally ready, but was **not** executed in this workstream.

### 3. Not Yet Executed: Physical PCIe / NVMe Hardware Validation
No physical PCIe Root Complex, IOMMU, or physical NVMe SSD hardware testing has been performed. Hardware validation will additionally require verifying:
- PCIe BAR0 64-bit register access atomicity (some platforms require split 32-bit `lo`/`hi` accesses on 64-bit MMIO registers such as `CAP`, `ASQ`, `ACQ`).
- Real CPU data-cache coherency (non-coherent ARM/RISC-V DMA masters) and PCIe posted-write flushing.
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
