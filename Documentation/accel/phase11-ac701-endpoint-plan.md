# CPU accelerator Phase 11 AC701 endpoint preparation

Date: 2026-12-13
Branch: `codex/accelerator-v7.3-rebase`
Status: preparation plan; hardware has been ordered but has not yet been
installed, programmed, or validated.

This record defines the first full-device endpoint contract for Phase 11. It
does not claim that the AC701 is supported by cpu-accel, that a FPGA image
exists, that physical BARs or DMA have been tested, or that Phase 11 is
complete.

## Objective and scope

The AMD/Xilinx AC701 is a programmable Artix-7 FPGA board, not a production
accelerator or network device. It is suitable for this research prototype
because the host can program a dedicated PCIe function whose behavior is
deliberately simple and testable:

* one isolated PCIe endpoint function;
* one page-aligned memory BAR;
* a poll-only control mailbox;
* bounded DMA to and from host memory;
* no unmaskable interrupt on the active dataplane path;
* a reset and quiesce contract with bounded completion or bounded failure.

The board is not selected for production bandwidth, multi-queue offload, or
NIC-class fidelity. A higher-bandwidth FPGA platform would be needed only if
later work requires those higher-fidelity conditions.

## Identity and isolation policy

The AC701's PCIe identity is defined by the programmed FPGA image. Do not
assume a factory vendor/device ID from a board database or from a previous
AC701 design. The FPGA build manifest must record the exact identity before
the image is programmed:

* PCI vendor ID;
* PCI device ID;
* subsystem vendor ID;
* subsystem device ID;
* class code;
* BAR size and cache/prefetch properties;
* maximum DMA transfer size;
* interrupt capability and reset method;
* FPGA image and manifest hashes.

The first custom image must use one physical function, must not advertise
SR-IOV, and should use class code `ff0000` unless a more specific class is
justified by the implemented function. The function must occupy a
single-device IOMMU group. It must not be a boot, storage, network, display,
bridge, serial-bus, or production-service device.

The generic preflight is run with the exact programmed identity, for example:

```sh
CPU_ACCEL_ENDPOINT_IDS=<vendor:device> \
CPU_ACCEL_ENDPOINT_SUBSYSTEM_IDS=<subsystem-vendor:subsystem-device> \
CPU_ACCEL_ENDPOINT_CLASS=ff0000 \
CPU_ACCEL_ENDPOINT_MIN_BAR_BYTES=4096 \
CPU_ACCEL_VFIO_CDEV=/dev/vfio/devices/vfioN \
tools/cpu_accel/test-vfio-endpoint-preflight.sh 0000:xx:00.0
```

The preflight is an admission gate, not a semantic proof. Passing it does not
validate mailbox, DMA, reset, or quiesce behavior. Those are validated by the
device profile below.

The reproducible build, artifact, and manifest requirements are defined in
`phase11-ac701-fpga-build-spec.md`. The manifest schema and an illustrative
example are in `tools/cpu_accel/ac701-endpoint-manifest.schema.json` and
`tools/cpu_accel/ac701-endpoint-manifest.example.json`.

The first synthesizable control core and its golden-model tests are under
`tools/cpu_accel/ac701/`. This core implements the register protocol and
bounded command sequencing, but it is not yet the complete PCIe endpoint or
the final bitstream.

`tools/cpu_accel/ac701/ac701_inventory.py` records the PCI identity, BAR,
IOMMU-group, driver, reset, SR-IOV, and link facts needed to build the real
endpoint manifest when the board arrives.

## Minimal FPGA function contract

The first image exposes one 4-KiB BAR. All registers are 32-bit and little
endian. Writes to reserved offsets must be ignored and reads must return zero.
All command completion is poll-only; MSI/MSI-X may exist for control-plane
use, but it must be maskable and must remain masked during an active cpu-accel
dataplane run.

| Offset | Register | Semantics |
|---|---|---|
| `0x000` | `IDENT_MAGIC` | Read-only fixed identity value defined by the FPGA manifest. |
| `0x004` | `IDENT_VERSION` | Read-only profile version; the first image uses `0x00010000`. |
| `0x008` | `CONTROL` | Command request register: `0` idle, `1` mailbox echo, `2` DMA round trip, `3` reset request. |
| `0x00c` | `STATUS` | Bit 0 ready, bit 1 busy, bit 2 command done, bit 3 command error; bits 16 through 23 hold the completed command sequence. |
| `0x010` | `INTERRUPT_ENABLE` | Reset value zero; only maskable control vectors may be enabled outside the active dataplane. |
| `0x014` | `INTERRUPT_STATUS` | Write-one-to-clear status for optional control vectors. |
| `0x018` | `RESET_CONTROL` | Bounded reset request; writing one requests reset and the register returns to zero. |
| `0x01c` | `RESET_STATUS` | Bit 0 reset in progress, bit 1 reset complete, bit 2 reset failed. |
| `0x020` | `MAILBOX_HOST_TO_DEVICE` | Host-provided 32-bit command payload. |
| `0x024` | `MAILBOX_DEVICE_TO_HOST` | Device-returned payload after a mailbox command. |
| `0x028` | `MAILBOX_SEQUENCE` | Monotonically wrapping 8-bit sequence completed by the device. |
| `0x030` | `DMA_READ_ADDRESS_LOW` | Low 32 bits of the host address the device reads. |
| `0x034` | `DMA_READ_ADDRESS_HIGH` | High 32 bits of the host address the device reads. |
| `0x038` | `DMA_WRITE_ADDRESS_LOW` | Low 32 bits of the host address the device writes. |
| `0x03c` | `DMA_WRITE_ADDRESS_HIGH` | High 32 bits of the host address the device writes. |
| `0x040` | `DMA_LENGTH` | Byte count; 4096 bytes for the first bounded test, page aligned. |
| `0x044` | `DMA_PATTERN` | Fixed pattern written by the device during a DMA round trip. |
| `0x048` | `DMA_STATUS` | Bit 0 read done, bit 1 write done, bit 2 error, bits 16 through 23 completed sequence. |

