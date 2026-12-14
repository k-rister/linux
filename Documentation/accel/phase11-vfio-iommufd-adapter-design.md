# CPU accelerator Phase 11 VFIO/IOMMUFD adapter design

Date: 2026-12-08
Branch: `codex/accelerator-v7.3-rebase`
Status: research prototype; core validation-only adapter and admission-only
	dummy-function profile implemented; software gates pass; full device
	profile and physical matrix remain pending; upstream review is
	intentionally bypassed

## Objective

Define the boundary between the ABI 26 cpu-accel device model and the first
physical provider: a VFIO device cdev bound to an IOMMUFD context. The adapter
must preserve Linux ownership of the PCI/IOMMU subsystem, expose only fixed
poll-only DMA and MMIO access to a sealed accelerator domain, and fail
deterministically when descriptor identity, IOMMU isolation, interrupt policy,
quiesce, reset, or mapping validation cannot be guaranteed.

This document records the prototype boundary and implementation status. It is
not a claim that VFIO, IOMMUFD, physical-device, or active-dataplane support is
complete.

## Research-prototype decision

On 2026-12-08 the project owner chose to treat this branch as a research
prototype and to bypass upstream maintainer review as a gate. No upstream
submission is planned at this time.

That decision does not weaken the in-tree safety boundary. The prototype still
must reject non-device descriptors, mismatched IOMMUFD contexts, unsafe DMA
directions, and mappings whose backing pages do not match the selected
cpu-accel region. It must also keep MMIO, interrupt masking, quiesce, reset,
and active-dataplane support disabled until explicit implementations exist.
The current adapter additionally permits only one cpu-accel attachment per
VFIO device.

## Non-goals

The first adapter does not:

* turn every VFIO device into a cpu-accel provider;
* bypass VFIO, IOMMUFD, PCI, IRQ, or architecture-maintainer ownership;
* support dynamic mappings, interrupts on owned CPUs, migration, or SR-IOV;
* accept userspace pointers, physical addresses, or unvalidated BAR addresses;
* use a boot-critical, storage, management, or production-network device;
* expose MMIO before the sealed-page-table backend can install an uncached,
  non-executable, access-checked mapping.

## Descriptor and ownership model

The companion opens a VFIO device cdev, creates or selects an IOMMUFD context,
and passes both descriptors to `CPU_ACCEL_IOC_DEVICE_ATTACH`. The adapter
takes file references with `fget()` and retains them until provider release.
The descriptors may be closed by the companion after attach; the kernel
references keep the VFIO cdev and IOMMUFD context alive.

Attach must:

1. require a VFIO device cdev, not a group or container file;
2. reject the no-IOMMU and unsafe-emulation profiles;
3. acquire a `struct vfio_device` through a VFIO-core helper;
4. acquire the IOMMUFD context with `iommufd_ctx_from_fd()`;
5. verify that the device is already bound to that same context using the
   existing VFIO/IOMMUFD identity helpers;
6. verify the device can be represented by the selected cpu-accel profile;
7. record the device identity, NUMA topology, IOMMU group, and descriptor
   lifecycle for diagnostics without exposing raw physical addresses.

VFIO currently keeps `vfio_device_from_file()` and `vfio_device_fops` private.
A new exported VFIO helper is therefore required. It must validate the file
operation, acquire the device registration under the VFIO locking rules, and
provide a symmetric put operation. This helper needs review by the VFIO
maintainers before implementation.

The prototype implements this helper as `vfio_device_get_from_file()`. The
caller supplies the file reference; the helper validates the VFIO device-cdev
file operation and private data, then acquires a registration reference. A
module-global registry keyed by `struct vfio_device *` makes a second
cpu-accel attachment to the same device fail with `-EBUSY` while the original
attachment remains valid.

## Fixed DMA model

The ABI 26 `DEVICE_DMA_MAP` operation must remain a kernel-authorized
transition from a cpu-accel workload region to one fixed IOVA extent. The
adapter must not trust a userspace-created mapping merely because the manager
supplied an IOVA.

