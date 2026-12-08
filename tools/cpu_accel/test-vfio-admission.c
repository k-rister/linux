// SPDX-License-Identifier: GPL-2.0-only

#include "cpu_accel.h"

#include <errno.h>
#include <fcntl.h>
#ifndef __user
#define __user
#endif
#include <linux/vfio.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void fail(const char *message)
{
	perror(message);
	exit(1);
}

int main(void)
{
	const char *device_path = getenv("CPU_ACCEL_VFIO_CDEV");
	const char *iommufd_path = getenv("CPU_ACCEL_IOMMUFD_DEVICE");
	struct vfio_device_bind_iommufd bind = {
		.argsz = sizeof(bind),
	};
	struct cpu_accel_abi_select abi_select = {
		.requested_abi = CPU_ACCEL_ABI_VERSION,
	};
	struct cpu_accel_device_attach attach = {
		.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
	};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_device_ref detach = {};
	struct cpu_accel_handle handle;
	int iommufd;
	int device_fd;

	if (!device_path || !*device_path) {
		fprintf(stderr,
			"CPU_ACCEL_VFIO_CDEV must name a VFIO device cdev\n");
		return 2;
	}
	if (!iommufd_path || !*iommufd_path)
		iommufd_path = "/dev/iommu";

	iommufd = open(iommufd_path, O_RDWR | O_CLOEXEC);
	if (iommufd < 0)
		fail("open IOMMUFD");
	device_fd = open(device_path, O_RDWR | O_CLOEXEC);
	if (device_fd < 0)
		fail("open VFIO device cdev");

	bind.iommufd = iommufd;
	if (ioctl(device_fd, VFIO_DEVICE_BIND_IOMMUFD, &bind) < 0)
		fail("bind VFIO device to IOMMUFD");

	if (cpu_accel_open(&handle) < 0)
		fail("open cpu accelerator");
	if (cpu_accel_set_abi_version(&handle, &abi_select) < 0)
		fail("select ABI 26");

	attach.iommufd = iommufd;
	attach.device_fd = device_fd;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach VFIO admission profile");

	capabilities.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
		  &capabilities) < 0)
		fail("get VFIO admission capabilities");
	if (capabilities.provider !=
	    CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD ||
	    capabilities.iova_start || capabilities.iova_end ||
	    capabilities.max_dma_mapping_bytes ||
	    capabilities.max_mmio_mapping_bytes ||
	    capabilities.max_dma_mappings ||
	    capabilities.max_mmio_mappings ||
	    capabilities.supported_dma_directions ||
	    capabilities.max_bar_index) {
		fprintf(stderr, "invalid admission-only capabilities\n");
		return 1;
	}

	detach.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_DETACH, &detach) < 0)
		fail("detach VFIO admission profile");

	cpu_accel_close(&handle);
	close(device_fd);
	close(iommufd);
	return 0;
}
