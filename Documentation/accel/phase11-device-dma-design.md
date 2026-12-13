# CPU accelerator Phase 11 device and static-DMA design

Date: 2026-12-07
Branch: `codex/accelerator-v7.3-rebase`
	Status: approved design; ABI 26 objects, mock-provider control plane,
	mock MMIO control-plane mapping, sealed-worker provider-page exposure,
	internal provider-ops boundary, mock-provider fault injection, VFIO and
	IOMMUFD admission, and negative MMIO admission are implemented, including
	duplicate-pair rejection, contained out-of-range provider-page faults,
	test-only synthetic busy-quiesce ordering, manager-death cleanup, and mock
	descriptor lifetime ownership, plus a bounded synthetic never-quiet
	provider timeout, a passing four-CPU mock-device performance baseline, and
	passing Phase 9 and Phase 10 regression gates; no physical-device runtime
	is claimed

## Objective

Extend the Phase 10 static accelerator domain with explicit device ownership
and static DMA mappings. A Linux companion process will prepare a
device-backed dataplane while the domain is idle, create fixed DMA and MMIO
mappings, and only then activate the accelerator CPUs. The active dataplane
must remain polling-based and must not issue ioctls, dynamic mappings, signal
operations, or interrupts on an owned CPU.

Phase 11 does not add networking, DPDK, a PMD, dynamic device attachment, or a
generic device scheduler. It establishes the ownership, mapping, admission,
quiesce, reset, and recovery contract required before those layers can be
considered.

## Current boundary

Phase 10 provides CPU execution ownership, protected user execution, a static
multi-worker domain, bounded SPSC queues, owner-aware kernel coordination, and
recovery without rebooting Linux. Phase 11 adds the ABI 26 control plane, mock
control-plane mappings, synthetic interrupt and quiesce behavior, manager-death
cleanup, and an admission-only VFIO/IOMMUFD profile. The remaining physical
device boundary has no:

* bound production device or real-device dataplane;
* IOMMU-enforced physical DMA transaction;
* physical BAR, MMIO, or DMA scratchpad workload;
* physical interrupt routing, delivery, or hiding guarantee;
* hardware timeout, reset, or malicious-DMA evidence;
* environment-gated physical performance result.

## Design principles

1. **Linux remains the device owner.** CPU-accel leases carefully validated
   dataplane access to a domain; it does not bypass PCI, IOMMU, VFIO, or
   IOMMUFD kernel ownership rules.
2. **Device admission happens while the domain is idle.** All DMA mappings,
   MMIO mappings, interrupt changes, and provider checks complete before the
   first worker enters accelerator mode.
3. **Mappings are immutable while active.** A running domain cannot create,
   destroy, resize, remap, or change permissions for a device mapping.
4. **The hot path is polling only.** The first device profile requires all
   dataplane interrupts to be masked at the device and prohibits routing any
   device interrupt to an owned CPU.
5. **Transactions are domain-wide.** Device admission, activation, stop, and
   failure affect the complete domain. There is no partially attached or
   partially active success state.
6. **Fail-stop remains the recovery model.** A device timeout, DMA fault, MMIO
   fault, provider error, or manager death moves the domain to a terminal
   failed state; the system never attempts to continue arbitrary work after
   suspected corruption.
7. **Fault containment is explicit.** CPU page tables limit worker MMIO access,
   and the IOMMU limits device DMA to explicitly mapped accelerator regions.
8. **No production ABI is destabilized.** ABI 23 and ABI 24 remain frozen
   compatibility floors. ABI 25 remains the existing experimental static-domain
   extension. Device support is a new experimental ABI 26 extension.

## Device ownership model

A Phase 11 device is represented by an opaque `cpu_accel` device object bound
to one idle ABI 25-or-later domain. The first implementation supports at most
one device per domain and one domain per device.

The preferred integration path is an IOMMUFD-backed VFIO device. The companion
process obtains the device through the existing VFIO device lifecycle, binds it
to an IOMMUFD context, and passes the relevant file descriptors to
`cpu_accel`. The kernel driver takes references to those descriptors and
validates their identity and compatibility. It does not accept userspace
pointers, physical addresses, BAR addresses, or IOMMU virtual addresses that
were not returned or validated by the device provider.

To keep the control plane testable before the cross-driver integration is
final, the kernel uses an internal device-provider interface with at least
these operations:

* query capabilities and constraints;
* map and unmap a fixed DMA extent;
* validate and expose an MMIO BAR;
* validate interrupt affinity before activation;
* signal an event while active;
* mask and, where supported, unmask device interrupts;
* begin and end device quiesce;
* request device reset;
* release device ownership.

The current implementation defines that internal interface and routes mock
attach validation, capability reporting, DMA and MMIO admission, DMA unmap,
interrupt-affinity validation, and ownership release through provider
operations. The mock provider exposes module parameters for injecting a
failure into any provider operation and for selecting a test-only synthetic
vector CPU; it rejects that CPU at activation when the domain owns it. The
ABI contract and lifecycle tests cover the control-plane operations, including
a synthetic MMIO mapping token. The VFIO/IOMMUFD provider returns
`EOPNOTSUPP` for interrupt-affinity validation until physical-provider policy
and active-event signaling until physical-provider policy is designed. The
mock active-event path records the event CPU and count while the device is
active, but does not raise an interrupt. Interrupt, quiesce, and reset hooks
are exercised by lifecycle fault-injection tests.

The first provider is a test-only in-kernel provider with no physical device.
The VFIO/IOMMUFD provider is the first externally visible implementation. The
provider split is an implementation boundary, not a general plug-in device API
exposed to userspace.

The provider design must be reviewed with the VFIO, IOMMUFD, PCI, x86, and IRQ
maintainers before the first non-test provider is considered production
candidate. That review is not a prerequisite for beginning the ABI design and
mock-provider validation.

The draft boundary and open review questions for that provider are recorded in
`phase11-vfio-iommufd-adapter-design.md`.

## Static DMA model

DMA memory comes from existing pinned CPU-accel workload regions. Before a
domain starts, the manager selects complete regions, a fixed I/O virtual
address range, and a direction for each mapping. The provider maps the extent
into the device's IOMMU address space.

The first implementation supports:

* page-aligned, non-empty regions;
* a fixed base IOVA and length supplied once during admission;
* `TO_DEVICE`, `FROM_DEVICE`, and `BIDIRECTIONAL` permissions;
* one IOVA range per region;
* no overlapping IOVA ranges;
* no scatter-gather creation or mapping changes after activation;
* no peer-to-peer DMA;
* no devices requiring ATS or PRI for the supported operation;
* no bounce buffering or DMA remapping fallback.

A mapping that cannot be represented as one fixed, IOMMU-visible extent is
rejected during admission. IOVA arithmetic, region size, alignment, IOMMU
aperture, overflow, and permission compatibility are checked by the kernel.
Userspace requests using an unsupported provider, missing IOMMU, dynamic
mapping, or an incompatible device capability fail with `EOPNOTSUPP` or another
specific error before CPU admission begins.

The DMA and CPU views of the same region must be established before worker
join and activation. After the domain becomes active, device DMA is restricted
to the fixed mapped ranges, and accelerator CPU accesses remain restricted by
the sealed user page tables.

## BAR and MMIO model

The manager selects provider-validated BAR regions for exposure to the
sealed accelerator address space. The first implementation supports:

* complete provider-validated MMIO regions;
* fixed accelerator virtual addresses selected through the region API;
* uncached or otherwise architecture-correct device mappings;
* no executable mappings;
* no writable-combining mapping in the first implementation;
* no overlapping accelerator virtual ranges;
* no manager access to the same MMIO range while the domain is active.

BAR indices, offsets, sizes, and cache modes come from the provider. Userspace
cannot request an arbitrary physical address or expand a validated region.
The architecture backend must install the mapping into the sealed worker page
tables with user permission and reject any access outside the mapped range.
The first tests use fixed-width loads and stores and must detect missing,
uncached, or incorrectly sized mappings.

Provider MMIO access required for setup, interrupt masking, quiesce, or reset
is performed by the Linux control path before CPU activation or after the
workers are terminal. It is never performed from an owned CPU.

## Interrupt model

The first device profile is poll-only. Before activation, the provider must
confirm that every device interrupt source used by the selected dataplane can
be masked at the device. The control plane then verifies that no device vector
is targeted at an owned CPU.

The following are out of scope for the first profile:

* accelerator-owned MSI, MSI-X, or legacy interrupt handling;
* interrupt injection into the protected user image;
* eventfd delivery to the active worker;
* reprogramming IRQ affinity from the dataplane;
* shared interrupts with an owned CPU as a possible target.

