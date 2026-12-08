# CPU accelerator Phase 11 ABI 26 contract

Date: 2026-12-07
Branch: `codex/accelerator-v7.3-rebase`
Status: implemented for the test-only mock provider; VFIO/IOMMUFD, MMIO,
	and runtime device integration remain future work

This document records the exact ABI 26 commands and objects required by the
approved Phase 11 device and static-DMA design. It does not modify ABI 23,
ABI 24, ABI 25, the legacy shared mapping, or any existing ioctl encoding.
The structures and command macros are present in the UAPI header. The mock
provider implements ABI gating, attach and detach, capabilities, status, DMA
mapping bookkeeping, and mapping information. It does not program a real
IOMMU or expose MMIO.

## Version rule

When ABI 26 is implemented:

* `CPU_ACCEL_ABI_VERSION` becomes `26`.
* `CPU_ACCEL_ABI_MIN_VERSION` remains `23`.
* `CPU_ACCEL_IOC_GET_ABI_INFO` reports minimum 23, maximum 26, and selected 26
  after a successful request for ABI 26.
* Device commands are accepted only when ABI 26 is selected.
* An ABI 25-only SDK that receives `ENOTSUP` after explicitly requesting ABI 26
  must fail rather than silently reducing a device request to a no-device run.
* ABI 23, ABI 24, and ABI 25 behavior and compatibility gates remain unchanged.

## Constants and enums

```c
#define CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS	16U
#define CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS	16U

enum cpu_accel_device_provider {
	CPU_ACCEL_DEVICE_PROVIDER_MOCK = 0,
	CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
};

enum cpu_accel_device_state {
	CPU_ACCEL_DEVICE_STATE_DETACHED = 0,
	CPU_ACCEL_DEVICE_STATE_ATTACHED,
	CPU_ACCEL_DEVICE_STATE_PREPARED,
	CPU_ACCEL_DEVICE_STATE_ACTIVE,
	CPU_ACCEL_DEVICE_STATE_QUIESCING,
	CPU_ACCEL_DEVICE_STATE_FAILED,
};

enum cpu_accel_dma_direction {
	CPU_ACCEL_DMA_DIRECTION_TO_DEVICE = 0,
	CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE,
	CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL,
};

enum cpu_accel_device_mapping_type {
	CPU_ACCEL_DEVICE_MAPPING_DMA = 0,
	CPU_ACCEL_DEVICE_MAPPING_MMIO,
};

enum cpu_accel_device_mapping_state {
	CPU_ACCEL_DEVICE_MAPPING_CREATED = 0,
	CPU_ACCEL_DEVICE_MAPPING_MAPPED,
	CPU_ACCEL_DEVICE_MAPPING_ACTIVE,
	CPU_ACCEL_DEVICE_MAPPING_REMOVED,
	CPU_ACCEL_DEVICE_MAPPING_FAILED,
};
```

The first implementation permits at most one attached device per domain and
one domain per device. The provider constants are not a general plug-in API:
the mock provider is test-only, and the VFIO/IOMMUFD provider is the first
externally visible implementation.

## Device capabilities

```c
struct cpu_accel_device_capabilities {
	__u64 device_epoch;
	__u64 iova_start;
	__u64 iova_end;
	__u64 iova_alignment;
	__u64 max_dma_mapping_bytes;
	__u64 max_mmio_mapping_bytes;
	__u32 provider;
	__u32 flags;
	__u32 max_dma_mappings;
	__u32 max_mmio_mappings;
	__u32 supported_dma_directions;
	__u32 max_bar_index;
	__u32 reserved;
	__u32 reserved_words[4];
};
```

The caller supplies `device_epoch` from attach. The kernel fills every other
field. `supported_dma_directions` is a mask using
`1U << enum cpu_accel_dma_direction`. `flags` reports provider capability
bits; no capability flag is defined by the first contract. All reserved fields
must be zero on input.

The first provider must report a poll-only profile. Capability reporting must
not imply that an unmasked device IRQ, dynamic DMA mapping, ATS, PRI, or
peer-to-peer DMA path is supported.

## Device attach and detach

```c
struct cpu_accel_device_attach {
	__s32 iommufd;
	__s32 device_fd;
	__u32 provider;
	__u32 flags;
	__u64 device_epoch;
	__u64 reserved_words[4];
};

struct cpu_accel_device_ref {
	__u64 device_epoch;
	__u32 flags;
	__u32 reserved;
};
```

