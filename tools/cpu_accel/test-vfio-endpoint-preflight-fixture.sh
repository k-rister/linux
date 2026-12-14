#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only

set -eu

script_dir=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
preflight=$script_dir/test-vfio-endpoint-preflight.sh
work=$(mktemp -d /tmp/cpu-accel-vfio-preflight.XXXXXX)
pci=0000:2e:00.0

fail()
{
	echo "cpu_accel VFIO endpoint preflight fixture test: $*" >&2
	exit 1
}

cleanup()
{
	status=$?
	trap - EXIT
	rm -rf "$work"
	exit "$status"
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM

create_fixture()
{
	fixture=$1
	root=$fixture/sys
	device=$root/bus/pci/devices/$pci
	group_devices=$root/kernel/iommu_groups/42/devices

	mkdir -p "$device" "$group_devices" "$fixture/dev/vfio/devices" "$fixture/bin"
	fixture_name=${fixture##*/}
	printf '%s\n' 0x10ee > "$device/vendor"
	printf '%s\n' 0x0007 > "$device/device"
	printf '%s\n' 0xff0000 > "$device/class"
	printf '%s\n' 0x1022 > "$device/subsystem_vendor"
	printf '%s\n' 0x0005 > "$device/subsystem_device"
	printf '%s\n' flr > "$device/reset_method"
	printf '%s\n' '0x0000000010000000 0x0000000010000fff 0x0000000000040200' \
		> "$device/resource"
	unused_bar=1
	while [ "$unused_bar" -lt 6 ]; do
		printf '%s\n' '0x0000000000000000 0x0000000000000000 0x0000000000000000' \
			>> "$device/resource"
		unused_bar=$((unused_bar + 1))
	done
	ln -s "$root/kernel/iommu_groups/42" "$device/iommu_group"
	ln -s "$root/bus/pci/devices/$pci" "$group_devices/$pci"
	ln -s "$root/bus/pci/drivers/vfio-pci" "$device/driver"
	ln -s /dev/null "$fixture/dev/vfio/42"
	ln -s /dev/null "$fixture/dev/vfio/devices/vfio0"
	mkdir -p "$device/msi_irqs"
	printf '%s\n' 42 > "$device/msi_irqs/42"

	cat > "$work/lspci-$fixture_name.txt" <<'EOF'
10ee:0007 Xilinx Corporation Default PCIe endpoint ID
	Subsystem: Xilinx AC701
	Control: I/O- Mem+ BusMaster- SpecCycle- MemWINV- VGASnoop- ParErr- Stepping- SERR- FastB2B-
	Status: Cap+ 66MHz- UDF- FastB2B- ParErr- DEVSEL=fast >TAbort- <TAbort- <MAbort- >SERR- <PERR-
	Region 0: Memory at 268435456 (32-bit, non-prefetchable) [size=4K]
	Capabilities: [60] MSI-X: Enable+ Count=1 Maskable+ Vector-
	Capabilities: [80] Express Endpoint, MSI 00
EOF
	cat > "$fixture/bin/lspci" <<EOF
#!/bin/sh
cat "\${CPU_ACCEL_TEST_LSPCI_OUTPUT:?}"
EOF
	chmod +x "$fixture/bin/lspci"
}

copy_fixture()
{
	destination=$1

	cp -a "$base" "$destination"
	cp "$work/lspci-base.txt" "$work/lspci-${destination##*/}.txt"
}

run_preflight()
{
	fixture=$1

	CPU_ACCEL_SYSFS_ROOT="$fixture/sys" \
	CPU_ACCEL_DEVFS_ROOT="$fixture/dev" \
	CPU_ACCEL_VFIO_CDEV="$fixture/dev/vfio/devices/vfio0" \
	CPU_ACCEL_ENDPOINT_IDS=10ee:0007 \
	CPU_ACCEL_ENDPOINT_SUBSYSTEM_IDS=1022:0005 \
	CPU_ACCEL_ENDPOINT_CLASS=ff0000 \
	CPU_ACCEL_ENDPOINT_MIN_BAR_BYTES=4096 \
	CPU_ACCEL_TEST_LSPCI_OUTPUT="$work/lspci-${fixture##*/}.txt" \
	PATH="$fixture/bin:$PATH" \
	"$preflight" "$pci"
}

expect_pass()
{
	fixture=$1

	if ! output=$(run_preflight "$fixture" 2>&1); then
		printf '%s\n' "$output" >&2
		fail "positive fixture unexpectedly failed"
	fi
	printf '%s\n' "$output" | grep -q '^ENDPOINT_GENERIC_PREFLIGHT=PASS$' || \
		fail "positive fixture did not report the preflight pass marker"
	printf '%s\n' "$output" | grep -q \
		'^pci=0000:2e:00.0 ids=10ee:0007 subsystem=1022:0005 class=ff0000 iommu_group=42$' || \
		fail "positive fixture identity line is incorrect"
}

expect_fail()
{
	fixture=$1
	expected=$2

	if output=$(run_preflight "$fixture" 2>&1); then
		printf '%s\n' "$output" >&2
		fail "negative fixture unexpectedly passed: $fixture"
	fi
	printf '%s\n' "$output" | grep -F "$expected" >/dev/null || \
		fail "negative fixture did not report: $expected"
}

base=$work/base
create_fixture "$base"
expect_pass "$base"

identity_mismatch=$work/identity-mismatch
copy_fixture "$identity_mismatch"
printf '%s\n' 0x0008 > "$identity_mismatch/sys/bus/pci/devices/$pci/device"
expect_fail "$identity_mismatch" 'device identity 10ee:0008 does not match 10ee:0007'

subsystem_mismatch=$work/subsystem-mismatch
copy_fixture "$subsystem_mismatch"
printf '%s\n' 0x0006 > "$subsystem_mismatch/sys/bus/pci/devices/$pci/subsystem_device"
expect_fail "$subsystem_mismatch" \
	'device subsystem 1022:0006 does not match 1022:0005'

class_mismatch=$work/class-mismatch
copy_fixture "$class_mismatch"
printf '%s\n' 0x020000 > "$class_mismatch/sys/bus/pci/devices/$pci/class"
expect_fail "$class_mismatch" 'device class 020000 does not match ff0000'

group_not_isolated=$work/group-not-isolated
copy_fixture "$group_not_isolated"
mkdir -p "$group_not_isolated/sys/bus/pci/devices/0000:2e:00.1"
ln -s "$group_not_isolated/sys/bus/pci/devices/0000:2e:00.1" \
	"$group_not_isolated/sys/kernel/iommu_groups/42/devices/0000:2e:00.1"
expect_fail "$group_not_isolated" 'IOMMU group 42 contains 2 devices; expected one'

wrong_driver=$work/wrong-driver
copy_fixture "$wrong_driver"
rm "$wrong_driver/sys/bus/pci/devices/$pci/driver"
expect_fail "$wrong_driver" 'PCI device is not bound to vfio-pci (driver=none)'

missing_cdev=$work/missing-cdev
copy_fixture "$missing_cdev"
rm "$missing_cdev/dev/vfio/devices/vfio0"
expect_fail "$missing_cdev" 'VFIO device cdev is unavailable'

bar_too_small=$work/bar-too-small
copy_fixture "$bar_too_small"
printf '%s\n' '0x0000000010000000 0x0000000010000000 0x0000000000040200' \
	> "$bar_too_small/sys/bus/pci/devices/$pci/resource"
expect_fail "$bar_too_small" \
	'device has no page-aligned memory BAR of at least 4096 bytes'

unmaskable_irq=$work/unmaskable-irq
copy_fixture "$unmaskable_irq"
	sed 's/Maskable+/Maskable-/' "$work/lspci-base.txt" \
		> "$work/lspci-unmaskable-irq.txt"
expect_fail "$unmaskable_irq" 'device interrupts are not generically maskable'

no_reset=$work/no-reset
copy_fixture "$no_reset"
printf '%s\n' none > "$no_reset/sys/bus/pci/devices/$pci/reset_method"
expect_fail "$no_reset" 'device has no bounded reset method'

sriov_enabled=$work/sriov-enabled
copy_fixture "$sriov_enabled"
printf '%s\n' 1 > "$sriov_enabled/sys/bus/pci/devices/$pci/sriov_totalvfs"
expect_fail "$sriov_enabled" 'endpoint exposes SR-IOV virtual functions (1)'

echo "ENDPOINT_PREFLIGHT_FIXTURE_TEST=PASS"
