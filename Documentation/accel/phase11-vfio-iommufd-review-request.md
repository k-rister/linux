# CPU accelerator Phase 11 VFIO/IOMMUFD review request

Date: 2026-12-08
Branch: `codex/accelerator-v7.3-rebase`
Base commit: `96538cf55a2c`
Status: historical maintainer-review packet; not sent; upstream review was
	bypassed on 2026-12-08 for the research prototype

## Purpose

Request conceptual review of the first physical-provider boundary for the
CPU-accelerator device model. The intended provider is a VFIO device cdev
bound to an IOMMUFD context. This packet summarizes the design, the current
control-plane state, and the six decisions needed before adapter
implementation.

This document is not a patch submission and has not been sent to any mailing
list.

## Requested reviewers

| Subsystem | Reviewer or list |
|---|---|
| VFIO | Alex Williamson <alex@shazbot.org> |
| VFIO | kvm@vger.kernel.org |
| IOMMUFD | Jason Gunthorpe <jgg@nvidia.com> |
| IOMMUFD | Kevin Tian <kevin.tian@intel.com> |
| IOMMUFD | iommu@lists.linux.dev |
| PCI | Bjorn Helgaas <bhelgaas@google.com> |
| PCI | linux-pci@vger.kernel.org |
| IRQ | Thomas Gleixner <tglx@kernel.org> |
| IRQ | linux-kernel@vger.kernel.org |
| x86/MM | Dave Hansen <dave.hansen@linux.intel.com> |
| x86/MM | Andy Lutomirski <luto@kernel.org> |
| x86/MM | Peter Zijlstra <peterz@infradead.org> |
| x86/MM | linux-kernel@vger.kernel.org |

## Technical summary

The ABI 26 device model provides an explicit device object attached to one
idle accelerator domain, provider capabilities and constraints, fixed DMA and
MMIO mapping transactions, device status, and terminal release. The mock
provider and provider-ops boundary are implemented; the VFIO/IOMMUFD adapter
is not.

The first physical provider should be a VFIO device cdev bound to an
IOMMUFD context. A companion process opens the cdev, creates or selects the
IOMMUFD context, and passes both descriptors to
`CPU_ACCEL_IOC_DEVICE_ATTACH`. The adapter takes file references with
`fget()`, validates identity and compatibility, and retains those references
until provider release.

The adapter must not:

* turn every VFIO device into a cpu-accel provider;
* bypass VFIO, IOMMUFD, PCI, IRQ, or architecture ownership;
* accept userspace pointers, physical addresses, or unvalidated BAR addresses;
* call VFIO UAPI ioctls from kernel context;
* expose MMIO before sealed-page-table installation is reviewed;
* support dynamic mappings, interrupts on owned CPUs, migration, or SR-IOV;
* use a boot-critical, storage, management, or production-network device.

### Descriptor and ownership boundary

Attach must require a VFIO device cdev rather than a group or container file,
reject no-IOMMU and unsafe-emulation profiles, acquire the `struct
vfio_device`, acquire the IOMMUFD context, and verify that the device is
already bound to that same context. The adapter must also select a device
profile that can represent the function safely and record identity and
topology for diagnostics.

VFIO currently keeps `vfio_device_from_file()` and `vfio_device_fops`
private. A new exported VFIO-core helper is therefore required to acquire and
release a `struct vfio_device` from a cdev file with correct locking and
lifetime semantics.

### Fixed DMA model

The preferred design is a new IOMMUFD kernel API that installs a fixed
mapping from pages already owned and pinned by cpu-accel into the IOAS used
by the selected VFIO device. It must consume cpu-accel's `struct page *`
array, enforce alignment and direction constraints, reserve a complete
extent, make the mapping immutable while the domain is active, return a
removable identity, and fail without partial state.

The alternative is to have the companion create the mapping through the
IOMMUFD UAPI and have cpu-accel validate it. That would widen the manager's
authority over the device address space and would require a stronger kernel
check that the mapping resolves exactly to the selected cpu-accel region
pages. The ABI semantics would also change from map creation to map
validation.