For the mock provider, `iommufd` and `device_fd` must both be `-1`. For the
VFIO/IOMMUFD provider, both descriptors must be valid file descriptors owned
by the calling companion process. The kernel takes its own references and
validates the device/IOMMUFD relationship before publishing an attached state.

`CPU_ACCEL_IOC_DEVICE_ATTACH` returns a nonzero `device_epoch`. All subsequent
device commands require that exact epoch. `flags` must be zero. Attach is
valid only while the ABI 25-or-later domain is idle and has no attached device.

`CPU_ACCEL_IOC_DEVICE_DETACH` accepts a `cpu_accel_device_ref`. Detach is valid
only after the domain is terminal and every worker has returned to Linux. It
removes all mappings, releases provider ownership, and invalidates the epoch.
An explicit detach after manager death is unnecessary because file release
must perform the same terminal cleanup.

## Static DMA mappings

```c
struct cpu_accel_device_dma_map {
	__u64 device_epoch;
	__u64 iova;
	__u32 region_id;
	__u32 direction;
	__u32 mapping_id;
	__u32 flags;
	__u32 reserved_words[4];
};

struct cpu_accel_device_mapping_ref {
	__u64 device_epoch;
	__u32 mapping_id;
	__u32 flags;
};
```

`CPU_ACCEL_IOC_DEVICE_DMA_MAP` maps one complete, already attached workload
region. The caller supplies `region_id`, `direction`, and the fixed base
IOVA. The kernel returns a nonzero `mapping_id`. The mapping covers exactly
the region size reported by `CPU_ACCEL_IOC_REGION_GET_INFO`; there is no
partial-region mapping, scatter-gather list, or size override.

The first implementation requires:

* page-aligned, nonzero region size;
* `iova` aligned to the provider-reported `iova_alignment`;
* the complete mapped extent to fit inside `[iova_start, iova_end]`;
* no overlap with another live DMA mapping;
* a direction present in `supported_dma_directions`;
* no map or unmap operation after any worker joins or the domain starts.

`CPU_ACCEL_IOC_DEVICE_DMA_UNMAP` accepts a
`cpu_accel_device_mapping_ref` and removes exactly one live DMA mapping. It is
valid only before worker join or after the domain is terminal and provider
quiesce has completed. All flags and reserved fields must be zero.

## MMIO mappings

```c
struct cpu_accel_device_mmio_map {
	__u64 device_epoch;
	__u64 size_bytes;
	__u32 bar_index;
	__u32 worker_index;
	__u32 mapping_id;
	__u32 flags;
	__u64 mmap_token;
	__u64 reserved_words[3];
};
```

`CPU_ACCEL_IOC_DEVICE_MMIO_MAP` selects one complete provider-validated BAR
for one fixed worker. The caller supplies `bar_index`, `worker_index`, and
`size_bytes`; the kernel returns `mapping_id` and a nonzero `mmap_token`.

The selected worker must map the token with `mmap()` before joining the
domain, exactly as it maps its workload and queue regions. The kernel records
that worker's VMA and installs the provider BAR as an uncached, non-executable
user mapping in that worker's sealed address space. The manager and all other
workers must not map the token. MMIO mappings are one-worker mappings in ABI
26; a later profile may define an explicit multi-worker mapping flag.

The first implementation requires:

* a valid `bar_index` not exceeding provider `max_bar_index`;
* `size_bytes` exactly equal to the provider-validated BAR extent;
* `worker_index` less than the configured domain worker count;
* one MMIO mapping per `(bar_index, worker_index)` pair;
* no overlap in the worker's virtual address space;
* no executable or write-combining mapping;
* no mapping after worker join or domain start.

`CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP` uses the common
`cpu_accel_device_mapping_ref`. It is valid only before worker join or after
the worker is terminal and the provider has quiesced. The worker must first
unmap its VMA so the owner-mapping count returns to zero.

## Mapping information and status

```c
struct cpu_accel_device_mapping_info {
	__u64 device_epoch;
	__u64 iova;
	__u64 size_bytes;
	__u64 mmap_token;
	__u32 mapping_id;
	__u32 mapping_type;
	__u32 mapping_state;
	__u32 direction;
	__u32 region_id;
	__u32 bar_index;
	__u32 worker_index;
	__u32 reserved_words[4];
};

struct cpu_accel_device_status {
	__u64 device_epoch;
	__u64 attach_ns;
	__u64 prepare_ns;
	__u64 active_ns;
	__u64 terminal_ns;
	__u32 provider;
	__u32 state;
	__u32 dma_mapping_count;
	__u32 mmio_mapping_count;
	__s32 result;
	__u32 reserved;
	__u32 reserved_words[4];
};
```