Control-plane interrupts, if a later profile permits them, must be routed to a
Linux housekeeping CPU and handled by the companion process. They cannot
satisfy the normal packet-service latency contract.

## Lifecycle

Phase 11 extends the idle-domain preparation sequence:

1. The companion selects CPUs and creates or attaches the workload regions.
2. It attaches a provider-backed device object to the idle domain.
3. The kernel validates exclusive ownership, IOMMU compatibility, device
   capabilities, NUMA topology, and manager privileges.
4. The manager creates fixed DMA mappings and MMIO mappings.
5. The kernel installs device mappings in each worker's sealed page-table
   template and records the immutable mapping table.
6. The provider masks required interrupts and returns the device to the
   selected initial state.
7. Workers join and the existing Phase 10 transaction activates all CPUs.

Normal stop reverses the active path:

1. The manager requests a cooperative domain stop.
2. Workers poll the device to a provider-defined quiet point and exit.
3. The provider begins quiesce, masks interrupts, and waits for the fixed
   bounded device-quiet condition.
4. All workers reach a terminal state.
5. The kernel removes device mappings, detaches the device, and restores all
   CPUs to Linux.

Failure does not depend on cooperative progress. On a worker fault, device
timeout, DMA fault, MMIO fault, manager death, or provider error:

1. the domain enters `ERROR` and requests emergency worker exit;
2. the provider masks device interrupts and begins fail-stop quiesce;
3. after the bounded quiesce or timeout, the provider requests reset;
4. DMA and MMIO mappings are invalidated;
5. every worker reaches a terminal state and every CPU returns to Linux;
6. the device is released in a deterministic reset state if provider reset
   succeeds, or in a provider-reported failed state if reset fails.

CPU reattachment is not published as complete until the device can no longer
issue DMA into an accelerator region. A provider reset failure is a terminal
domain failure, not a reason to leave CPUs in accelerator mode.

## ABI 26 extension

ABI 26 uses new commands and argument objects beginning after the existing
ABI 25 command range. It does not alter ABI 23, ABI 24, ABI 25, legacy shared
mapping layouts, or existing command encodings.

The command families are:

* device capability query;
* device attach and detach;
* fixed DMA map and unmap;
* fixed MMIO map and unmap;
* device status and mapping-table query.

All new objects use fixed-width fields, opaque kernel handles, or descriptor
numbers. They contain no persistent userspace pointers and no raw physical
addresses. Every flags and reserved field must be zero unless a later
experimental revision defines and documents it.

The exact first-cut command numbers, structure layouts, state values, and error
policy are specified in `phase11-abi26-contract.md`, added to
`include/uapi/linux/cpu_accel.h`, and documented in `cpu-accel-uapi`. The
mock-provider validation plan must still be expanded before the ioctl handlers
are implemented. ABI 26 must fail clearly when requested on a kernel that
supports only ABI 25.

## Admission checks

Device attachment fails before CPU admission when any of the following is
true:

* the domain is not idle;
* the caller lacks the required privilege;
* the device is already attached to another domain;
* the domain already has a device;
* the device cannot be bound to a suitable IOMMU context;
* the IOMMU cannot represent every requested mapping;
* the device requires unsupported dynamic mapping, ATS, PRI, or peer-to-peer
  DMA;
* required BARs cannot be safely mapped to user mode;
* required interrupts cannot be masked or kept away from owned CPUs;
* provider quiesce or reset is unavailable;
* the selected device is boot-critical or otherwise excluded by policy;
* the device NUMA topology is incompatible with the domain;
* a fixed mapping overlaps, overflows, or violates alignment rules;
* the manager does not hold the required provider file descriptors.

The first implementation should prefer a dedicated test PCI function with a
documented poll-only mailbox and DMA scratchpad. It must not use a boot disk,
root-complex resource, management controller, or production NIC.

## Validation matrix

Phase 11 is complete only when every gate below passes on the target host.
The first executable milestone is the mock-provider matrix; the physical VFIO
and IOMMUFD rows are environment-gated and must identify the exact device,
kernel, firmware, BIOS settings, IOMMU mode, CPU set, and artifact location.

