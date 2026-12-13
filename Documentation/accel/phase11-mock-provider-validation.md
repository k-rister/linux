# Phase 11 mock-provider control-plane validation

## Scope

This record documents the ABI 26 test-only mock-provider control-plane build
and runtime validation on Simon. It covers attach and detach, capabilities,
status, complete-region DMA admission and bookkeeping, mapping information,
the 16-mapping limit, duplicate-region rejection, reset cleanup, manager-death
release, the internal provider-ops boundary, control-plane provider fault
injection, provider lifecycle integration, mapping lifecycle integration, and
the focused compatibility regressions.

This is not a claim that Phase 11 is complete. The full matrix in
`phase11-device-dma-design.md` still requires physical VFIO/IOMMUFD
integration, real IOMMU enforcement, MMIO exposure, physical-provider
interrupt/quiesce/reset behavior, active-dataplane behavior, and performance
gates.

## Candidate

- Branch: `codex/accelerator-v7.3-rebase`
- Base commit: `be74dc26bfdc77eff1810ea957a2b6b145ea9144`
- Worktree state: uncommitted Phase 11 implementation
- Kernel release: `7.3.0-accel-tlbfix-00022-gbe74dc26bfdc-dirty`
- Production-like configuration: `CONFIG_CPU_ACCEL=m`,
  `CONFIG_CPU_ACCEL_CORE=y`, `CONFIG_FRAME_WARN=2048`, `CONFIG_KUNIT=y`

| Artifact | SHA-256 |
|---|---|
| `bzImage` | `92f10e30d13e3d52acf8a5d893c53782732b58f420caf36e9a764814ca5f67ad` |
| Initramfs | `a24a5420295c5dbbb4f3725db9ff123ebec1a6f197fb890678b49b17a171ab3b` |
| Kernel config | `e69b65cf8f9f4abdfe72259f9299f95c5bba29816678fd79703bc6f28b18ccf3` |
| `cpu_accel.ko` | `857207a70da48e31cb6ed721c1ed8e6af212febc94ba8182e604b502cab3f836` |
| Runtime manifest | `047acb28dfa68db4339c7109c5bec25ae506a409e473c209626bb3ef30dc5024` |

The tracked-diff SHA-256, excluding untracked Phase 11 documents, is
`9b843f2e8e15f080f047adf26b168ad7001416fde2003aaf0ce8a0c070fe2634`.

## Local validation

| Gate | Result |
|---|---|
| `make drivers/cpu_accel/cpu_accel.o` | Pass |
| `make -C tools/cpu_accel test-uapi-contract test-region-lifecycle test-uapi-lifecycle` | Pass |
| `make -C tools/cpu_accel test-uapi-abi23-compat` | Pass |
| `make SPHINXDIRS=accel htmldocs` | Pass |
| `git diff --check` | Pass |
| `git diff | ./scripts/checkpatch.pl --no-signoff -` | Pass, 0 errors and 0 warnings |

The final production-like out-of-tree build completed successfully in
`/tmp/build-simon-phase11-20261207b`. Modules were installed under
`/tmp/simon-phase11-modules-20261207`.

## Simon runtime

- Host: `simon.lab.gtristers.consone.net` (`192.168.12.219`)
- Target CPU: `5`
- Boot mode: one-shot BLS entry `accel-phase11-1`
- Persistent default: `accel-phase10-1`
- Boot verification: `2026-12-08T00:12:46Z`
- Evidence capture: `2026-12-08T00:32:55Z`

| Gate | Tool SHA-256 | Result | UTC timestamp |
|---|---|---|---|
| ABI 26 contract and mock-provider matrix | `ae356fa5f15c35b0258420c48618b069cdbcdbd50b00bb5c294ccbfca58d57e8` | Pass | `2026-12-08T00:17:12Z` |
| Lifecycle, reset, and manager death | `ca6dd0634c23d3ae3af5076438e1a54b005490496deb5296eb0831475b0dd387` | Pass | `2026-12-08T00:21:17Z` |
| Region lifecycle regression | `afcc6620db2218c9f07aa9a314c01b24fadd8e69550c94fd55cd63acb18c8921` | Pass | `2026-12-08T00:26:21Z` |
| ABI 23 compatibility | `7c1fb90a0dcded02778068fa1a4f87882cef70194791a9b357a34471ef1043dd` | Pass | `2026-12-08T00:27:32Z` |

After all gates, `/proc/modules` reported `cpu_accel ... 0`, confirming that
the module refcount returned to zero. `/dev/cpu_accel` remained present, no
`cpu_accel` message appeared in the captured kernel log, and no BUG, warning,
or call trace was attributable to the accelerator. The captured log contains
only the host's boot-time speculative-return-stack-overflow mitigation notice.

## Provider-ops and fault-injection follow-up

The initial Phase 11 implementation was committed as
`2984e241d2a38b47a84108653ce0c5dcd3d8f9de`. The follow-up provider-ops and
fault-injection work is uncommitted on top of that commit. Simon remained on
the already-running `7.3.0-accel-tlbfix-00022-gbe74dc26bfdc-dirty` candidate;
only `cpu_accel.ko` was replaced while its refcount was zero.

| Follow-up artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `2253abb25793d0adc6510fec0001b892dd0470c30c060f27d4f6e553bc369170` |
| `test-uapi-contract` | `6ce012b5c1548bc1daa3f7027205ab40ceeec2817fcc237a5ce5c3d838543ad9` |

| Follow-up gate | Result |
|---|---|
| Production-like `cpu_accel.o` and `cpu_accel.ko` build | Pass |
| Focused userspace tool builds | Pass |
| Accelerator Sphinx docs | Pass |
| `git diff --check` and strict checkpatch | Pass |
| ABI 26 contract with provider fault injection on Simon | Pass at `2026-12-08T01:55:35Z` |
| Region lifecycle, lifecycle/reset/manager-death, and ABI 23 regressions on Simon | Pass |
| Simon `cpu_accel` dmesg check | Pass at `2026-12-08T01:55:54Z` |

The contract test injects failures into mock-provider attach validation,
capability reporting, DMA map, DMA unmap, MMIO map, and ownership release. The
fault parameter is cleared after each case. After the follow-up gates, the
module refcount was zero, `mock_provider_fail_op` was empty, and no
`cpu_accel` message appeared in the kernel log. An unrelated boot-time SRSO
mitigation warning remains present.

## Lifecycle-integration follow-up

This change routes the mock provider through the existing domain lifecycle.
Domain start now admits an attached mock device, masks interrupts before CPU
activation, and moves the device to `ACTIVE`. Domain completion performs the
normal begin-quiesce, mask, and end-quiesce sequence, then returns the device
to `PREPARED`. Error completion performs the fail-stop mask, begin-quiesce,
and reset sequence. A provider error records `FAILED` and the provider result
without discarding the attachment. File release also fail-stops an attached
device that is still `ACTIVE` or `QUIESCING`, covering manager death before a
user domain reaches normal completion.

The lifecycle test covers successful activation and stop plus fault injection
for `mask_interrupts`, `begin_quiesce`, `end_quiesce`, and `reset`. Worker
join no longer rejects an attached mock device.