The preferred design is a new IOMMUFD kernel API that installs a mapping from
the pages already owned and pinned by cpu-accel into the IOAS used by the
selected VFIO device. It must:

* consume cpu-accel's `struct page *` array, not userspace addresses;
* enforce page alignment, length, direction, and IOVA constraints;
* reserve the complete extent without merging into an unrelated mapping;
* make the mapping immutable while the cpu-accel domain is active;
* return a mapping identity that can be removed exactly once;
* fail without partial state when the IOMMU cannot represent the request.

An alternative is to require the companion to create the IOAS mapping through
the IOMMUFD UAPI before calling cpu-accel. That design would need an ABI
semantic change because `DEVICE_DMA_MAP` would validate an existing mapping
rather than create one. It would also need a stronger kernel check that the
mapping resolves to exactly the selected cpu-accel region pages. This
alternative is not preferred because it widens the manager's authority over
the device address space.

The IOMMUFD maintainers must decide whether the preferred kernel API is
acceptable or whether the validation-only model is required. Either decision
must be reflected in the ABI documentation before implementation.

For this research prototype, the validation-only alternative is selected. The
companion creates the IOAS mapping through the IOMMUFD UAPI. cpu-accel uses
`vfio_pin_pages()` to pin the mapped pages and compares them page-for-page
with the vmalloc pages backing the selected cpu-accel region. The mapping is
accepted only if every page matches.

This intentionally accepts the wider manager authority described above in
exchange for using existing exported VFIO and IOMMUFD APIs and avoiding a new
IOMMUFD kernel mapping API. It is a research-prototype tradeoff, not an
upstream-ready design.

The prototype checks page alignment, region size, direction, the one-GiB
capability limit, and the exact address-space end before pinning. Pinning is
chunked, and a partial admission failure unpins exactly the successful prefix.

## Device control profile

Generic VFIO device operations do not define cpu-accel's semantic contract for
masking every dataplane interrupt, reaching a bounded quiet point, or resetting
the function. Calling VFIO UAPI ioctls from inside the kernel is not an
acceptable adapter design.

The first physical provider must therefore select an explicit device profile.
A profile is allowed only when:

* its device-specific control path can mask all dataplane interrupts;
* its poll-only mailbox or scratchpad has a documented quiet condition;
* its reset path can be issued from the Linux control CPU with bounded
  completion or a bounded failure result;
* its BAR extents, cache modes, and access sizes are known;
* its DMA direction and IOMMU requirements are compatible with the fixed map;
* it is a dedicated test function and is excluded from boot and production
  service.

The initial candidate should be a dedicated PCI test function with a
documented DMA scratchpad and poll-only mailbox. A production NIC must not be
used for the first adapter even if its VFIO driver can be opened.

`tools/cpu_accel/test-vfio-endpoint-preflight.sh` provides a read-only generic
safety check for a future candidate. The operator must declare the exact
`CPU_ACCEL_ENDPOINT_IDS` vendor/device profile in canonical lowercase hex
format, such as `8086:1563`, and may also require the exact subsystem
identity with `CPU_ACCEL_ENDPOINT_SUBSYSTEM_IDS` and exact class with
`CPU_ACCEL_ENDPOINT_CLASS`. The script verifies that the
declared function is not in an excluded boot, network, display, bridge, or
serial-bus class, occupies a single-device IOMMU group, is bound to
`vfio-pci`, has a page-aligned memory BAR of the requested size, has no MSI
IRQs unless MSI/MSI-X masking is available, advertises no SR-IOV virtual
functions, and exposes a reset method. It does not validate device-specific
mailbox, scratchpad, DMA, quiesce, reset semantics, or the absence of a
production service; those remain requirements of the profile implementation
and its evidence.

The current physical validation is intentionally limited to negative cases.
Simon's AMD dummy function binds to `vfio-pci` and is rejected for having no
page-aligned memory BAR; its driver state is restored afterward. The X550
function with identity `8086:1563` remains bound to `ixgbe` and is rejected as
network-class hardware before any binding operation. Neither result is a
generic preflight pass, active MMIO/DMA evidence, or a full-device-runtime
result.