The mailbox command writes the host payload, starts the command, waits until
`BUSY` clears and `COMMAND_DONE` sets with the next completed sequence, and
then reads the returned payload. The DMA command programs one read and one
write address, starts the transfer, and polls the same bounded completion
condition. The first image supports one outstanding command and one transfer;
it has no descriptor queue, scatter-gather list, dynamic mapping, or
multi-queue behavior.

Every command must complete or fail within 100 milliseconds. The control
driver must poll no faster than once per millisecond and must record the
terminal status instead of retrying indefinitely. The quiet condition is:

* `STATUS.BUSY` is zero;
* the expected command-done sequence is present;
* `INTERRUPT_ENABLE` is zero on the active dataplane path;
* `DMA_STATUS` has no in-flight read or write;
* `RESET_STATUS` is not in progress.

The reset path may use FLR if the custom endpoint makes it reliable, or a
device register command with the same 100-millisecond bound. A reset that
cannot complete must report a bounded failure and leave the endpoint in a
state that can be reinitialized or isolated.

## Bring-up procedure

Before installation, record the target slot, host firmware settings, current
IOMMU configuration, and the absence of an existing service on the intended
function. After installation and before programming the custom image, record
the board's visible PCIe identity without binding it to cpu-accel.

The first hardware bring-up sequence is:

1. program the custom FPGA image from its manifest;
2. verify the exact PCI identity, class, BAR, reset method, and link state;
3. verify a single-device IOMMU group and no SR-IOV function;
4. bind the function to `vfio-pci` with a reversible procedure;
5. run the generic endpoint preflight with the manifest identity;
6. run the existing VFIO/IOMMUFD admission harness;
7. implement and test mailbox and DMA semantics;
8. add MMIO-extent, interrupt-mask, quiesce, reset, and active-dataplane
   gates one at a time.

No step in this procedure gives a production-service guarantee. Any failure
that requires changing boot configuration, reprogramming firmware, or using a
production device must stop and be recorded before continuing.

## Validation matrix

| ID | Gate | Required result |
|---|---|---|
| P11-AC701-01 | Identity and topology | Exact manifest identity, class, BAR size, single-device IOMMU group, no SR-IOV, and `vfio-pci` binding are recorded. |
| P11-AC701-02 | Generic preflight | `ENDPOINT_GENERIC_PREFLIGHT=PASS` with exact identity, subsystem, class, BAR size, maskability, and reset method. |
| P11-AC701-03 | Admission | The existing VFIO/IOMMUFD admission harness passes descriptor, context, and exclusive-ownership checks. |
| P11-AC701-04 | Mailbox | Poll-only echo completes with the expected sequence and payload; a mismatch or timeout is terminal. |
| P11-AC701-05 | DMA mapping | Each supported direction and the maximum first-image extent map and unmap exactly once with no leaked pinned pages. |
| P11-AC701-06 | DMA isolation | Access to unmapped IOVA or beyond a mapped extent is blocked and produces a bounded terminal result. |
| P11-AC701-07 | MMIO bounds | Fixed-width accesses inside BAR0 succeed; accesses at and beyond the BAR extent are contained and terminal. |
| P11-AC701-08 | Interrupt policy | Optional vectors are masked during the active path; any unmaskable vector fails admission or activation. |
| P11-AC701-09 | Quiesce/reset | Normal stop, command timeout, worker fault, and manager death preserve terminal ordering without a leaked CPU, descriptor, mapping, or reference. |
| P11-AC701-10 | Active dataplane | The poll-only DMA/MMIO scratch workload runs with no ioctl, IRQ, dynamic mapping, migration, or context switch on the active path. |
| P11-AC701-11 | Regression | ABI 23, ABI 24, ABI 25, mock-provider, and SMP gates continue to pass without the AC701 attached. |

The hardware record must include the board serial number, slot, FPGA manifest
and bitstream hashes, kernel and BIOS versions, IOMMU mode, CPU set, test
artifact hashes, and the canonical remote evidence path. A single smoke run is
not sufficient to close the matrix.
