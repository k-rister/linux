# Phase 11 VFIO admission validation

## Scope

This record documents the first successful physical VFIO/IOMMUFD admission
test for the ABI 26 cpu-accel provider and the follow-on negative-state
validation. It covers the AMD Starship/Matisse dummy function, VFIO
device-cdev acquisition, IOMMUFD binding, provider attachment,
zero-capability reporting, detachment, descriptor and context rejection, and
duplicate-attachment rejection. It also verifies unsupported-device rejection,
the singleton-manager exclusivity gate, and a reversible current-boot
repeatability run.

This is not a claim that Phase 11 is complete. The full matrix in
`phase11-vfio-iommufd-adapter-design.md` still requires real DMA and MMIO
behavior, interrupts, quiesce/reset faults, and an active dataplane.

## Candidate

- Host: Simon (`192.168.12.219`)
- Branch: `codex/accelerator-v7.3-rebase`
- Source base: `9df7fe1cbee3` plus the harness expansions in this record
- Kernel release: `7.3.0-accel-phase11-vfio-3`
- BLS entry: `accel-phase11-vfio-3`
- Target: `0000:2e:00.0`, AMD `1022:148a`, IOMMU group 30
- Boot method: direct `saved_entry=accel-phase11-vfio-3`

| Artifact | SHA-256 |
|---|---|
| Kernel image | `c44fecc72efeb381de9847ef31c58fef4024fd2837408640a12a62993ab1a143` |
| Initramfs | `0000eb3874bbf7da499acc182e0f3ff375a738b6595411a71f1e2ad51b3997a4` |
| Kernel config | `c0d23c40c3add2a26af57ae5d6c1255cd6e9bf7f4ea35035069f2d0875543dd4` |
| `test-vfio-admission` | `a042bc97d7aad0234e8e4e0ad2101a7db08e53ea2fa94e56431371b8d44fd4a2` |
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

## Negative-state and exclusivity result

The expanded harness ran with:

```sh
CPU_ACCEL_VFIO_CDEV=/dev/vfio/devices/vfio0 \
CPU_ACCEL_IOMMUFD_DEVICE=/dev/iommu \
CPU_ACCEL_VFIO_GROUP=/dev/vfio/30 \
./test-vfio-admission
```

VFIO makes a legacy group fd and a device cdev mutually exclusive within the
same IOMMU group. The harness therefore tests a genuine group descriptor
before opening the device cdev, then closes the group and acquires the cdev
for the remaining tests.

| Negative gate | Result |
|---|---|
| VFIO group descriptor rejected with `EBADFD` | Pass |
| Non-VFIO descriptor rejected with `EBADFD` | Pass |
| Stale descriptor rejected with `EBADF` | Pass |
| Mismatched IOMMUFD context rejected with `EXDEV` | Pass |
| Duplicate VFIO attachment rejected with `EBUSY` | Pass |
| Unsupported VFIO device rejected with `EOPNOTSUPP` | Pass |
| Second manager process rejected by singleton `/dev/cpu_accel` open with `EBUSY` | Pass |
| Failed attachment attempts left the manager unattached | Pass |
| Duplicate-attachment failure preserved admission capabilities | Pass |
| Harness output `ADMISSION_EXCLUSIVE=PASS` | Pass |
| Harness output `ADMISSION_WRONG_CDEV=PASS` | Pass |
| Harness output `ADMISSION_NEGATIVE=PASS` | Pass |

The unsupported-device path used AMD `1022:1485` at `0000:2a:00.0` as the
wrong device cdev and restored that endpoint to its original unbound state.
Canonical remote evidence is retained at:

- `/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-negative-r3.log`
  (`db560f8c8f9df478846ef9d511ca17e955d76ee1991fd257e2f78663d2aafe2b`)
- `/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-exclusive-r3.log`
  (`feab7843093966efb6dd68fc0b714d2de8ffc8e28eef08312cf37faf9dabb455`)
- `/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-wrong-cdev-r3.log`
  (`acfafe37d35af1d0f4bd92cf1da1f126eaef0bd9d2a332569081118adaa1de7b`)

## Current-boot repeatability

On 2026-12-13, Simon was still running the original
`7.3.0-accel-phase11-vfio-3` kernel and the documented artifact hashes. The
run began with the AMD `1022:148a` function unbound, driver override clear,
no VFIO nodes, and `cpu_accel` refcount zero.

The reversible procedure set the driver override to `vfio-pci`, bound
`0000:2e:00.0`, acquired `/dev/vfio/30` and
`/dev/vfio/devices/vfio0`, and ran the expanded harness. It then unbound the
function, cleared the driver override, and rechecked the final state.

| Current-boot gate | Result |
|---|---|
| `CPU_ACCEL_REFCNT_BEFORE_TEST=0` and `CPU_ACCEL_REFCNT_AFTER_TEST=0` | Pass |
| `ADMISSION_EXCLUSIVE=PASS` and `ADMISSION_NEGATIVE=PASS` | Pass |
| Post-run driver returned to `none` and override to `(null)` | Pass |
| `/dev/vfio/30` and `/dev/vfio/devices/vfio0` removed | Pass |
| Post-run `cpu_accel` refcount zero | Pass |
| No new `vfio-pci 0000:2e:00.0` or `cpu_accel` reset, error, or failure message | Pass |

Canonical remote evidence is retained at
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-current-boot-r4.log`
(`512f95e228611618149b617be0d007d398ed5533592a5d99489f73b7f9d43ce1`). This
repeatability check closes only the descriptor/context/exclusivity subset for
the current boot; it does not add a DMA, MMIO, interrupt, reset, active
dataplane, or full-device claim.

## Local validation

| Gate | Result |
|---|---|
| Incremental kernel and module build with Simon's known-good config | Pass |
| Focused `test-vfio-admission` build | Pass |
| `git diff --check` | Pass |
| Strict checkpatch on `test-vfio-admission.c` | Pass |
| Accelerator Sphinx documentation build | Pass |

This validation is research-prototype evidence only. It does not represent an
upstream-ready VFIO subsystem change and does not substitute for the full
physical-device validation matrix.
