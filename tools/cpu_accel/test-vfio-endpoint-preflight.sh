#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only

set -eu

expected_ids=${CPU_ACCEL_ENDPOINT_IDS:-}
expected_subsystem_ids=${CPU_ACCEL_ENDPOINT_SUBSYSTEM_IDS:-}
expected_class=${CPU_ACCEL_ENDPOINT_CLASS:-}
min_bar_bytes=${CPU_ACCEL_ENDPOINT_MIN_BAR_BYTES:-4096}
vfio_cdev=${CPU_ACCEL_VFIO_CDEV:-}
sysfs_root=${CPU_ACCEL_SYSFS_ROOT:-/sys}
devfs_root=${CPU_ACCEL_DEVFS_ROOT:-/dev}

fail()
{
	echo "cpu_accel VFIO endpoint preflight: $*" >&2
	exit 1
}

usage()
{
	echo "usage: $0 PCI_ADDRESS" >&2
	exit 2
}

[ "$#" -eq 1 ] || usage
pci=$1
case "$expected_ids" in
[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
*)
	fail "CPU_ACCEL_ENDPOINT_IDS must use the vendor:device format (for example, 8086:1563)"
	;;
esac
case "$min_bar_bytes" in
*[!0-9]*|0) fail "minimum BAR size must be a positive integer" ;;
esac
case "$expected_subsystem_ids" in
'') ;;
[0-9a-f][0-9a-f][0-9a-f][0-9a-f]:[0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
*)
	fail "CPU_ACCEL_ENDPOINT_SUBSYSTEM_IDS must use the vendor:device format or be empty"
	;;
esac
case "$expected_class" in
'') ;;
[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
*)
	fail "CPU_ACCEL_ENDPOINT_CLASS must use six lowercase hex digits or be empty"
	;;
esac
printf '%s\n' "$pci" | grep -Eq \
	'^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$' || \
	fail "invalid PCI address: $pci"

for required_command in cat grep lspci readlink; do
	command -v "$required_command" >/dev/null 2>&1 || \
		fail "required command is unavailable: $required_command"
done

device=$sysfs_root/bus/pci/devices/$pci
[ -d "$device" ] || fail "PCI device is unavailable: $pci"
[ -L "$device/iommu_group" ] || fail "PCI device has no IOMMU group"

vendor=$(cat "$device/vendor")
device_id=$(cat "$device/device")
class=$(cat "$device/class")
vendor=${vendor#0x}
device_id=${device_id#0x}
class_id=${class#0x}
[ "$expected_ids" = "$vendor:$device_id" ] || \
	fail "device identity $vendor:$device_id does not match $expected_ids"

if [ -n "$expected_class" ]; then
	[ "$expected_class" = "$class_id" ] || \
		fail "device class $class_id does not match $expected_class"
fi

subsystem_vendor=$(cat "$device/subsystem_vendor")
subsystem_device=$(cat "$device/subsystem_device")
subsystem_vendor=${subsystem_vendor#0x}
subsystem_device=${subsystem_device#0x}
if [ -n "$expected_subsystem_ids" ]; then
	[ "$expected_subsystem_ids" = "$subsystem_vendor:$subsystem_device" ] || \
		fail "device subsystem $subsystem_vendor:$subsystem_device does not match $expected_subsystem_ids"
fi

class_major=$((class >> 16))
case "$class_major" in
1|2|3|6|12)
	fail "device class $class is excluded from the full-device profile"
	;;
esac

group_link=$(readlink "$device/iommu_group")
group=${group_link##*/}
group_devices=$sysfs_root/kernel/iommu_groups/$group/devices
[ -d "$group_devices" ] || fail "IOMMU group $group has no device directory"
group_count=0
for group_device in "$group_devices"/*; do
	[ -e "$group_device" ] || fail "IOMMU group $group is empty"
	group_count=$((group_count + 1))
done
[ "$group_count" -eq 1 ] || \
	fail "IOMMU group $group contains $group_count devices; expected one"

driver=none
if [ -L "$device/driver" ]; then
	driver_link=$(readlink "$device/driver")
	driver=${driver_link##*/}
fi
[ "$driver" = vfio-pci ] || \
	fail "PCI device is not bound to vfio-pci (driver=$driver)"
[ -c "$devfs_root/vfio/$group" ] || \
	fail "VFIO group cdev is unavailable: /dev/vfio/$group"
if [ -n "$vfio_cdev" ]; then
	[ -c "$vfio_cdev" ] || fail "VFIO device cdev is unavailable: $vfio_cdev"
fi

qualifying_bars=0
largest_bar_bytes=0
bar_index=0
while [ "$bar_index" -lt 6 ] && read -r start end flags; do
	flags=$((flags))
	if [ $((flags & 0x200)) -ne 0 ]; then
		start=$((start))
		end=$((end))
		size=$((end - start + 1))
		if [ "$size" -ge "$min_bar_bytes" ] && \
		   [ $((start % 4096)) -eq 0 ] && [ $((size % 4096)) -eq 0 ]; then
			qualifying_bars=$((qualifying_bars + 1))
			if [ "$size" -gt "$largest_bar_bytes" ]; then
				largest_bar_bytes=$size
			fi
		fi
	fi
	bar_index=$((bar_index + 1))
done < "$device/resource"
[ "$qualifying_bars" -gt 0 ] || \
	fail "device has no page-aligned memory BAR of at least $min_bar_bytes bytes"

if [ -r "$device/sriov_totalvfs" ]; then
	sriov_totalvfs=$(cat "$device/sriov_totalvfs")
	[ "$sriov_totalvfs" -eq 0 ] || \
		fail "endpoint exposes SR-IOV virtual functions ($sriov_totalvfs)"
fi

irq_count=0
if [ -d "$device/msi_irqs" ]; then
	for irq in "$device/msi_irqs"/*; do
		if [ -e "$irq" ]; then
			irq_count=$((irq_count + 1))
		fi
	done
fi
lspci_output=$(lspci -s "$pci" -vv)
if [ "$irq_count" -gt 0 ]; then
	echo "$lspci_output" | grep -Eq 'Capabilities: \[[^]]+\] MSI(-X)?:' || \
		fail "device reports MSI IRQs without an MSI/MSI-X capability"
	echo "$lspci_output" | grep -Eq \
		'Capabilities: \[[^]]+\] MSI(-X)?:.*Maskable\+' || \
		fail "device interrupts are not generically maskable"
fi

[ -r "$device/reset_method" ] || \
	fail "device has no reset_method sysfs attribute"
reset_method=$(cat "$device/reset_method")
case "$reset_method" in
''|none|na|NA)
	fail "device has no bounded reset method"
	;;
esac

echo "pci=$pci ids=$vendor:$device_id subsystem=$subsystem_vendor:$subsystem_device class=$class_id iommu_group=$group"
echo "driver=$driver reset_method=$reset_method"
echo "qualifying_memory_bars=$qualifying_bars"
echo "largest_bar_bytes=$largest_bar_bytes"
echo "msi_irq_count=$irq_count"
echo "ENDPOINT_GENERIC_PREFLIGHT=PASS"
echo "ENDPOINT_DEVICE_PROFILE=REQUIRED"