| Lifecycle artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `06df98bde0770151098aee765bed370620705fdec510d689280b0f761cdbbeb5` |
| `test-uapi-lifecycle` | `6e88e6a06149ff80bb529e79bd37f0698d2982849470cbc618bf22ee5f668b3f` |

| Lifecycle gate | Result |
|---|---|
| Production-like `cpu_accel.ko` build with Simon-matching vermagic | Pass |
| Focused `test-uapi-lifecycle` build | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Simon lifecycle activation, stop, and provider fault matrix | Pass at `2026-12-08T02:47:54Z` |
| Simon region, ABI 26 contract, and ABI 23 regressions | Pass at `2026-12-08T02:47:54Z` |

After the lifecycle gates, Simon reported kernel release
`7.3.0-accel-tlbfix-00022-gbe74dc26bfdc-dirty`, `cpu_accel` refcount zero,
and an empty `mock_provider_fail_op`. No `cpu_accel` message appeared in the
kernel log. This is still mock-provider evidence only; it does not claim
physical VFIO/IOMMUFD, real IOMMU enforcement, MMIO exposure, active-dataplane
integration, or Phase 11 completion.

## Mapping-lifecycle follow-up

This change clears live provider mappings only after normal provider stop or
the failed-path reset sequence. Successful teardown marks each mapping
`REMOVED` and returns the device to `ATTACHED` when no live mapping remains.
An unmap failure marks that mapping `FAILED`, leaves it live, sets the device
to `FAILED`, records the provider result, and makes the domain terminal error.
Teardown attempts every live mapping and reports the first provider error.

The focused lifecycle test verifies that a clean device returns to `ATTACHED`.
The SMP user workload gains `--mock-device`, which attaches the mock provider
and maps the first workload region before domain configuration. After a normal
user-domain stop, it verifies zero live mappings. The companion
`--mock-device-fail-unmap` option injects an `unmap_dma` provider failure and
verifies `FAILED`, result `-EIO`, and one remaining live mapping.

The helper dispatches MMIO mappings to `unmap_mmio`. At this follow-up's
revision, the mock provider still rejected MMIO admission, deferring lifecycle
`unmap_mmio` fault coverage until a test provider could create an MMIO mapping.
The later MMIO unmap-failure follow-up closes that gap.

| Mapping artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `9ef00ac9492c7bb50816abc56c9b27dd12083747d45b66ffa8ddccadb76455d9` |
| `test-uapi-lifecycle` | `f7ba60a4bbb67fe96a0f7f9c384f939ac15508212f601ee91b6f22b80dec0351` |
| `cpu-accel-testctl` | `501b2fe6c43e0809dedc1819cdc54b1b2aaf43666530b9a2528c600950040323` |

| Mapping gate | Result |
|---|---|
| Production-like `cpu_accel.ko` build | Pass |
| Focused lifecycle and SMP workload tool builds | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Simon lifecycle, SMP mapping teardown, and `unmap_dma` fault | Pass at `2026-12-08T03:24:52Z` |
| Simon region, ABI 26 contract, and ABI 23 regressions | Pass at `2026-12-08T03:24:52Z` |

After the mapping gates, Simon reported kernel release
`7.3.0-accel-tlbfix-00022-gbe74dc26bfdc-dirty`, `cpu_accel` refcount zero,
and an empty `mock_provider_fail_op`. No `cpu_accel` message appeared in the
kernel log. Remote evidence is retained at
`/root/accel-phase11-mapping-lifecycle/results.log` with SHA-256
`62ab1536d7ba2f32e45d6d344f30e68f05f9d24b4b5a4160a325c358255f337d`.

## Mock MMIO follow-up

The mock provider now advertises a synthetic 4096-byte BAR 0, 16 MMIO mapping
slots, and a synthetic mapping token. The ABI contract test covers capability
reporting, invalid size and BAR admission, invalid worker selection, provider
map and unmap failures, mapping info, state transitions, and all 16 mapping
slots followed by an `EBUSY` result for the 17th request.

The lifecycle test maps one MMIO entry before activation, verifies a live
count after the device becomes `ACTIVE`, rejects both active map and unmap
requests with `EBUSY`, confirms the count remains one, and waits for normal
domain completion. This is control-plane immutability evidence only; it does
not install an MMIO mapping in a sealed worker page table.

| Mock MMIO artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `0c67460d9f8df478811089e32d54c415d8077a11199025f15cf1c88819031d2d` |
| `test-uapi-contract` | `a7486c822aba7f7676cc1b597470676497f3fb99f0e47b94d59e861dfe07be92` |
| `test-uapi-lifecycle` | `2d7129184d0316a5f6152d6241e5e8f746a38217d7f9916b1aae0020614c1370` |

| Mock MMIO gate | Result |
|---|---|
| Simon-config module build | Pass |
| Focused contract and lifecycle tool builds | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Simon ABI 26 contract with mock MMIO and limit coverage | Pass at `2026-12-09T17:23:17Z` |
| Simon active MMIO map/unmap immutability | Pass at `2026-12-09T17:30:22Z` |
| Simon module refcount, failure parameter, and dmesg check | Pass with refcount 0, empty failure parameter, and no `cpu_accel` dmesg match |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3` as
`results-mock-mmio-r3.log`, `results-mock-mmio-limit-r3.log`, and
`results-active-mmio-r3-final.log`.

## Active DMA follow-up

The SMP mock-device workload maps its first workload region before activation,
then waits for the domain to become `RUNNING`. It copies the valid DMA mapping
descriptor, clears the returned mapping ID, advances the IOVA by one page, and
expects an additional map request to fail with `EBUSY`. It also builds a
mapping reference for the original map and expects an active unmap request to
fail with `EBUSY`. Device status must remain `ACTIVE` with one live DMA mapping
before the workload continues through its normal stop path.

| Active DMA artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `0c67460d9f8df478811089e32d54c415d8077a11199025f15cf1c88819031d2d` |
| `cpu-accel-testctl` | `c32de1bfd99c5f24736295946f6fecdc38139f55778fdeac6f21a9dbe9cb97c2` |
| `results-active-dma-r3.log` | `d45a3f13beb5d0192adec015d9b45964c13f764eacc579b488794153bd6fc02b` |

| Active DMA gate | Result |
|---|---|
| Local `cpu-accel-testctl` build | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| Simon active DMA map/unmap immutability | Pass at `2026-12-09T19:11:38Z` |
| Simon module refcount, failure parameter, and dmesg check | Pass with refcount 0, empty failure parameter, and an unchanged `cpu_accel` dmesg count |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/results-active-dma-r3.log`.
This is active control-plane immutability evidence only; it does not claim real
physical DMA, active MMIO exposure, or an active device dataplane.

## Sealed-worker MMIO follow-up

The mock provider now allocates a private, zeroed page for every admitted BAR 0
mapping and exposes that page only through a provider-backed `mmap` callback.
The device token gate accepts only a live, `MAPPED` MMIO token from an owner
while the domain is `READY`, requires the exact mapped size and read/write
shared permissions, and rejects execution, manager access, and mappings for a
worker outside the configured domain. The provider VMA is uncached, marked
non-copyable, non-expandable, and non-dumpable, and cannot later be changed to
executable.