| ID | Class | Scenario | Required result |
|---|---|---|---|
| P11-ABI-01 | Compatibility | ABI 23, 24, and 25 clients on an ABI 26 kernel | Every pre-existing compatibility gate passes; device commands are invisible to old clients. |
| P11-ABI-02 | Negative ABI | Unknown command, flag, reserved field, handle, or version | Fails with the documented error; no state changes. |
| P11-ABI-03 | State machine | Device operation while domain is active, failed, or terminal | Rejected before any provider operation; domain state remains unchanged. |
| P11-DEV-01 | Mock provider | Attach, map, activate, stop, detach | One successful domain transaction; all workers terminal and all CPUs return to Linux. |
| P11-DEV-02 | Exclusive ownership | Attach the same device to two domains, or two devices to one domain | Second request fails; first domain remains valid. |
| P11-DEV-03 | Provider failure | Failure injection at every lifecycle operation | Domain enters `ERROR`; rollback is complete or provider failure is terminal and explicit. |
| P11-DMA-01 | Static mapping | Map valid regions with each supported direction | Mapping table reports exact IOVA, length, permissions, epoch, and owner views. |
| P11-DMA-02 | Negative mapping | Overlap, misalignment, zero size, overflow, invalid region, or unsupported permission | Fails during admission; no partial mapping remains. |
| P11-DMA-03 | Isolation | Test-device DMA to unmapped IOVA and beyond a mapped extent | IOMMU blocks the transaction; domain fails stop-safe; no accelerator memory outside the extent is modified. |
| P11-DMA-04 | Immutability | Map, unmap, resize, or remap while active | Rejected; mapping epoch and active worker state remain unchanged. |
| P11-MMIO-01 | BAR mapping | Fixed-width read and write to every exposed BAR extent | Values match provider expectations; mapping is non-executable and correctly cached. |
| P11-MMIO-02 | Access control | Read or write one byte outside each mapped extent | Worker receives a contained fault; domain fails stop-safe; CPU returns to Linux. |
| P11-MMIO-03 | Negative BAR | Unsupported BAR, offset, size, cache mode, overlap, or executable request | Fails during admission; no sealed mapping is installed. |
| P11-IRQ-01 | Interrupt policy | Attempt to route a device vector to an owned CPU; the current mock uses synthetic affinity admission | Admission or activation fails before worker entry. |
| P11-IRQ-02 | Masking | Device event while domain is active; the current mock uses control-plane synthetic event signaling | No device IRQ executes on an owned CPU; owner IRQ and interrupt counters remain zero. |
| P11-LIFE-01 | Rollback | Failure after DMA map, MMIO map, interrupt mask, or CPU admission | Entire domain rolls back or fails terminal; no mixed Linux/accelerator state is observable. |
| P11-LIFE-02 | Normal quiesce | Device has in-flight DMA during cooperative stop | Bounded quiet condition completes; mappings are removed only after quiesce. |
| P11-LIFE-03 | Forced recovery | Worker fault while device is busy | Emergency exit, mask, bounded quiesce timeout, reset, unmap, and Linux reattachment all complete without host reboot. |
| P11-LIFE-04 | Manager death | Companion exits while device domain is active | Existing release path fails the domain; device and CPUs reach deterministic terminal state. |
| P11-LIFE-05 | Descriptor lifecycle | Close or pass provider descriptors during preparation or active run | Reference ownership remains correct; no use-after-free or premature release. |
| P11-FAULT-01 | Device timeout | Provider never reaches quiet state | Bounded timeout, fail-stop, reset path, and explicit terminal result occur. |
| P11-FAULT-02 | Reset failure | Provider reset returns failure | Domain is terminal failed; no CPU remains active; device failure is reported without claiming success. |
| P11-FAULT-03 | Concurrent failure | Worker fault and provider failure overlap | One deterministic terminal record and cleanup order; no double unmap, double reset, or CPU leak. |
| P11-PERF-01 | Baseline | Four-CPU `user-oslat` with attached mock device and mappings | No device ioctl, IRQ, dynamic mapping, or context switch on active path; tails do not exceed the declared review threshold. |
| P11-PERF-02 | Physical smoke | Poll-only MMIO and DMA scratch workload on target device | Functional result and checksums pass; no owner IRQ, migration, escape, or host reboot. |
| P11-PERF-03 | Soak | Environment-gated duration ladder agreed before the run | Tool exits successfully; checksums pass; module refcount returns to zero; no new accelerator runtime error. |
| P11-REG-01 | Regression | Phase 9 and Phase 10 gates | All existing ABI, SMP, queue, rollback, and forced-stop gates still pass. |
| P11-DOC-01 | Documentation | UAPI, SDK, architecture, and Phase 11 guides build and agree | No undocumented command, state, error, or claimed validation result. |

