# CPU accelerator Phase 11 AC701 FPGA build specification

Date: 2026-12-14
Branch: `codex/accelerator-v7.3-rebase`
Status: preparation specification; the AC701 board has been ordered but the
FPGA image has not yet been built, programmed, or validated.

This document defines the reproducible build and artifact requirements for the
first Phase 11 full-device endpoint. It does not claim that an AC701 bitstream
exists, that physical BARs or DMA work, or that Phase 11 is complete.

## Deliverables

A complete build must produce:

* one bitstream for the AC701;
* one machine-readable endpoint manifest;
* a source revision identifier and repository URL;
* a build log;
* a bitstream hash;
* a manifest hash;
* a toolchain identifier and version;
* a command that reproduces the bitstream from the source revision.

The manifest is authoritative for identity, resource shape, timing limits, and
validation commands. The bitstream is authoritative for the implemented
behavior; the manifest cannot substitute for hardware validation.

## Reproducibility

The build must:

* pin an exact FPGA part number;
* pin the build tool and version;
* record the source commit and repository;
* record the host operating system and toolchain environment;
* record the build date;
* produce a deterministic bitstream when rebuilt from the same source and
  toolchain;
* record the SHA-256 hashes of the bitstream, build log, and manifest;
* not depend on network access after the source and toolchain are installed;
* not modify the repository outside the declared build-output directory.

The build must not claim to support any endpoint identity that is not recorded
in the manifest. If the AC701 image changes its vendor/device ID, subsystem
ID, class code, BAR size, DMA limit, or reset behavior, a new manifest version
must be produced.

## Identity and resource contract

The manifest must record:

* PCI vendor ID;
* PCI device ID;
* subsystem vendor ID;
* subsystem device ID;
* class code;
* BAR0 size;
* BAR0 prefetchability;
* maximum PCIe link width and speed generation;
* maximum DMA transfer length;
* maximum outstanding DMA commands;
* supported DMA directions;
* command timeout;
* polling interval;
* reset method and timeout;
* interrupt mode and maskability on the active dataplane path;
* dedicated-function, no-SR-IOV, single-IOMMU-group, and
  no-production-service requirements.

The first custom image must expose one 4-KiB BAR and support one 4-KiB DMA
round trip. It must complete or fail every command within 100 milliseconds,
poll at most once per millisecond, and support either FLR or a register-based
reset with bounded failure. MSI/MSI-X is allowed only if every vector is
maskable and remains masked during the active dataplane path; otherwise the
endpoint must be poll-only.

The exact register offsets and semantics are normative in
`phase11-ac701-endpoint-plan.md` and are mirrored in the manifest schema below.

## Manifest schema

The canonical schema is:

```text
tools/cpu_accel/ac701-endpoint-manifest.schema.json
```

An illustrative, schema-valid example is:

```text
tools/cpu_accel/ac701-endpoint-manifest.example.json
```

The example uses synthetic PCI identity and zero hashes. It is not a real
bitstream, must not be programmed into hardware, and must not be treated as
validation evidence.

The manifest is validated with:

```sh
python3 tools/cpu_accel/validate-ac701-endpoint-manifest.py \
  --schema tools/cpu_accel/ac701-endpoint-manifest.schema.json \
  --manifest tools/cpu_accel/ac701-endpoint-manifest.example.json
```

Successful output is:

```text
AC701_MANIFEST_VALIDATION=PASS
```

The validator checks:

* JSON syntax;
* schema compliance;
* required fields and types;
* exact register offsets;
* BAR0 and DMA size limits;
* timeout and poll-interval limits;
* maskable-interrupt and active-path masking requirements;
* no SR-IOV and single-IOMMU-group acceptance constraints;
* preflight and validation command requirements.

It does not prove that the bitstream exists, is reproducible, or satisfies the
recorded identity. Those require the actual build artifacts and hardware
validation.

The first control-core implementation is under `tools/cpu_accel/ac701/`. It is
intended to be connected to the AC701 PCIe hard-IP wrapper after the board
arrives; the current source does not yet instantiate that wrapper or produce a
bitstream.

## Build acceptance gates

A build is accepted only when:

1. the manifest validates against the schema;
2. the recorded FPGA part and tool version match the build environment;
3. rebuilding from the recorded source revision produces the same bitstream
   SHA-256;
4. the bitstream and build-log hashes match the manifest;
5. the manifest identity and register map match the implemented RTL;
6. the manifest records a dedicated single function, no SR-IOV, and a
   single-device IOMMU group;
7. the manifest records no production-service or boot-device use;
8. the preflight command succeeds with the recorded identity;
9. mailbox, DMA, MMIO, interrupt, reset, and quiesce tests pass;
10. the prior ABI, mock-provider, and SMP regression gates still pass.

A successful build without hardware validation is not sufficient to close
Phase 11.