The SMP mock-device workload creates one BAR 0 mapping per configured
`user-oslat` worker. Each worker maps its token before domain join and keeps
the region in its sealed address space. After the domain reaches `RUNNING`, the
worker performs fixed-width 8-, 16-, 32-, and 64-bit stores and loads, records
the observed value in the workload region, and rejects mismatched data. The
same active path continues to reject MMIO map and unmap requests with `EBUSY`
while preserving the live mapping count.

The `P11-MMIO-02` follow-up selects either worker with
`--smp-mmio-fault-worker`. After the worker records successful fixed-width
accesses, it reads exactly one byte at the first address beyond the provider
page and must receive `SIGSEGV`. The manager requires the selected worker to
recover as `ERROR/-ESRCH`, the sibling to finish as `COMPLETE/0`, the domain
to become `ERROR/-ESRCH`, the root CPU mode to return to Linux, and all
workers to report no context switches, migration, or user escapes. The final
device must be `ATTACHED` with zero DMA and MMIO mappings and result zero.
Workers are made non-dumpable before domain join so Linux does not invoke its
core-dump helper while the protected worker owner is atomic.

| Sealed-worker MMIO artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `f4c4ad8890aa44c405e18798ddb49a02a31cb64919111e476e7c8e4da1b39e39` |
| `cpu-accel-testctl` | `6e29304a22902002f1358f9104925c1791fa8d8755eb4c40266e98fd117b1128` |
| `test-uapi-contract` | `52291e583bfef2b7656b91f6f882c69871f1ee0ede0f8083d781b474e4b031c3` |
| `test-uapi-lifecycle` | `2d7129184d0316a5f6152d6241e5e8f746a38217d7f9916b1aae0020614c1370` |
| `results-sealed-worker-mmio-r3.log` | `39bdb743f053e5f369925b47824b5052b6ae5492031306dc36cecf86511f14cb` |

| Out-of-range MMIO artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `f4c4ad8890aa44c405e18798ddb49a02a31cb64919111e476e7c8e4da1b39e39` |
| `cpu-accel-testctl` | `60b58a156df86e95e8abad1748def5f4f666c282668ae12de4ffbb903b33ccc6` |
| `test-uapi-contract` | `52291e583bfef2b7656b91f6f882c69871f1ee0ede0f8083d781b474e4b031c3` |
| `test-uapi-lifecycle` | `2d7129184d0316a5f6152d6241e5e8f746a38217d7f9916b1aae0020614c1370` |
| `results-mmio-fault-abi-r3.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `results-mmio-fault-lifecycle-r3.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `results-mmio-fault-worker0-r3.log` | `878f40d0a3de13013385f3907eb08fad8eb5782ff9eefaf9ccb84f4fbb39c5dc` |
| `results-mmio-fault-worker1-r3.log` | `0ebc6cda303cee76265037249929034f7a0ce24babfd89414a56d3b2212fd749` |

| Sealed-worker MMIO gate | Result |
|---|---|
| Simon-config module build | Pass |
| Focused compatibility and CPU-accel tool builds | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Simon-config `SPHINXDIRS=accel htmldocs` | Pass |
| Clean ABI and lifecycle gates | Pass, `CONTRACT_STATUS=0`, `LIFECYCLE_STATUS=0` |
| Target sealed-worker MMIO execution | Pass, `TEST_STATUS=0` |
| Contained out-of-range worker fault | Pass for workers 0 and 1 |
| Physical BAR, real physical DMA, or active real-dataplane behavior | Not claimed |

The direct non-Crucible Simon run completed at `2026-12-09T22:23:19Z` on kernel
`7.3.0-accel-phase11-vfio-3`. It used the staged module and explicitly staged
tools, returned `TEST_STATUS=0`, and left the final module refcount at zero with
`mock_provider_fail_op` empty. The active device reported
`state=3 dma_mapping_count=1 mmio_mapping_count=2`, giving one live mock MMIO
mapping for each of the two sealed workers. The `cpu_accel` dmesg count stayed
at two lines before and after the run. The staged evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/sealed-mmio-r2/`.
The `P11-MMIO-02` direct non-Crucible Simon runs completed at
`2026-12-10T17:55:13Z` and `2026-12-10T17:55:24Z` on kernel
`7.3.0-accel-phase11-vfio-3`. Both used `--cpus 4,5`, `user-oslat`, the mock
device, and a one-second target duration. ABI and lifecycle returned zero. In
each run the selected worker reported `ERROR/-ESRCH`, `mmio_test_valid=1`, and
no context switch, migration, or user escape; the sibling reported
`COMPLETE/0`. The final mock device was `ATTACHED` with zero DMA mappings,
zero MMIO mappings, and result zero. The module refcount returned to zero,
`mock_provider_fail_op` remained empty, and the `cpu_accel` dmesg count stayed
at eight lines; the global dmesg count increased by two lines per run from the
expected user fault. Evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/mmio-fault-r3/`.
This closes contained access testing for synthetic provider-backed pages only;
it does not claim physical BAR access, real physical DMA, or an active real
dataplane.

## MMIO unmap-failure follow-up

The lifecycle test now maps one MMIO region before domain start, waits for the
domain to become active, and injects an `unmap_mmio` provider failure before
normal domain completion. It requires the domain to finish as `ERROR/-EIO`,
the device to become `FAILED/-EIO` with one live MMIO mapping, and mapping
info to report the MMIO mapping as `FAILED` while preserving its size, BAR,
and worker. The domain then exits and resets successfully. This closes the
lifecycle `unmap_mmio` fault case that was deferred when the mock provider
could not yet admit an MMIO mapping.

| MMIO unmap-failure artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `f4c4ad8890aa44c405e18798ddb49a02a31cb64919111e476e7c8e4da1b39e39` |
| `test-uapi-lifecycle` | `6e838e5d030907a6e3e7381a808491f98f285a130a79b9e132746a84dfea7838` |
| `test-uapi-contract` | `52291e583bfef2b7656b91f6f882c69871f1ee0ede0f8083d781b474e4b031c3` |
| `results-mmio-unmap-abi-r1.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `results-mmio-unmap-lifecycle-r1.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |

| MMIO unmap-failure gate | Result |
|---|---|
| Focused lifecycle, contract, and workload tool builds | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| ABI 26 contract and lifecycle matrix | Pass, `ABI_STATUS=0`, `LIFECYCLE_STATUS=0` |
| Lifecycle MMIO unmap failure | Pass at `2026-12-10T18:01:25Z` |
| Module, failure parameter, and dmesg residue | Pass with refcount 0, empty `mock_provider_fail_op`, and `cpu_accel` dmesg count 8 before and after |

Evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/mmio-unmap-r1/`.
This validates mock-provider lifecycle failure handling only; it does not
claim physical BAR access, real physical DMA, or an active real dataplane.

## Negative MMIO admission follow-up

MMIO admission now rejects a second live mapping for the same
`(bar_index, worker_index)` pair with `EINVAL` before selecting a new slot or
calling the provider. The ABI contract covers invalid size and BAR selection,
invalid worker selection, unknown flags, preset output mapping ID or token,
reserved words, provider `map_mmio` failure, and a duplicate request. It also
verifies that a successful request returns a mapping ID and token, that the
manager cannot map the worker token, and that provider `unmap_mmio` failure
does not consume the mapping. The limit test maps all 16 mock-provider slots
with distinct worker indices, then rejects a further duplicate worker-0 request.

ABI 26 maps one complete provider BAR. It has no user-visible offset or
cache-mode request: the provider validates the exact 4096-byte BAR 0 extent,
and the installed VMA is uncached. Worker execution denial is covered by the
SMP mock-device path, which rejects changing the MMIO VMA to executable before
domain join.

| Negative MMIO admission artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `4146d1c264efb8b5f26928cfe4ee2b5099facfbdc9dceddb065b19a05aca38e1` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `6e838e5d030907a6e3e7381a808491f98f285a130a79b9e132746a84dfea7838` |
| `cpu-accel-testctl` | `60b58a156df86e95e8abad1748def5f4f666c282668ae12de4ffbb903b33ccc6` |
| `results-mmio-negative-abi-r1.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `results-mmio-negative-lifecycle-r1.log` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |
| `results-mmio-negative-smp-r1.log` | `c2adfb5c35be8791250393005af39c5573bd204d1ea90b229b61cfb71b6b9c72` |

| Negative MMIO admission gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| ABI negative-admission matrix | Pass, `ABI_STATUS=0` at `2026-12-10T20:44:05Z` |
| Lifecycle regression | Pass, `LIFECYCLE_STATUS=0` at `2026-12-10T20:44:05Z` |
| Two-worker sealed MMIO regression | Pass, `TEST_STATUS=0` at `2026-12-10T20:44:32Z` |
| Module and failure-parameter residue | Pass with refcount 0 and empty `mock_provider_fail_op` |
| Dmesg residue | Pass with `cpu_accel` count 9 and global count 1321 before and after |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/mmio-negative-r1/`.
The regression reported one DMA mapping and two MMIO mappings while active,
then both workers completed with result zero. `P11-MMIO-03` is closed for the
mock-provider ABI boundary. This does not claim physical BAR access, real
physical DMA, or an active real dataplane.

## IRQ policy follow-up

Device activation now asks the provider to validate interrupt affinity before
masking interrupts. The mock provider exposes the test-only
`mock_provider_route_irq_cpu` parameter: `-1` permits activation, an invalid
CPU number fails with `EINVAL`, and any configured owned CPU fails with
`EPERM`. The VFIO/IOMMUFD provider returns `EOPNOTSUPP` because its physical
affinity policy is not implemented. This is a synthetic vector-affinity
admission check; it does not install a real vector, deliver an interrupt, or
close the active-event gate in `P11-IRQ-02`.

The lifecycle test configures a one-CPU mock-device domain, routes the
synthetic vector to that CPU, and requires `cpu_accel_domain_start()` to fail
with `EPERM`. The device must report `FAILED/-EPERM` while the domain remains
IDLE with one configured worker, zero joined, active, and terminal workers,
zero result, and Linux mode. Shared-state reset now also clears the domain
result so a previous terminal failure cannot leak into a later I/O domain
status query. The route parameter is restored to `-1` before the domain exits
and resets successfully.

| IRQ policy artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `8450545e603d13ef37b7733df1f9bb0b37297ad31504389ad05a8fff91277a1e` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `26f97133f794516d2fb3e1f303dbcb90601e52ce7f574588819af90045b00789` |
| `cpu-accel-testctl` | `60b58a156df86e95e8abad1748def5f4f666c282668ae12de4ffbb903b33ccc6` |

| IRQ policy gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| ABI contract | Pass, `ABI_STATUS=0` at `2026-12-10T22:35:11Z` |
| Lifecycle IRQ-affinity rejection | Pass, `LIFECYCLE_STATUS=0` at `2026-12-10T22:35:11Z` |
| Two-worker mock-device MMIO regression | Pass, `TEST_STATUS=0` at `2026-12-10T22:35:13Z` |
| Device mapping cleanup | Pass with one DMA and two MMIO mappings while active, then attached state, zero DMA/MMIO mappings, and zero result |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, and route CPU `-1` at `2026-12-10T22:43:18Z` |
| Dmesg residue | Pass with `cpu_accel` count 9 at `2026-12-10T22:29:52Z` and `2026-12-10T22:43:18Z` |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/irq-policy-r1/`.
`P11-IRQ-01` is closed for the mock-provider admission boundary. This result
does not claim real physical IRQ routing, physical BAR access, real physical
DMA, or an active real dataplane.

## IRQ active-event follow-up

The mock provider now has a deterministic active-event path. Writing one to
`mock_provider_signal_active_event` requests a device event; device status
consumes the request only while the device is `ACTIVE`, invokes the provider
operation on the calling manager CPU, and exports the event count and last
event CPU as read-only test parameters. An inactive request fails with `EBUSY`
and is not counted. The VFIO/IOMMUFD provider returns `EOPNOTSUPP` because
physical event handling is not implemented. This models a masked event
observed by the control plane; it does not install an IRQ vector, raise a
hardware interrupt, or execute an interrupt handler on an owned CPU.

The lifecycle test uses a persistent one-CPU mock-device domain and maps worker
telemetry before start. It rejects an inactive event, confirms one active event
increments the mock count while the device remains `ACTIVE`, and requires the
event CPU to differ from the owned CPU. After stop, the domain must terminate
with result zero and return to Linux mode, the owner's `irq_count` and
`arch_irq_count` must remain zero with valid architecture counters, and the
device must return to attached state with zero mappings and zero result.

| IRQ active-event artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `f7d6fc21479c78ad23d10a1339161ee12596d5aab2c4f756de74db44a02b0bc4` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `1c38db06a9a9b6d957e1ae0316e9fd76775ee1e7b2e32030508fdd5d1b5b01fd` |
| `cpu-accel-testctl` | `60b58a156df86e95e8abad1748def5f4f666c282668ae12de4ffbb903b33ccc6` |

