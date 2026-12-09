# Phase 11 VFIO admission validation

## Scope

This record documents the first successful physical VFIO/IOMMUFD admission
test for the ABI 26 cpu-accel provider. It covers the AMD
Starship/Matisse dummy function, VFIO device-cdev acquisition, IOMMUFD
binding, provider attachment, zero-capability reporting, and detachment.

This is not a claim that Phase 11 is complete. The full matrix in
`phase11-vfio-iommufd-adapter-design.md` still requires descriptor identity,
context identity, exclusive ownership, real DMA and MMIO behavior, interrupts,
quiesce/reset faults, and an active dataplane.

## Candidate

- Host: Simon (`192.168.12.219`)
- Branch: `codex/accelerator-v7.3-rebase`
- Source commit: `0396c6b8ef11` plus the uncommitted reset quirk
- Kernel release: `7.3.0-accel-phase11-vfio-3`
- BLS entry: `accel-phase11-vfio-3`
- Target: `0000:2e:00.0`, AMD `1022:148a`, IOMMU group 30
- Boot method: direct `saved_entry=accel-phase11-vfio-3`

| Artifact | SHA-256 |
|---|---|
| Kernel image | `c44fecc72efeb381de9847ef31c58fef4024fd2837408640a12a62993ab1a143` |
| Initramfs | `0000eb3874bbf7da499acc182e0f3ff375a738b6595411a71f1e2ad51b3997a4` |
| Kernel config | `c0d23c40c3add2a26af57ae5d6c1255cd6e9bf7f4ea35035069f2d0875543dd4` |
| `test-vfio-admission` | `fd79c26e25853bcecc1a8a5f7aa661fa327cb93cf0232c81c3fc07864129032a` |
| `cpu_accel.ko` | `77a8a65a1a0a67fc828a7389f9553489a10fb368188a047d1f81245b21500934` |

The initramfs is a host-only XZ image with non-root-boot dracut modules
omitted. It retains the NVMe, device-mapper, LVM, XFS, resume, systemd, and
microcode modules needed by Simon.

## Reset diagnosis

The first VFIO candidate bound `1022:148a` to `vfio-pci` and then hung in
`VFIO_DEVICE_BIND_IOMMUFD`. The device never became ready after FLR or
secondary-bus reset. A kernel SysRq-L capture showed the task in
`pci_restore_ltr_state()` walking unreliable configuration space after the
failed reset.

The `1022:148a` dummy function therefore now sets both
`PCI_DEV_FLAGS_NO_FLR_RESET` and `PCI_DEV_FLAGS_NO_BUS_RESET`. This is safe
for the admission-only profile because the function has no standard or ROM
BAR, MSI, or MSI-X resources to reset. A function with any of those resources
must remain resettable.

## Runtime result

| Gate | Result |
|---|---|
| Simon booted `7.3.0-accel-phase11-vfio-3` | Pass |
| `1022:148a` remained in IOMMU group 30 and bound to `vfio-pci` | Pass |
| No reset method was exposed for `1022:148a` | Pass |
| VFIO cdev `/dev/vfio/devices/vfio0` opened and bound to IOMMUFD | Pass |
| ABI 26 provider attachment, zero-capability check, and detach | Pass |
| `cpu_accel`, `vfio_pci`, `vfio`, and `iommufd` loaded | Pass |
| No `vfio-pci 0000:2e:00.0` reset message in the candidate kernel log | Pass |

The postboot harness completed with `ADMISSION_RESULT=PASS`. Canonical remote
evidence is retained at:

- `/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-r3.log`
  (`aa3e81532c07243342780a0d6b2b62c77fe51cf8c92a06fafe303c166f8ee01e`)
- `/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/environment-r3.log`
  (`c69c8bd3493fc6a875a0683d5d7acab579783e84eedbca1112a968c36a27f9ca`)

## Local validation

| Gate | Result |
|---|---|
| Incremental kernel and module build with Simon's known-good config | Pass |
| Focused `test-vfio-admission` build | Pass |
| `git diff --check` | Pass |

This validation is research-prototype evidence only. It does not represent an
upstream-ready VFIO subsystem change and does not substitute for the full
physical-device validation matrix.