The mock-provider matrix must pass before any physical-device work is used as
evidence. A physical-device result without the complete mapping, fault,
interrupt, rollback, and regression matrix is only a smoke test and must not be
described as Phase 11 completion.

Current mock-provider evidence closes `P11-IRQ-01` and `P11-IRQ-02` for
synthetic vector-affinity admission and synthetic active events, `P11-LIFE-01`
for a deterministic worker-admission rollback after mock-device activation
with one live DMA mapping and one live MMIO mapping per worker, and
`P11-LIFE-02` for normal control-plane quiesce before unmap with synthetic
mock-provider DMA-busy state. `P11-LIFE-03` is also closed for synthetic
forced-recovery control-plane ordering: a worker escape while the mock device
is synthetically busy leads to interrupt masking, begin quiesce, reset, DMA
unmap, per-worker MMIO unmap, terminal `ESCAPED` state, Linux-mode workers,
and an attached device with zero mappings. Worker escape supplies the fault;
the bounded synthetic busy interval is not a hardware timeout. `P11-LIFE-04`
is closed for mock control-plane manager death: killing the manager while a
two-worker kernel domain and an attached MMIO-only mock device are active leads
to cooperative worker terminalization, normal provider quiesce, MMIO unmap,
device-epoch release, Linux mode, and a clean module. Physical interrupt
device-epoch release, Linux mode, and a clean module. `P11-LIFE-05` is closed
for mock descriptor ownership: the provider takes file references at attach,
the manager may close one descriptor after preparation, another descriptor may
be transferred with `SCM_RIGHTS`, the domain may remain active after the
manager closes its remaining reference, and release drops the provider-owned
references. Physical interrupt routing and masking policy, real event delivery,
and all physical-device gates remain open. `P11-PERF-01` is closed for the
mock-device baseline only; `P11-PERF-02` and `P11-PERF-03` remain open.
`P11-FAULT-01` is closed for the synthetic mock-provider timeout:
forced recovery masks the never-quiet mock device, waits a bounded test-only
interval, records `-ETIMEDOUT`, resets the provider, invalidates DMA and MMIO
mappings, returns both workers to Linux, and leaves an explicit terminal
`ERROR` result. This does not measure or validate a hardware timeout.
`P11-FAULT-02` is closed for the synthetic mock-provider reset-failure model:
when provider reset returns an error, failed-terminal cleanup invalidates DMA
and MMIO mappings, records terminal `ERROR` with the provider result, returns
both workers to Linux, and leaves the device explicitly failed rather than
claiming successful recovery. This does not validate reset behavior on a
physical provider.
`P11-FAULT-03` is closed for the synthetic mock-provider overlap model: one
worker escapes while forced recovery is in progress, DMA unmap fails, cleanup
records one terminal `ERROR` with the provider result, one reset, one DMA-unmap
attempt, and the observed mask/quiesce/reset/MMIO order, while retaining the
failed DMA mapping explicitly and removing both MMIO mappings. This does not
validate concurrent failure behavior of a physical provider.
`P11-REG-01` is closed for the current branch: the ABI-aware legacy lifecycle
path passes the Phase 9 gate at ABI 24, and the controller-pinned lifecycle
harness passes the Phase 10 SMP gate. This regression evidence does not close
any physical-device gate.

## Implementation order

1. Freeze this design and enumerate exact ABI 26 objects and errors.
2. Add the ABI and SDK contract with the in-kernel mock provider.
3. Implement immutable mapping tables, admission validation, and negative
   tests.
4. Implement transactional attach, activation, stop, detach, and manager-death
   release.
5. Add provider fault injection and the full mock-provider matrix.
6. Design and review the VFIO/IOMMUFD adapter with the relevant maintainers
   using `phase11-vfio-iommufd-adapter-design.md`.
7. Implement the adapter and repeat the matrix on a dedicated test device.
8. Run the physical-device smoke, environment-gated soak, and all regression
   gates.
9. Record exact evidence and remaining external-review obligations.

## Definition of done

Phase 11 is complete when the static device model passes the full mock and
physical-device validation matrix, preserves ABI 23 through ABI 25 behavior,
and leaves no device or CPU in an ambiguous ownership state after normal stop,
manager death, device timeout, DMA fault, MMIO fault, or reset failure. The
work must also document every unsupported device feature and the unresolved
external maintainer-review requirements.