| IRQ active-event gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| ABI contract | Pass, `ABI_STATUS=0` at `2026-12-11T01:42:22Z` |
| Lifecycle active-event matrix | Pass, `LIFECYCLE_STATUS=0` at `2026-12-11T01:42:22Z` |
| Two-worker mock-device MMIO regression | Pass, `TEST_STATUS=0` at `2026-12-11T01:42:24Z` |
| Active event locality and counters | Pass with event count 1, event CPU 3, owned CPU 4, and owner `irq_count`/`arch_irq_count` both zero |
| Device cleanup | Pass with attached state, zero DMA/MMIO mappings, and zero result |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, route CPU `-1`, trigger 0, and event count 1 at `2026-12-11T01:42:32Z` |
| Dmesg residue | Pass with `cpu_accel` count 9 before and after |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/irq-active-event-r2/`.
`P11-IRQ-02` is closed for the synthetic mock-provider active-event model.
This does not claim real physical event delivery, real physical masking,
physical BAR access, physical DMA, or an active real dataplane.

## Domain rollback follow-up

The SMP userspace tool adds a test-only admission-failure selector. The option
is limited to a multi-CPU `user-oslat` mock-device domain and cannot be combined
with the existing worker-escape, MMIO-fault, or provider-unmap failure modes.
The selected worker passes an invalid zero stack length to
`CPU_ACCEL_IOC_DOMAIN_WORKER_JOIN`; all other workers use the normal admission
path.

The focused case creates two workload regions, attaches the mock provider, maps
one DMA region, maps one MMIO region per worker, configures and starts the
domain, and forks both sealed workers. It therefore reaches the desired
pre-admission state with an active device, one live DMA mapping, two live MMIO
mappings, and one successful worker admission before the selected worker's
CPU admission fails. The first run exposed a verifier bug that applied the
normal completed-workload assertions to the failed-domain case and stale
`ENTERING` mode telemetry on the worker that never became active. The verifier
now uses admission-specific assertions, and the abort path publishes recovery
then Linux mode for workers that never became active. The gate was rerun.

The passing run requires the selected child to exit with the expected join
failure, the domain to reach `ERROR` with result `-EINVAL` and all workers
terminal, the manager and every worker mapping to return to Linux mode, the
mock device to return to attached state, and both DMA and MMIO mapping counts
to become zero. It also requires selected worker result `-EINVAL` and accepts
only a completed unselected worker or the domain's explicit canceled-worker
result. The result is then released, reset, and followed by a normal
two-worker mock-device regression.

| Rollback artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `6dd72475f1b008664da91dc5f276d4ce1e0fbfc8baf02bc51683bc4fe42c8423` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `1c38db06a9a9b6d957e1ae0316e9fd76775ee1e7b2e32030508fdd5d1b5b01fd` |
| `cpu-accel-testctl` | `872a25ff934c33c5e670ee23d88f45da96b438467a7ad5f69e341ebcaf0882af` |

| Rollback gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| ABI contract | Pass at `2026-12-11T13:21:31Z` |
| Lifecycle suite | Pass with owner CPU 4 at `2026-12-11T13:21:31Z` |
| Admission-failure rollback | Pass with domain `ERROR`, result `-EINVAL`, two terminal workers, manager and worker Linux mode, selected worker result `-EINVAL` |
| Device rollback | Pass with attached state, zero DMA mappings, zero MMIO mappings, and zero result |
| Normal two-worker mock regression | Pass with active device, one DMA mapping, two MMIO mappings, and both workers completed with result zero |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, route CPU `-1`, trigger 0, and event count 1 at `2026-12-11T13:23:07Z` |
| Dmesg residue | Pass with `cpu_accel` count 9 before and after |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/life01-rollback-r1/`.
`P11-LIFE-01` is closed for this mock-provider worker-admission rollback. This
does not claim physical BAR access, physical DMA, physical interrupt routing,
real event delivery, an active real dataplane, or Phase 11 completion.

## Synthetic normal-quiesce follow-up

The mock provider has a test-only synthetic DMA-busy model for the normal
cooperative terminal path. A nonzero `mock_provider_dma_busy_delay_ms` arms the
state during the initial activation mask, `begin_quiesce` records one busy
interval and sleeps for the bounded delay before clearing it, and `end_quiesce`
rejects while the state remains busy. Both unmap operations also reject while
the synthetic DMA-busy state is set. The mock provider exports the configured
delay, the number of recorded busy intervals, and a successful-operation
sequence counter as module parameters; release clears the transient busy state.

The SMP userspace tool adds a test-only
`--mock-device-dma-busy-delay-ms N` option. It is limited to a two-CPU
`user-oslat` mock-device domain, cannot be combined with worker escape, MMIO
fault, worker-admission failure, or provider-unmap fault modes, and accepts a
bounded delay from 1 to 1000 ms. The focused case snapshots the two counters,
arms a 25 ms synthetic busy interval, reaches an active device with one DMA
mapping and one MMIO mapping per worker, lets the normal terminal path run,
and requires one busy interval and five sequence steps: successful begin,
successful end, one DMA unmap, and two MMIO unmaps. The tool restores the delay
to zero on every exit path.

The lifecycle reruns exposed two post-start arming races. The terminal-failure
gate armed `begin_quiesce` or `end_quiesce` failure after `DOMAIN_START`, but
the kernel worker could terminalize during that syscall before the test armed
the fault. The active-event gate also performed an extra device-status call
between start and arming its request. The lifecycle test now arms terminal
faults before start and arms the active-event request after the inactive check
so the first active status consumes it.

| Normal-quiesce artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `ba9d921ac2bb24b85cc4c1e40e62fc3c9a414bdf89b04086d2c9d79ec1940448` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `eff87e12e083bbe510de28a62461e137dc9dd2f9bbe3f28a3f1346785d59237b` |
| `cpu-accel-testctl` | `f4eb96def8cc52d8f4de6e6fbc8bb129184fa1117ec4bb3746b62642d04bcca2` |

| Normal-quiesce gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass at `2026-12-11T17:36:10Z` |
| `git diff --check` and strict checkpatch | Pass, 0 errors, 0 warnings, 0 checks |
| Post-update `SPHINXDIRS=accel htmldocs` | Pass |
| ABI contract | Pass, `ABI_STATUS=0` at `2026-12-11T17:51:07Z` |
| Lifecycle suite | Pass with deterministic pre-start terminal-failure and active-event arming at `2026-12-11T17:50:55Z` |
| Focused synthetic busy quiesce | Pass with `busy_count_delta=1`, `sequence_delta=5`, complete two-worker result zero, and Linux mode at `2026-12-11T20:27:46Z` |
| Device cleanup | Pass with attached state, zero DMA mappings, zero MMIO mappings, and zero result |
| Normal two-worker mock regression | Pass with active device, one DMA mapping, two MMIO mappings, and both workers completed at `2026-12-11T20:27:58Z` |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, busy delay 0, busy count 2, sequence 62, route CPU `-1`, trigger 0, and event count 1 at `2026-12-11T20:28:32Z` |
| Dmesg residue | Pass with `cpu_accel` count 9 before and after |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/life02-quiesce-r1/`.
`P11-LIFE-02` is closed for this synthetic mock-provider normal-quiesce
control-plane model. It does not perform real DMA, claim a physical dataplane,
or remove the remaining forced-recovery, provider-failure, and physical-device
validation gates.

## Synthetic forced-recovery follow-up

The mock provider adds a test-only forced-recovery operation record. When the
provider masks interrupts on an active device while a synthetic busy interval
is armed, it enters recovery mode. Successful provider operations then record
their order in `mock_provider_recovery_order`: interrupt mask, begin quiesce,
reset, DMA unmap, and one MMIO-unmap bit per worker. Release clears recovery
mode and the operation record.

In the focused two-worker `user-oslat` mode, the combination of a nonzero
`--mock-device-dma-busy-delay-ms` and a valid `--smp-fail-worker` selects the
forced-recovery case. Worker escape is the forced fault. The device begins
with one DMA mapping and one MMIO mapping per worker. Recovery must produce
one synthetic busy interval, four successful sequence operations, and operation
mask `0x3f`: begin quiesce, reset, one DMA unmap, and two MMIO unmaps. Unlike
normal quiesce, the failed path does not call `end_quiesce`. The tool prints
the final domain, worker, device, and operation state and restores the busy
delay to zero on every exit path.

The synthetic busy interval waits with preemption-safe `cpu_relax()` pacing
rather than calling `msleep()`. The latter attempted to schedule from the
non-scheduling user-exit path and produced a kernel warning during development.
The busy wait keeps the mock state bounded without invoking the Linux scheduler
during forced recovery.

| Forced-recovery artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `a229ebb198b25fcc8a6c949ae5d8a1cecd1fb694488687681c9be8c86ebc530e` |
| `test-uapi-contract` | `b391e1e9a10d4357fc7b6c1d1f165aa6b8c52282183b36799e9b6eeef99cfb93` |
| `test-uapi-lifecycle` | `359ca143be8fb86ed645df33f92e4c407ad190b6c6cbf3bb1f8f016e3b4fff11` |
| `cpu-accel-testctl` | `33c375133c90b396b42bc1c397c3901f41c00ab7f9a1676504cb4faa32e53dae` |

| Forced-recovery gate | Result |
|---|---|
| Focused userspace tool builds | Pass |
| Simon-config `cpu_accel.ko` build and insertion | Pass with the seven expected VFIO/IOMMUFD modpost warnings at `2026-12-11T21:44:30Z` |
| ABI contract | Pass at `2026-12-11T21:57:36Z` |
| Lifecycle suite | Pass with target CPU 4 and explicit cooperative stop at `2026-12-11T21:57:36Z` |
| Focused forced recovery | Pass with `busy_count=1`, `sequence=4`, `order=0x3f`, domain `ESCAPED`, result zero, and two terminal workers at `2026-12-11T21:57:37Z` |
| Worker and manager restoration | Pass with failed worker recovery state succeeded, both workers in Linux mode, and manager in Linux mode |
| Device cleanup | Pass with attached state, zero DMA mappings, zero MMIO mappings, and zero result |
| Normal two-worker mock regression | Pass after the focused recovery run at `2026-12-11T21:57:38Z` |
| Module and parameter residue | Pass with empty `mock_provider_fail_op`, busy delay 0, recovery order 0, route CPU `-1`, and active-event trigger 0 |
| Dmesg residue | Pass with `cpu_accel` count 9 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/life03-recovery-r1/`.
`P11-LIFE-03` is closed for this synthetic mock-provider forced-recovery
control-plane ordering model. Worker escape supplies the forced fault, and the
25 ms synthetic busy interval is not a hardware timeout. It does not perform
real DMA, exercise physical BARs or physical interrupts, close `P11-FAULT-01`
device-timeout behavior, or claim Phase 11 completion.