### Device control profile

Generic VFIO device operations do not define cpu-accel's contract for masking
every dataplane interrupt, reaching a bounded quiet point, or resetting the
function. The first physical provider therefore needs an explicit device
profile with a device-specific control path, a documented poll-only quiet
condition, a bounded reset path, known BAR extents and cache modes, and
compatible DMA and IOMMU requirements.

The first candidate should be a dedicated PCI test function with a documented
DMA scratchpad and poll-only mailbox. A production NIC must not be used for
the first adapter even if its VFIO driver can be opened.

### MMIO boundary

MMIO admission remains blocked until the provider can return safe,
page-aligned physical extents and the x86 backend can install them in sealed
worker page tables. The mapping must be non-executable, uncached or
architecture-correct, bounded exactly to the provider-validated extent, absent
from the manager's active address space, immutable while the domain is active,
and removable only after terminal workers and device quiesce or reset.

### Lifecycle and failure policy

The adapter follows the existing provider ordering: validate descriptors and
the device profile, create fixed mappings, install worker-visible mappings,
mask interrupts, activate workers, and on completion quiesce and unmap before
returning the device to `ATTACHED`. On failure, the adapter masks interrupts,
begins fail-stop quiesce, resets, then attempts unmap while preserving the
failed state and first provider error.

Descriptor release must be idempotent under manager death, worker failure,
provider failure, and module teardown. The existing cpu-accel file-release
fail-stop path is the owner of last resort.

## Current control-plane state

The following ABI 26 control-plane work is implemented and validated:

* device attach and detach;
* capability query and status reporting;
* fixed DMA map and unmap;
* MMIO map and unmap;
* provider-ops boundary and test-only mock provider;
* provider-operation fault injection;
* provider lifecycle hooks;
* terminal mapping teardown after normal stop or fail-stop reset.

Mapping teardown occurs only after normal provider stop or the failed-path
reset sequence. Successful teardown marks mappings `REMOVED`, clears live
counts, and returns the device to `ATTACHED`. An unmap failure marks the
mapping `FAILED`, leaves it live, sets the device to `FAILED`, preserves the
provider result, and makes the domain terminal error. Teardown attempts every
live mapping and reports the first provider error.

The SMP user workload supports `--mock-device` and
`--mock-device-fail-unmap` for normal teardown and injected `unmap_dma`
failure. The `unmap_mmio` fault path remains deferred because the mock
provider rejects MMIO admission.

## Validation evidence

Local validation on commit `146f3229d68c` passed:

* production-like `cpu_accel.ko` build;
* focused lifecycle and SMP workload tool builds;
* `git diff --check`;
* strict checkpatch;
* accelerator Sphinx documentation.

Simon validation at `2026-12-08T03:24:52Z` passed:

* focused lifecycle;
* normal SMP mapping teardown;
* injected `unmap_dma` failure;
* region lifecycle;
* ABI 26 contract;
* ABI 23 compatibility.

Final Simon state was kernel
`7.3.0-accel-tlbfix-00022-gbe74dc26bfdc-dirty`, `cpu_accel` module refcount
zero, `mock_provider_fail_op` empty, and no `cpu_accel` entries in the kernel
log. Remote evidence is retained at
`/root/accel-phase11-mapping-lifecycle/results.log` with SHA-256
`62ab1536d7ba2f32e45d6d344f30e68f05f9d24b4b5a4160a325c358255f337d`.

Mapping artifact SHA-256:

| Artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `9ef00ac9492c7bb50816abc56c9b27dd12083747d45b66ffa8ddccadb76455d9` |
| `test-uapi-lifecycle` | `f7ba60a4bbb67fe96a0f7f9c384f939ac15508212f601ee91b6f22b80dec0351` |
| `cpu-accel-testctl` | `501b2fe6c43e0809dedc1819cdc54b1b2aaf43666530b9a2528c600950040323` |

## Review questions

The adapter implementation is blocked on explicit maintainer decisions for
these six questions:

1. What VFIO-core helper should export cdev-file to `struct vfio_device`
   acquisition and release?
2. Should IOMMUFD expose a kernel API that installs a fixed mapping from
   kernel-pinned cpu-accel pages, or must cpu-accel validate a
   companion-created UAPI mapping?
3. Should the first device profile live in cpu-accel, in a VFIO device
   driver, or behind a new reviewed VFIO operation set?
4. What is the acceptable bounded timeout and ownership rule for physical
   reset and quiesce callbacks?
5. What explicit contract should carry provider MMIO extents into the x86
   sealed-page-table backend?
6. Which dedicated test device should be used for the first
   environment-gated matrix?

## Review closure criteria

Adapter implementation should not begin until:

* the six questions above have maintainer answers;
* the ABI documentation agrees with the chosen mapping-creation model;
* the device-profile ownership choice is explicit;
* the first physical device and its environment-gated matrix are selected;
* the MMIO contract and sealed-page-table installation path are reviewed.

No adapter code should be merged until these decisions are recorded and the
resulting design is updated.

## Artifacts

* `Documentation/accel/phase11-device-dma-design.md`
* `Documentation/accel/phase11-abi26-contract.md`
* `Documentation/accel/phase11-mock-provider-validation.md`
* `Documentation/accel/phase11-vfio-iommufd-adapter-design.md`
* Mapping lifecycle commit: `146f3229d68c`
* Adapter design commit: `96538cf55a2c`

Relevant existing symbols:

* `vfio_device_from_file()` — `drivers/vfio/vfio_main.c:1500`
* `iommufd_ctx_from_fd()` — `drivers/iommu/iommufd/main.c:677`
* `iommufd_access_pin_pages()` — `drivers/iommu/iommufd/device.c:1467`
* `vfio_iommufd_device_ictx()` — `drivers/vfio/iommufd.c:72`
* `vfio_iommufd_get_dev_id()` — `drivers/vfio/iommufd.c:93`

## Proposed cover letter

To: Alex Williamson <alex@shazbot.org>, Jason Gunthorpe <jgg@nvidia.com>,
    Kevin Tian <kevin.tian@intel.com>, Bjorn Helgaas <bhelgaas@google.com>,
    Thomas Gleixner <tglx@kernel.org>, Dave Hansen <dave.hansen@linux.intel.com>,
    Andy Lutomirski <luto@kernel.org>, Peter Zijlstra <peterz@infradead.org>
Cc: kvm@vger.kernel.org, iommu@lists.linux.dev, linux-pci@vger.kernel.org,
    linux-kernel@vger.kernel.org
Subject: [RFC] cpu-accel: VFIO/IOMMUFD adapter design review

The cpu-accelerator ABI 26 device model now has an internal provider boundary
and a mock-provider control plane. Before implementing the first physical
provider, I would like review of the proposed VFIO/IOMMUFD adapter boundary.

The proposed provider is a VFIO device cdev bound to an IOMMUFD context. The
companion passes both descriptors to cpu-accel, which retains file references
and validates identity and device compatibility. The adapter would create
fixed DMA mappings from cpu-accel-pinned pages, require an explicit
device-specific control profile, keep the active dataplane polling-only, and
defer MMIO until the sealed-page-table backend contract is reviewed.

The six review questions are:

1. What VFIO-core helper should export cdev-file to `struct vfio_device`
   acquisition and release?
2. Should IOMMUFD expose a kernel API that installs a fixed mapping from
   kernel-pinned cpu-accel pages, or must cpu-accel validate a
   companion-created UAPI mapping?
3. Should the first device profile live in cpu-accel, in a VFIO device
   driver, or behind a new reviewed VFIO operation set?
4. What is the acceptable bounded timeout and ownership rule for physical
   reset and quiesce callbacks?
5. What explicit contract should carry provider MMIO extents into the x86
   sealed-page-table backend?
6. Which dedicated test device should be used for the first
   environment-gated matrix?

This historical packet predates the research-prototype implementation and was
never sent.