Simon's current inventory has no suitable full-device candidate. The reserved
SPP functions have no memory BAR, and one also shares an IOMMU group with
multiple functions. The CCP function has a BAR, MSI-X, and FLR but is already
owned by the production cryptographic-coprocessor driver. The on-board audio
function has a BAR but no reset method and is in use. A dedicated test
function must therefore be installed or selected before full-device work.

An AMD/Xilinx AC701 has been ordered as the first dedicated full-device
endpoint. It is a programmable FPGA board, so its usable PCIe identity is
defined by a custom image rather than assumed from a board database. The
preparation contract, minimal register map, and hardware validation matrix
are recorded in `phase11-ac701-endpoint-plan.md`; the reproducible build and
manifest requirements are recorded in `phase11-ac701-fpga-build-spec.md`. No
AC701 image has been programmed or validated yet.

### Admission-only AMD dummy-function profile

The first executable profile is intentionally narrower than the target
device profile. It accepts only the AMD Starship/Matisse PCIe dummy function
(`1022:148a`), verifies that it is a PCI device with no standard or ROM BAR
and no MSI or MSI-X capability, and advertises no DMA mappings, MMIO mappings,
or control-plane operations. Simon's `2e:00.0` instance is isolated in IOMMU
group 30 and is suitable only for descriptor, context, and exclusive-ownership
validation.

This dummy function is not resettable: FLR never becomes ready and secondary
bus reset leaves configuration-space accesses unreliable. The PCI quirk for
`1022:148a` therefore disables both reset methods. That is acceptable only for
this admission-only function because it has no MMIO, DMA, MSI, or MSI-X
resources to clean up; a device with any of those resources must remain
resettable.

This profile is not a substitute for the required DMA scratchpad and poll-only
mailbox. Active-domain admission remains unsupported until a device with those
properties is selected and implemented.

The admission harness is `tools/cpu_accel/test-vfio-admission`. The operator
supplies the VFIO device-cdev path in `CPU_ACCEL_VFIO_CDEV` and optionally the
IOMMUFD device path in `CPU_ACCEL_IOMMUFD_DEVICE` (default: `/dev/iommu`). The
harness binds the cdev to a fresh IOMMUFD context, attaches it through ABI 26,
verifies the zero-capability admission profile, and detaches it.

The profile can be implemented either as a cpu-accel-side device-specific
backend or as a reviewed VFIO device-operation extension. The choice is an
open review question; silently treating `vfio_pci` reset or IRQ ioctls as a
generic cpu-accel lifecycle is not acceptable.

## MMIO exposure

MMIO admission remains blocked until the provider can return safe,
page-aligned physical extents and the x86 backend can install them in the
sealed worker page tables. The mapping must be:

* non-executable;
* uncached or otherwise architecture-correct for the advertised access type;
* bounded exactly to the provider-validated extent;
* absent from the manager's active address space;
* immutable while the domain is active;
* removable only after all workers are terminal and device quiesce or reset
  has completed.

The adapter must not use a VFIO userspace VMA as an implicit authority. The
provider and architecture backend need an explicit PFN-or-physical-range
contract that preserves VFIO ownership and avoids mapping an arbitrary
userspace-supplied address.

## Lifecycle

The adapter follows the already implemented provider ordering:

1. validate descriptors, device profile, NUMA topology, and IOMMU context;
2. create fixed DMA mappings and admit MMIO only after the backend contract
   is implemented;
3. install worker-visible mappings before worker join;
4. mask interrupts before CPU activation;
5. on normal completion, begin quiesce, mask interrupts, end quiesce, unmap
   all live mappings, and return an unmapped device to `ATTACHED`;
6. on failure, mask interrupts, begin fail-stop quiesce, reset, then attempt
   unmap while preserving `FAILED` state and the first provider error;
7. release VFIO and IOMMUFD file references only after the cpu-accel
   attachment is terminal and no worker remains active.

Descriptor release must be idempotent under manager death, worker failure,
provider failure, and module teardown. The existing cpu-accel file-release
fail-stop path is the owner of last resort.