## Active manager-death follow-up

The SMP manager-crash lifecycle test now attaches a mock device while a
two-worker kernel timestamp domain is active, maps one MMIO extent per worker,
and kills the manager after confirming `ACTIVE` state with zero DMA mappings
and two live MMIO mappings. Manager close requests a cooperative stop; the
workers become terminal, the provider completes normal begin/mask/end quiesce,
the two MMIO mappings are removed, the device epoch is released, and the
manager plus both workers return to Linux mode.

The active kernel-workload gate cannot include region-backed DMA in the same
run because a non-user kernel domain requires zero attached regions, while
mock DMA admission requires an attached workload region. Device DMA release on
manager death remains independently covered by the earlier idle-domain manager
death gate with one live DMA mapping. The active gate therefore proves
concurrent active-domain and attached-device manager cleanup through MMIO; it
does not prove both mapping families in one process.

| Manager-death artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `a229ebb198b25fcc8a6c949ae5d8a1cecd1fb694488687681c9be8c86ebc530e` |
| `test-uapi-lifecycle` | `bc1cef91eec78743a6a4eef6519d7fd6471d7d965da0c742163d0b6e896f3409` |

| Manager-death gate | Result |
|---|---|
| Lifecycle suite | Pass from a clean module reload with manager and target CPUs 0/4/5 at `2026-12-12T02:51:13Z` |
| Active manager crash | Pass with one MMIO mapping per worker, zero DMA mappings, and device state `ACTIVE` before manager death |
| Terminal cleanup | Pass with normal quiesce sequence delta four, both workers terminal, manager in Linux mode, and domain terminal state |
| Device release | Pass with the prior device epoch returning `ENOENT` after manager death |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, busy delay 0, and recovery order 0 |
| Dmesg residue | Pass with `cpu_accel` count 9 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/life03-recovery-r1/life04-manager-death-r7.log`.
`P11-LIFE-04` is closed for this mock-provider manager-death control-plane
model. It does not exercise physical BARs, physical DMA, or a physical
dataplane, and does not claim Phase 11 completion.

## Descriptor-lifetime follow-up

The mock provider now takes kernel file references for supplied `iommufd` and
`device_fd` descriptors at attachment and drops only references it owns during
release. The lifecycle test supplies two test-only `eventfd` descriptors, closes
`iommufd` after preparation, transfers `device_fd` to a child with
`SCM_RIGHTS`, and closes the manager's local `device_fd` while the domain is
active. The child keeps the last userspace reference until the domain has
stopped, exited, and reset; the prior device epoch then returns `ENOENT`.

The active state is checked with the device `ACTIVE`, zero mappings, and the
domain `RUNNING` with no terminal workers. The same run stops and resets the
domain, releases the holder child, and reopens the manager only after release.
This proves mock file-reference ownership and clean epoch retirement; it does
not bind a real VFIO/IOMMUFD pair, expose physical BARs, permit physical DMA,
or implement a real dataplane.

| Descriptor-lifetime artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `5b8669902e92efe313f097d021406e62298f83f38031d5b28a07407b45df3024` |
| `test-uapi-lifecycle` | `f7885083e6e1fafa742280c5e10d8831a84509d0cef9d84989d463569ffb9089` |

| Descriptor-lifetime gate | Result |
|---|---|
| Simon-config `cpu_accel.ko` build | Pass |
| Focused `test-uapi-lifecycle` build | Pass |
| Lifecycle suite | Pass with target CPU 4 from a clean module reload at `2026-12-12T13:34:41Z` |
| Active descriptor exchange | Pass with the manager-side references closed, the child holding `device_fd`, device state `ACTIVE`, zero mappings, and domain state `RUNNING` |
| Release and epoch retirement | Pass with stop, exit, reset, child release, and prior epoch `ENOENT` |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, busy delay 0, recovery order 0, route CPU `-1`, active-event trigger 0, and event count 1 |
| Dmesg residue | Pass with `cpu_accel` count 47 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/life05-descriptor-r1/run-final.log`.
`P11-LIFE-05` is closed for this mock-provider descriptor-reference ownership
model. It does not exercise physical provider descriptors, physical BARs,
physical DMA, or a physical dataplane, and does not claim Phase 11 completion.

## Provider-timeout follow-up

The mock provider adds a test-only never-quiet mode and a bounded quiesce
timeout. In forced recovery, interrupt masking arms the synthetic busy state.
`begin_quiesce` then waits the configurable test-only interval, records one
busy interval and one timeout, and returns `-ETIMEDOUT` while retaining the busy
state. The terminal path requests provider reset, reset clears the synthetic
busy state, and DMA plus per-worker MMIO mappings are invalidated despite the
failed quiesce. The domain records terminal `ERROR` with result `-ETIMEDOUT`.