The caller supplies `device_epoch` and `mapping_id` for mapping information.
Fields not applicable to the mapping type are zero. `mmap_token` is reported
only for MMIO mappings. `mapping_state` follows
`enum cpu_accel_device_mapping_state`.

Device status reports only device ownership and mapping state. The ABI 25
domain status remains authoritative for worker and CPU lifecycle. A device may
report `QUIESCING` or `FAILED` while the domain is still unwinding; that is
not permission to reset, detach, or assume CPU reattachment is complete.

## Command allocation

```c
#define CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x17, \
	      struct cpu_accel_device_capabilities)
#define CPU_ACCEL_IOC_DEVICE_ATTACH \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x18, \
	      struct cpu_accel_device_attach)
#define CPU_ACCEL_IOC_DEVICE_DETACH \
	_IOW(CPU_ACCEL_IOC_MAGIC, 0x19, \
	     struct cpu_accel_device_ref)
#define CPU_ACCEL_IOC_DEVICE_DMA_MAP \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x1a, \
	      struct cpu_accel_device_dma_map)
#define CPU_ACCEL_IOC_DEVICE_DMA_UNMAP \
	_IOW(CPU_ACCEL_IOC_MAGIC, 0x1b, \
	     struct cpu_accel_device_mapping_ref)
#define CPU_ACCEL_IOC_DEVICE_MMIO_MAP \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x1c, \
	      struct cpu_accel_device_mmio_map)
#define CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP \
	_IOW(CPU_ACCEL_IOC_MAGIC, 0x1d, \
	     struct cpu_accel_device_mapping_ref)
#define CPU_ACCEL_IOC_DEVICE_MAPPING_INFO \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x1e, \
	      struct cpu_accel_device_mapping_info)
#define CPU_ACCEL_IOC_DEVICE_STATUS \
	_IOWR(CPU_ACCEL_IOC_MAGIC, 0x1f, \
	      struct cpu_accel_device_status)
```

No command number in `0x20` or above is assigned by this contract. Future
device operations must begin at `0x20` and must not insert a command before
`0x1f` or change the structure associated with an assigned command.

## Error policy

| Condition | Error |
|---|---|
| ABI 26 not selected, unsupported provider, or unsupported device capability | `ENOTSUP` |
| Invalid command, flags, reserved field, direction, handle, epoch, size, alignment, overlap, or state transition | `EINVAL` |
| Invalid file descriptor number | `EBADF` |
| Caller lacks `CAP_SYS_ADMIN` or descriptor ownership is invalid | `EPERM` or `EACCES` |
| Device, region, mapping, or domain is busy | `EBUSY` |
| Device, region, or mapping does not exist | `ENOENT` |
| Kernel object or provider resource allocation fails | `ENOMEM` |
| Userspace argument copy fails | `EFAULT` |
| Unknown ioctl | `ENOTTY` |

A provider quiesce timeout or reset failure is reported through terminal
device and domain state. The ioctl that observes the failure may return
`ETIMEDOUT` or `EIO`, but the terminal state and result are authoritative and
must remain queryable after the failed operation.

## Required ABI tests

The mock-provider ABI gate must add every case below before the structures are
copied into `include/uapi/linux/cpu_accel.h`:

* ABI 26 negotiation and clear failure on an ABI 25-only shim;
* rejection of every device command when ABI 26 is not selected;
* every unknown flag and nonzero reserved field;
* stale, zero, wrapped, and mismatched device epoch;
* mock and VFIO descriptor combinations, including invalid and closed
  descriptors;
* duplicate device and duplicate mapping requests;
* DMA direction, alignment, aperture, size, overflow, and overlap failures;
* MMIO bar, worker, size, owner-mapping, and overlap failures;
* map and unmap state-machine rejection before join, after join, while
  running, and after terminal failure;
* mapping information and device status field coverage;
* compatibility of ABI 23, ABI 24, and ABI 25 clients on an ABI 26 kernel;
* unchanged ABI 23, ABI 24, and ABI 25 structure sizes and command encodings.

The ABI contract is ready for implementation only after these cases are
represented in the test plan. The UAPI structures may then be added exactly as
specified here; implementation-specific additions require a new contract
revision rather than silent reserved-field reuse.
