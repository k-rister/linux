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
#include <string.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char *message)
{
	perror(message);
	exit(1);
}

static void expect_errno(int result, int expected, const char *message)
{
	if (result != -1 || errno != expected) {
		fprintf(stderr, "%s: expected %s, got result %d errno %d (%s)\n",
			message, strerror(expected), result, errno,
			strerror(errno));
		exit(1);
	}
}

static void assert_not_attached(const struct cpu_accel_handle *handle)
{
	struct cpu_accel_device_capabilities capabilities = {
		.device_epoch = 1,
	};
	int result;

	errno = 0;
	result = ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
		       &capabilities);
	expect_errno(result, ENOENT,
		     "failed attach left cpu accelerator unattached");
}

static void expect_attach_failure(const struct cpu_accel_handle *handle,
				  int iommufd, int device_fd,
				  int expected_errno, const char *message)
{
	struct cpu_accel_device_attach attach = {
		.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
		.iommufd = iommufd,
		.device_fd = device_fd,
	};
	int result;

	errno = 0;
	result = ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach);
	expect_errno(result, expected_errno, message);
	if (attach.device_epoch) {
		fprintf(stderr, "%s: failed attach returned an epoch\n", message);
		exit(1);
	}
	assert_not_attached(handle);
}

static void
verify_admission_capabilities(const struct cpu_accel_handle *handle,
			      uint64_t device_epoch)
{
	struct cpu_accel_device_capabilities capabilities = {
		.device_epoch = device_epoch,
	};

	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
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
		exit(1);
	}
}

int main(void)
{
	const char *device_path = getenv("CPU_ACCEL_VFIO_CDEV");
	const char *iommufd_path = getenv("CPU_ACCEL_IOMMUFD_DEVICE");
	const char *group_path = getenv("CPU_ACCEL_VFIO_GROUP");
	const char *wrong_device_path = getenv("CPU_ACCEL_VFIO_WRONG_CDEV");
	struct vfio_device_bind_iommufd bind = {
		.argsz = sizeof(bind),
	};
	struct cpu_accel_abi_select abi_select = {
		.requested_abi = CPU_ACCEL_ABI_VERSION,
	};
	struct cpu_accel_device_attach attach = {
		.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
	};
	struct cpu_accel_device_ref detach = {};
	struct cpu_accel_handle handle;
	struct cpu_accel_handle exclusive_handle;
	int iommufd;
	int mismatched_iommufd;
	int device_fd;
	int group_fd = -1;
	int non_vfio_fd;
	int stale_fd;
	int wrong_device_fd = -1;
	pid_t exclusive_child;
	int exclusive_status;

	if (!device_path || !*device_path) {
		fprintf(stderr,
			"CPU_ACCEL_VFIO_CDEV must name a VFIO device cdev\n");
		return 2;
	}
	if (!iommufd_path || !*iommufd_path)
		iommufd_path = "/dev/iommu";

	if (group_path && !*group_path)
		group_path = NULL;
	if (wrong_device_path && !*wrong_device_path)
		wrong_device_path = NULL;

	iommufd = open(iommufd_path, O_RDWR | O_CLOEXEC);
	if (iommufd < 0)
		fail("open IOMMUFD");
	mismatched_iommufd = open(iommufd_path, O_RDWR | O_CLOEXEC);
	if (mismatched_iommufd < 0)
		fail("open mismatched IOMMUFD");
	if (group_path) {
		group_fd = open(group_path, O_RDWR | O_CLOEXEC);
		if (group_fd < 0)
			fail("open VFIO group");
	}
	if (cpu_accel_open(&handle) < 0)
		fail("open cpu accelerator");
	if (cpu_accel_set_abi_version(&handle, &abi_select) < 0)
		fail("select ABI 26");
	if (group_fd >= 0) {
		expect_attach_failure(&handle, iommufd, group_fd, EBADFD,
				      "reject VFIO group descriptor");
		close(group_fd);
		group_fd = -1;
	}
	device_fd = open(device_path, O_RDWR | O_CLOEXEC);
	if (device_fd < 0)
		fail("open VFIO device cdev");
	if (wrong_device_path) {
		wrong_device_fd = open(wrong_device_path, O_RDWR | O_CLOEXEC);
		if (wrong_device_fd < 0)
			fail("open wrong VFIO device cdev");
	}
	non_vfio_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (non_vfio_fd < 0)
		fail("open non-VFIO descriptor");
	stale_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (stale_fd < 0)
		fail("open stale descriptor");
	if (close(stale_fd) < 0)
		fail("close stale descriptor");

	bind.iommufd = iommufd;
	if (ioctl(device_fd, VFIO_DEVICE_BIND_IOMMUFD, &bind) < 0)
		fail("bind VFIO device to IOMMUFD");
	expect_attach_failure(&handle, iommufd, non_vfio_fd, EBADFD,
			      "reject non-VFIO descriptor");
	expect_attach_failure(&handle, iommufd, stale_fd, EBADF,
			      "reject stale descriptor");
	if (wrong_device_fd >= 0) {
		expect_attach_failure(&handle, iommufd, wrong_device_fd,
				      EOPNOTSUPP,
				      "reject unsupported VFIO device");
		puts("ADMISSION_WRONG_CDEV=PASS");
		close(wrong_device_fd);
		wrong_device_fd = -1;
	}
	expect_attach_failure(&handle, mismatched_iommufd, device_fd, EXDEV,
			      "reject mismatched IOMMUFD context");

	attach.iommufd = iommufd;
	attach.device_fd = device_fd;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach VFIO admission profile");

	verify_admission_capabilities(&handle, attach.device_epoch);

	exclusive_child = fork();
	if (exclusive_child < 0)
		fail("fork exclusive VFIO manager");
	if (!exclusive_child) {
		errno = 0;
		if (cpu_accel_open(&exclusive_handle) == 0) {
			cpu_accel_close(&exclusive_handle);
			_exit(1);
		}
		if (errno != EBUSY)
			_exit(1);
		_exit(0);
	}
	if (waitpid(exclusive_child, &exclusive_status, 0) < 0)
		fail("wait for exclusive VFIO manager");
	if (!WIFEXITED(exclusive_status) || WEXITSTATUS(exclusive_status)) {
		fprintf(stderr, "exclusive VFIO manager open was not rejected\n");
		exit(1);
	}
	puts("ADMISSION_EXCLUSIVE=PASS");

	{
		struct cpu_accel_device_attach duplicate_attach = {
			.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
			.iommufd = iommufd,
			.device_fd = device_fd,
		};
		int result;

		errno = 0;
		result = ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
			       &duplicate_attach);
		expect_errno(result, EBUSY, "reject duplicate VFIO attachment");
		verify_admission_capabilities(&handle, attach.device_epoch);
	}

	puts("ADMISSION_NEGATIVE=PASS");

	detach.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_DETACH, &detach) < 0)
		fail("detach VFIO admission profile");

	cpu_accel_close(&handle);
	close(non_vfio_fd);
	close(device_fd);
	close(mismatched_iommufd);
	close(iommufd);
	return 0;
}