The SMP harness exposes
`--mock-device-quiesce-timeout-ms N`. The focused case requires a two-CPU
user-OSLAT mock-MMIO domain and a worker escape. It arms a 25 ms timeout and
requires one busy interval, four quiesce/unmap sequence steps, one timeout, and
the complete operation order: interrupt mask, begin quiesce, reset, DMA unmap,
and both MMIO unmaps. The ABI contract now verifies that a mock attach rejects
`iommufd` or `device_fd` values below `-1`, allowing valid file references to be
owned as required by the descriptor-lifecycle model.

| Provider-timeout artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `699e09dc03e8a521602487589e0ff7720c9b9af40e3a3cdf2c2087276e46994d` |
| `test-uapi-contract` | `86d4e1de35c9ce04ae2d16b1527f3886025b208cdba9da5c83e899e719ab43a4` |
| `test-uapi-lifecycle` | `f7885083e6e1fafa742280c5e10d8831a84509d0cef9d84989d463569ffb9089` |
| `cpu-accel-testctl` | `a36f885ea15271cbfb439781ccd712f17e250b98f79b66803c994bb60af95886` |

| Provider-timeout gate | Result |
|---|---|
| ABI contract | Pass at `2026-12-12T17:12:48Z` |
| Lifecycle suite | Pass with target CPU 4 |
| Focused never-quiet timeout | Pass with domain state `ERROR`, result `-ETIMEDOUT`, `busy_count=1`, `sequence=4`, `timeout_count=1`, operation order `0x3f`, two terminal workers, and Linux mode |
| Device cleanup | Pass with device state `FAILED`, result `-ETIMEDOUT`, zero DMA mappings, and zero MMIO mappings |
| Normal two-worker mock regression | Pass after the focused timeout run |
| Module and parameter residue | Pass with refcount 0, empty failure operation, busy delay 0, never-quiet mode false, timeout 0, timeout count 1, recovery order 0, route CPU `-1`, active-event trigger 0, and event count 1 |
| Dmesg residue | Pass with `cpu_accel` count 47 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/fault01-timeout-r1/regression-final.log`
and `focused-final.log`. `P11-FAULT-01` is closed for this synthetic
mock-provider timeout model. The bounded interval is supplied by a test
parameter, not hardware, and does not close `P11-FAULT-02`, `P11-FAULT-03`, any
physical-device gate, or Phase 11 completion.

## Reset-failure follow-up

Forced recovery now treats a provider reset error as terminal without skipping
mapping invalidation. The failed device path attempts reset only once, clears
live DMA and MMIO mappings, records the provider result, and marks the device
`FAILED`. The domain propagates that result as terminal `ERROR`; it does not
report recovery as successful.

The SMP harness exposes `--mock-device-fail-reset`. The focused case requires a
two-CPU user-OSLAT mock-MMIO domain, one worker escape, and reset failure. It
requires four quiesce/unmap sequence steps, a terminal two-worker domain with
result `-EIO`, Linux-mode workers, and a failed device with zero mappings.

| Reset-failure artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `a59bd0bf73f2acbce674e3eee92d6783fb62f2750a80290d429365ec27c3bda5` |
| `test-uapi-contract` | `86d4e1de35c9ce04ae2d16b1527f3886025b208cdba9da5c83e899e719ab43a4` |
| `test-uapi-lifecycle` | `f7885083e6e1fafa742280c5e10d8831a84509d0cef9d84989d463569ffb9089` |
| `cpu-accel-testctl` | `0623d96c7fe9913a982b8451847b59f223f941e730a601515a6eb60d4b6aac9f` |

| Reset-failure gate | Result |
|---|---|
| ABI contract | Pass at `2026-12-12T20:01:05Z` |
| Lifecycle suite | Pass with target CPU 4 |
| Focused provider reset failure | Pass with domain state `ERROR`, result `-EIO`, `sequence=4`, two terminal workers, one escaped worker, one complete worker, and Linux mode |
| Device cleanup | Pass with device state `FAILED`, result `-EIO`, zero DMA mappings, and zero MMIO mappings |
| Normal two-worker mock regression | Pass after the focused reset-failure run |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, busy delay 0, never-quiet mode false, timeout 0, timeout count 0, recovery order 0, route CPU `-1`, active-event trigger 0, and event count 1 |
| Dmesg residue | Pass with `cpu_accel` count 47 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/fault02-reset-r1/contract-final.log`,
`.../fault02-reset-r1/lifecycle-final.log`, `.../fault02-reset-r1/focused-final.log`,
and `.../fault02-reset-r1/normal-final.log`. `P11-FAULT-02` is closed for this
synthetic mock-provider reset-failure model. It does not exercise a physical
provider reset, physical device state, real DMA, or a real dataplane, does not
close `P11-FAULT-03`, any physical-device gate, or Phase 11 completion, and does
not claim successful recovery from the injected provider failure.

## Concurrent-failure follow-up

The focused overlap case combines one worker escape, a synthetic busy interval,
and injected DMA-unmap failure. The terminal path masks interrupts, begins
quiesce, resets once, attempts DMA unmap once, then removes both MMIO mappings.
The failed DMA mapping remains live and marked failed because provider unmap
did not succeed; recovery is not reported as successful. The domain records one
terminal `ERROR` result with `-EIO`, and both workers return to Linux.

The mock provider exposes test-only reset and DMA-unmap attempt counters. The
SMP harness combines `--smp-fail-worker`, `--mock-device-fail-unmap`, and
`--mock-device-dma-busy-delay-ms`. The focused case requires one busy interval,
three successful quiesce/unmap sequence steps, one reset attempt, one DMA-unmap
attempt, recovery order `0x37`, a two-worker terminal domain, Linux mode, and a
failed device with one DMA mapping and zero MMIO mappings.

| Concurrent-failure artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `d5b7fee7109a82789f09bbcdca57567a7bfddffe7576fa52db1b7d56e6736fe1` |
| `test-uapi-contract` | `86d4e1de35c9ce04ae2d16b1527f3886025b208cdba9da5c83e899e719ab43a4` |
| `test-uapi-lifecycle` | `f7885083e6e1fafa742280c5e10d8831a84509d0cef9d84989d463569ffb9089` |
| `cpu-accel-testctl` | `ee34ebebe2f1be1fe751918a9d1219e8823ef54726b65c703be2290b089812a8` |

| Concurrent-failure gate | Result |
|---|---|
| ABI contract | Pass at `2026-12-12T22:01:51Z` |
| Lifecycle suite | Pass with target CPU 4 |
| Focused worker and provider overlap | Pass with domain state `ERROR`, result `-EIO`, `busy_count=1`, `sequence=3`, order `0x37`, reset count delta 1, DMA-unmap count delta 1, two terminal workers, one escaped worker, one complete worker, and Linux mode |
| Device cleanup and explicit failure | Pass with device state `FAILED`, result `-EIO`, one live DMA mapping retained as failed, and zero MMIO mappings |
| Normal two-worker mock regression | Pass after the focused concurrent-failure run |
| Module and parameter residue | Pass with refcount 0, empty `mock_provider_fail_op`, busy delay 0, never-quiet mode false, timeout 0, timeout count 0, recovery order 0, route CPU `-1`, active-event trigger 0, and event count 1; attempt counters are cumulative and are checked with deltas |
| Dmesg residue | Pass with `cpu_accel` count 47 before and after; delta zero |