The first research-prototype implementation returns `-EOPNOTSUPP` for
interrupt masking, quiesce, and reset. Domain activation therefore cannot
succeed with this provider until a device-specific control profile supplies
those operations.

## Prototype implementation status

The core adapter is implemented and covered by software gates:

* VFIO device-cdev acquisition and registration release;
* IOMMUFD context acquisition and same-context validation;
* one-attachment-per-VFIO-device enforcement;
* an admission-only exact-device profile for the AMD `1022:148a` dummy
  function;
* physical admission, negative-state, singleton-manager exclusivity, and
  unsupported-device rejection tests on Simon's AMD `1022:148a` and
  `1022:1485` functions;
* validation-only fixed-DMA admission with page-for-page region comparison;
* generic mapping immutability while the domain is not idle;
* strict checkpatch, focused userspace tool builds, `W=1` object builds, and a
  full module build including modpost.

The remaining gaps are deliberate:

* no full device profile with DMA, MMIO, and control operations has been
  selected or validated;
* interrupt, quiesce, reset, MMIO, and active-dataplane operations remain
  unsupported;
* the full physical-device validation matrix has not been run; admission
  smoke, the tested negative-state subset, singleton-manager exclusivity, and
  unsupported-device rejection have passed;
* the exported VFIO helper and wider manager-authority model are not
  upstream-ready without subsystem review. This research prototype intentionally
  does not use maintainer review as a completion gate.

## Validation matrix

| ID | Class | Scenario | Required result |
|---|---|---|---|
| P11-VFIO-00 | Admission profile | AMD `1022:148a` dummy function and any other VFIO device | Exact dummy function attaches; unsupported devices fail without state changes; no DMA, MMIO, or control capability is advertised. |
| P11-VFIO-01 | Descriptor identity | Group/container file, wrong cdev, stale fd, closed fd, or non-VFIO fd | Attach fails without state changes or leaked references. |
| P11-VFIO-02 | Context identity | Device cdev bound to a different IOMMUFD context | Attach fails; no IOAS or profile state is installed. |
| P11-VFIO-03 | Exclusive ownership | Reopen or attach the same cdev to a second domain | Second attach fails; first attachment remains valid. |
| P11-VFIO-04 | DMA admission | Map each supported direction and maximum tested extent | Exact IOVA, length, direction, and region identity are recorded. |
| P11-VFIO-05 | DMA isolation | Device access to unmapped IOVA or beyond a mapped extent | IOMMU blocks the access; domain fails stop-safe; no unrelated memory is modified. |
| P11-VFIO-06 | Mapping immutability | Map, unmap, or replace while the domain is active | Rejected before any provider or IOMMU state change. |
| P11-VFIO-07 | Interrupt policy | Any dataplane vector targeted at an owned CPU or not maskable | Admission or activation fails before worker entry. |
| P11-VFIO-08 | Quiesce/reset | Normal stop, worker fault, timeout, reset failure, and manager death | Existing cpu-accel terminal ordering is preserved; no CPU or descriptor leak. |
| P11-VFIO-09 | MMIO exposure | Fixed-width accesses inside and just outside each BAR extent | Correct access succeeds; outside access is contained and terminal. |
| P11-VFIO-10 | Active dataplane | Poll-only DMA/MMIO scratch workload | No ioctl, IRQ, dynamic map, migration, or context switch on the active path. |
| P11-VFIO-11 | Regression | ABI 23, ABI 24, ABI 25, mock provider, and SMP gates | All prior gates pass without a physical device attached. |

The physical rows must identify the exact device, firmware, BIOS/IOMMU mode,
kernel, CPU set, artifact hashes, and remote evidence path. A single smoke run
does not satisfy Phase 11.

## Review questions

The original design asked for explicit maintainer review before code. That
gate is now bypassed for this research prototype, but the questions remain
open engineering questions:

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
6. Which dedicated test device should be used for the first environment-gated
   matrix?

No adapter code should be considered upstream-ready until these questions are
answered and the ABI documentation agrees with the chosen mapping-creation
model.