Remote evidence is retained in
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/fault03-concurrent-r1/contract-final.log`,
`.../fault03-concurrent-r1/lifecycle-final.log`, `.../fault03-concurrent-r1/focused-final.log`,
and `.../fault03-concurrent-r1/normal-final.log`. `P11-FAULT-03` is closed for
this synthetic mock-provider overlap model. It does not exercise physical
concurrency, physical provider reset or unmap semantics, real DMA, or a real
dataplane, does not close any physical-device or performance gate, does not
claim Phase 11 completion, and does not claim successful recovery from the
injected provider failure.

## Performance-baseline harness

`cpu-accel-testctl` adds `--mock-device-perf`. It is restricted to a healthy,
exactly four-CPU `user-oslat` domain and cannot be combined with failure,
MMIO-fault, admission-fault, quiesce-delay, timeout, reset-failure, or
unmap-failure modes.

The performance profile attaches the mock device, creates one DMA mapping,
creates four per-worker MMIO mappings, and verifies their prepared counts only
before domain activation. After the four sealed workers are running, the manager
issues no device ioctl. Each worker performs the fixed-width MMIO value check
and then enters the tight `user-oslat` loop. Device status is checked again
only after the workers stop and the control path removes every mapping.

`test-phase11-perf-gate.sh` runs the profile and requires:

- exactly four distinct, online, non-CPU0 workers and four successful worker
  records;
- one live DMA mapping and four live MMIO mappings before activation, followed
  by zero mappings after cleanup;
- zero context switches, migrations, owner IRQs, and user escapes in every
  worker;
- a valid architecture IRQ counter and a p99 tail no greater than
  `CPU_ACCEL_PHASE11_P99_THRESHOLD_NS`, defaulting to the Phase 10 declared
  review threshold of 64 ns; and
- unchanged synthetic-active-event trigger, routing-admission, and event-count
  state.

| Performance-harness gate | Result |
|---|---|
| `cpu-accel-testctl` build | Pass |
| `test-phase11-perf-gate.sh` shell syntax | Pass |
| `git diff --check` and strict diff checkpatch | Pass with 0 errors, 0 warnings, and 0 checks |
| CLI mode validation | Pass: a two-CPU request returns status 2 and explains that performance mode requires four CPUs |
| Simon four-CPU runtime | Pass at `2026-12-13T02:05:12Z` |
| Mapping lifecycle | Pass with `PREPARED`, one DMA mapping, and four MMIO mappings before activation; `ATTACHED` with zero mappings after cleanup |
| Four-worker latency | Pass with p99 32 ns and maxima 120, 220, 210, and 240 ns on CPUs 5, 7, 9, and 11 against the 64 ns threshold |
| Active-path hygiene | Pass with zero context switches, migrations, owner IRQs, and user escapes in all four workers; synthetic event-count state did not change |
| Module and log residue | Pass with refcount 0, active-event trigger 0, route CPU `-1`, event count 1, and 47 `cpu_accel` dmesg lines before and after |

The runtime used Simon kernel `7.3.0-accel-phase11-vfio-3`, CPUs 5, 7, 9,
and 11, a 60-second duration, a 1000 us period, and
`CPU_ACCEL_PHASE11_P99_THRESHOLD_NS=64`. The invocation pinned the control
process to housekeeping CPUs 0–3.

| Performance-baseline artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `77a8a65a1a0a67fc828a7389f9553489a10fb368188a047d1f81245b21500934` |
| `cpu-accel-testctl` | `46750bebdd665583a2046c01b4a00cabdb70f4865e17bf198f934ae9c7e8051f` |
| `test-phase11-perf-gate.sh` | `a997b16367cd9ccd7d258fa3a335866ebf376249c09cdf37489a947f5292858a` |
| `run-final.log` | `e3bc38f8ef37ce1aaa324a5fe627cc5e6a0822dc85fed43b40463c236b00b884` |

Remote evidence is retained at
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/perf01-baseline-r1/run-final.log`.
`P11-PERF-01` is closed for the mock-device baseline. It does not exercise a
physical BAR, physical DMA transaction, physical interrupt, or hardware
dataplane, and does not close `P11-PERF-02`, `P11-PERF-03`, any physical-device
gate, or Phase 11 completion.

## Regression gates

`test-uapi-lifecycle` now asks the selected ABI whether device commands are
available before entering the ABI 26 device-test sequence. ABI 24 therefore
retains manager-crash, descriptor, `execve`, and fork coverage without issuing
device commands. The lifecycle controller is also pinned to Linux CPU 0, so the
controller cannot be scheduled onto a target CPU that domain admission rejects.

| Regression-harness gate | Result |
|---|---|
| `test-uapi-lifecycle` build | Pass |
| `git diff --check` and strict diff checkpatch | Pass with 0 errors, 0 warnings, and 0 checks |
| Simon Phase 9 freeze gate | Pass at `2026-12-13T14:12:12Z` with ABI 24 selected |
| Simon Phase 10 SMP gate | Pass at `2026-12-13T14:12:01Z` with target CPUs 5 and 7 |
| Post-run residue | Pass with state `IDLE`, mode Linux, module refcount 0, and 47 `cpu_accel` dmesg lines before and after |

| Regression artifact | SHA-256 |
|---|---|
| `cpu_accel.ko` | `77a8a65a1a0a67fc828a7389f9553489a10fb368188a047d1f81245b21500934` |
| `cpu-accel-testctl` | `46750bebdd665583a2046c01b4a00cabdb70f4865e17bf198f934ae9c7e8051f` |
| `test-uapi-lifecycle` | `a1d15a1b6d48d2c40fc316cce686519605c28b2559829d9c3dca3edb68b1e8e0` |
| `test-phase9-freeze-gate.sh` | `ddfce44925909fe436b0de13d581f25e5bd6a4e9dd0d69e39c0418ab47ec1c1f` |
| `test-phase10-smp-gate.sh` | `5f83f5570c0a925252cb6e76f7272d04432aeb05765a3978f4cb05a78103e659` |
| `phase9-r4.log` | `b3dc6093d6e8a7d10a9f8177a85cc36bc3c73f43f1f3ac324229d644905da399` |
| `phase10-r4.log` | `87e83e0070a6766d8ca694a796824b0a1a9dc3d2ba646dd3b52e6aa86252cc15` |

Remote evidence is retained at
`/root/accel-phase11-vfio-r3-7.3.0-accel-phase11-vfio-3/reg01-72a1669-r1/phase9-r4.log`
and
`.../reg01-72a1669-r1/phase10-r4.log`.
`P11-REG-01` is closed for this branch. The regression result does not exercise
a physical provider or physical dataplane and does not close any
physical-device gate or Phase 11 completion.

## Evidence

Canonical remote evidence is retained under `/root/accel-phase11`:

- `/root/accel-phase11/logs/boot-verify.log`
- `/root/accel-phase11/logs/results.log`
- `/root/accel-phase11/logs/final-evidence.log`
- `/root/accel-phase11/logs/dmesg.log`
- `/root/accel-phase11/logs/kernel-journal.log`
- `/root/accel-phase11/SHA256SUMS`

The persistent Phase 10 default remains selected after the one-shot boot.
`/boot` retains 29 MiB free after the additive Phase 11 kernel and initramfs;
no old boot artifacts were removed.
