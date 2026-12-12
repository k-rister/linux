// SPDX-License-Identifier: GPL-2.0-only

#include "cpu_accel.h"

#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

_Static_assert(sizeof(struct cpu_accel_spsc_queue) ==
	       CPU_ACCEL_SPSC_SLOTS_OFFSET,
	       "SPSC queue fixed header must be 256 bytes");
_Static_assert(sizeof(struct cpu_accel_spsc_producer_line) ==
	       CPU_ACCEL_SPSC_CACHE_LINE,
	       "SPSC producer line must be cache-line sized");
_Static_assert(sizeof(struct cpu_accel_spsc_consumer_line) ==
	       CPU_ACCEL_SPSC_CACHE_LINE,
	       "SPSC consumer line must be cache-line sized");
_Static_assert(offsetof(struct cpu_accel_spsc_queue, slots) ==
	       CPU_ACCEL_SPSC_SLOTS_OFFSET,
	       "SPSC slots must begin after four cache lines");

static void fail(const char *message)
{
	perror(message);
	exit(1);
}

static void expect_ioctl_failure(const char *message, int result, int expected)
{
	if (!result) {
		fprintf(stderr, "%s unexpectedly succeeded\n", message);
		exit(1);
	}
	if (errno != expected) {
		fprintf(stderr, "%s returned errno %d, expected %d\n",
			message, errno, expected);
		exit(1);
	}
}

static void set_mock_provider_fail_op(const char *operation)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_fail_op";
	FILE *parameter = fopen(path, "w");
	int write_result;
	int close_result;

	if (!parameter)
		fail("set mock provider failure operation");
	write_result = fprintf(parameter, "%s\n", operation ? operation : "");
	close_result = fclose(parameter);
	if (write_result < 0 || close_result) {
		errno = errno ? errno : EIO;
		fail("set mock provider failure operation");
	}
}

static unsigned int test_target_cpu(void)
{
	cpu_set_t allowed;
	const char *target_env = getenv("CPU_ACCEL_UAPI_CPU");
	unsigned long target;
	char *end = NULL;
	int current_cpu = sched_getcpu();

	if (target_env && *target_env) {
		errno = 0;
		target = strtoul(target_env, &end, 10);
		if (errno || !end || *end || target >= CPU_SETSIZE) {
			errno = EINVAL;
			fail("parse CPU_ACCEL_UAPI_CPU");
		}
		return target;
	}
	if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0)
		fail("get test CPU affinity");
	for (unsigned int cpu = 1; cpu < CPU_SETSIZE; cpu++) {
		if (CPU_ISSET(cpu, &allowed) && (int)cpu != current_cpu)
			return cpu;
	}
	return 0;
}

static void test_abi_negotiation(struct cpu_accel_handle *handle)
{
	struct cpu_accel_abi_info info = {};
	struct cpu_accel_abi_select select = {
		.requested_abi = CPU_ACCEL_ABI_MIN_VERSION,
	};

	if (cpu_accel_get_abi_info(handle, &info) < 0)
		fail("get ABI info");
	if (info.current_abi != CPU_ACCEL_ABI_VERSION ||
	    info.min_abi != CPU_ACCEL_ABI_MIN_VERSION ||
	    info.max_abi != CPU_ACCEL_ABI_VERSION ||
	    info.selected_abi != CPU_ACCEL_ABI_VERSION) {
		fprintf(stderr, "invalid ABI info\n");
		exit(1);
	}
	if (cpu_accel_set_abi_version(handle, &select) < 0)
		fail("select ABI 23");
	if (select.selected_abi != CPU_ACCEL_ABI_MIN_VERSION) {
		fprintf(stderr, "ABI 23 was not selected\n");
		exit(1);
	}
	if (handle->shared->abi_version != CPU_ACCEL_ABI_MIN_VERSION) {
		fprintf(stderr, "shared mapping did not report ABI 23\n");
		exit(1);
	}
	select.requested_abi = CPU_ACCEL_ABI_VERSION;
	if (cpu_accel_set_abi_version(handle, &select) < 0)
		fail("select current ABI");
	if (select.selected_abi != CPU_ACCEL_ABI_VERSION) {
		fprintf(stderr, "current ABI was not selected\n");
		exit(1);
	}
	if (handle->shared->abi_version != CPU_ACCEL_ABI_VERSION) {
		fprintf(stderr, "shared mapping did not report current ABI\n");
		exit(1);
	}
}

static void test_invalid_domain_config(struct cpu_accel_handle *handle,
				       unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 100000000,
		.period_ns = 1000000,
	};
	struct cpu_accel_domain_status status = {};

	if (!cpu)
		return;
	config.cpus[0] = cpu;
	config.reserved = 1;
	errno = 0;
	expect_ioctl_failure("configure domain with reserved word",
			     cpu_accel_domain_config(handle, &config), EINVAL);
	config.reserved = 0;
	config.reserved_words[0] = 1;
	errno = 0;
	expect_ioctl_failure("configure domain with reserved array word",
			     cpu_accel_domain_config(handle, &config), EINVAL);
	config.reserved_words[0] = 0;

	status.reserved = 1;
	errno = 0;
	expect_ioctl_failure("get domain status with reserved word",
			     cpu_accel_domain_status(handle, &status), EINVAL);
	config.cpu_count = 2;
	config.cpus[1] = cpu;
	errno = 0;
	expect_ioctl_failure("configure domain with repeated CPU",
			     cpu_accel_domain_config(handle, &config), EINVAL);
	config.cpus[0] = 0;
	config.cpus[1] = cpu;
	errno = 0;
	expect_ioctl_failure("configure domain with CPU 0",
			     cpu_accel_domain_config(handle, &config), EINVAL);
}

static void test_invalid_domain_worker_escape(struct cpu_accel_handle *handle)
{
	struct cpu_accel_domain_worker_escape escape = {};

	escape.reserved = 1;
	errno = 0;
	expect_ioctl_failure("escape domain worker with reserved word",
			     cpu_accel_domain_worker_escape(handle, &escape),
			     EINVAL);
	escape.reserved = 0;
	escape.worker_index = CPU_ACCEL_MAX_WORKERS;
	errno = 0;
	expect_ioctl_failure("escape invalid domain worker",
			     cpu_accel_domain_worker_escape(handle, &escape),
			     EINVAL);
}

static void test_device_contract(struct cpu_accel_handle *handle)
{
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_device_dma_map dma_map = {};
	struct cpu_accel_device_mapping_ref mapping_ref = {};
	struct cpu_accel_device_mapping_info mapping_info = {};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_ref detach = {};
	struct cpu_accel_region_create region_create = {
		.size_bytes = 4096,
		.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
		.numa_node = -1,
	};
	struct cpu_accel_region_ref region_ref = {};
	void *region_mapping;
	uint64_t device_epoch;
	uint32_t mmio_mapping_id;
	uint64_t mmio_mmap_token;
	struct cpu_accel_abi_select select = {
		.requested_abi = CPU_ACCEL_ABI_DOMAIN_VERSION,
	};

	if (cpu_accel_set_abi_version(handle, &select) < 0)
		fail("select ABI 25 for device gating");
	errno = 0;
	expect_ioctl_failure("attach device without ABI 26",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EOPNOTSUPP);
	select.requested_abi = CPU_ACCEL_ABI_VERSION;
	if (cpu_accel_set_abi_version(handle, &select) < 0)
		fail("select ABI 26 for device contract");

	attach.flags = 1;
	errno = 0;
	expect_ioctl_failure("attach device with unknown flag",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.flags = 0;
	attach.reserved_words[0] = 1;
	errno = 0;
	expect_ioctl_failure("attach device with reserved word",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.reserved_words[0] = 0;
	attach.device_epoch = 1;
	errno = 0;
	expect_ioctl_failure("attach device with output epoch set",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.device_epoch = 0;
	attach.provider = UINT32_MAX;
	errno = 0;
	expect_ioctl_failure("attach device with invalid provider",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD;
	errno = 0;
	expect_ioctl_failure("attach VFIO provider without descriptors",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK;
	attach.iommufd = -2;
	errno = 0;
	expect_ioctl_failure("attach mock device with invalid iommufd",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.iommufd = -1;
	attach.device_fd = -2;
	errno = 0;
	expect_ioctl_failure("attach mock device with invalid device_fd",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EINVAL);
	attach.device_fd = -1;

	set_mock_provider_fail_op("validate_attach");
	errno = 0;
	expect_ioctl_failure("attach mock device with provider failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EIO);
	set_mock_provider_fail_op(NULL);

	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach mock device");
	if (!attach.device_epoch) {
		fprintf(stderr, "device epoch was not returned\n");
		exit(1);
	}
	device_epoch = attach.device_epoch;
	attach.device_epoch = 0;
	errno = 0;
	expect_ioctl_failure("attach second device",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
				   &attach), EBUSY);
	attach.device_epoch = device_epoch;

	capabilities.device_epoch = attach.device_epoch;
	capabilities.reserved = 1;
	errno = 0;
	expect_ioctl_failure("get device capabilities with reserved word",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), EINVAL);
	capabilities.reserved = 0;
	capabilities.device_epoch = attach.device_epoch - 1;
	errno = 0;
	expect_ioctl_failure("get device capabilities with stale epoch",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), EINVAL);
	capabilities.device_epoch = attach.device_epoch;
	capabilities.flags = 1;
	errno = 0;
	expect_ioctl_failure("get device capabilities with output flag set",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), EINVAL);
	capabilities.flags = 0;
	set_mock_provider_fail_op("fill_capabilities");
	errno = 0;
	expect_ioctl_failure("get device capabilities with provider failure",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), EIO);
	set_mock_provider_fail_op(NULL);
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
		  &capabilities) < 0)
		fail("get mock device capabilities");
	capabilities.device_epoch = attach.device_epoch - 1;
	errno = 0;
	expect_ioctl_failure("get device capabilities with stale epoch",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), EINVAL);
	capabilities.device_epoch = attach.device_epoch;
	if (capabilities.provider != CPU_ACCEL_DEVICE_PROVIDER_MOCK ||
	    capabilities.max_dma_mappings !=
	    CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS ||
	    capabilities.max_mmio_mappings !=
	    CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS ||
	    capabilities.max_mmio_mapping_bytes != 4096 ||
	    capabilities.max_bar_index != 0 ||
	    capabilities.supported_dma_directions !=
	    ((1U << CPU_ACCEL_DMA_DIRECTION_TO_DEVICE) |
	     (1U << CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE) |
	     (1U << CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL))) {
		fprintf(stderr, "invalid mock device capabilities\n");
		exit(1);
	}

	status.device_epoch = attach.device_epoch;
	status.reserved_words[0] = 1;
	errno = 0;
	expect_ioctl_failure("get device status with reserved word",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS,
				   &status), EINVAL);
	status.reserved_words[0] = 0;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get mock device status");
	if (status.provider != CPU_ACCEL_DEVICE_PROVIDER_MOCK ||
	    status.state != CPU_ACCEL_DEVICE_STATE_ATTACHED ||
	    status.dma_mapping_count || status.mmio_mapping_count) {
		fprintf(stderr, "invalid initial mock device status\n");
		exit(1);
	}

	dma_map.device_epoch = attach.device_epoch;
	dma_map.region_id = 1;
	dma_map.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL + 1;
	errno = 0;
	expect_ioctl_failure("map DMA with invalid direction",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				   &dma_map), EINVAL);
	dma_map.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL;
	dma_map.flags = 1;
	errno = 0;
	expect_ioctl_failure("map DMA with unknown flag",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				   &dma_map), EINVAL);
	dma_map.flags = 0;
	dma_map.region_id = UINT32_MAX;
	errno = 0;
	expect_ioctl_failure("map DMA with invalid region",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				   &dma_map), ENOENT);

	if (cpu_accel_region_create(handle, &region_create) < 0)
		fail("create DMA-test region");
	region_mapping = cpu_accel_region_mmap(handle, &region_create, true);
	if (region_mapping == MAP_FAILED)
		fail("map DMA-test region");
	region_ref.region_id = region_create.region_id;
	region_ref.epoch = region_create.epoch;
	if (cpu_accel_region_attach(handle, &region_ref) < 0)
		fail("attach DMA-test region");

	dma_map.region_id = region_create.region_id;
	dma_map.iova = capabilities.iova_start;
	set_mock_provider_fail_op("map_dma");
	errno = 0;
	expect_ioctl_failure("map DMA with provider failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				   &dma_map), EIO);
	set_mock_provider_fail_op(NULL);
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP, &dma_map) < 0)
		fail("map DMA-test region");
	if (!dma_map.mapping_id) {
		fprintf(stderr, "DMA mapping ID was not returned\n");
		exit(1);
	}

	mapping_info.device_epoch = attach.device_epoch;
	mapping_info.mapping_id = dma_map.mapping_id;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
		  &mapping_info) < 0)
		fail("get DMA mapping info");
	if (mapping_info.mapping_type != CPU_ACCEL_DEVICE_MAPPING_DMA ||
	    mapping_info.mapping_state != CPU_ACCEL_DEVICE_MAPPING_MAPPED ||
	    mapping_info.direction != dma_map.direction ||
	    mapping_info.region_id != region_create.region_id ||
	    mapping_info.iova != dma_map.iova ||
	    mapping_info.size_bytes != region_create.size_bytes) {
		fprintf(stderr, "invalid DMA mapping info\n");
		exit(1);
	}
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get prepared device status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_PREPARED ||
	    status.dma_mapping_count != 1) {
		fprintf(stderr, "invalid prepared device status\n");
		exit(1);
	}

	mapping_ref.device_epoch = attach.device_epoch;
	mapping_ref.mapping_id = dma_map.mapping_id;
	set_mock_provider_fail_op("unmap_dma");
	errno = 0;
	expect_ioctl_failure("unmap DMA with provider failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
				   &mapping_ref), EIO);
	set_mock_provider_fail_op(NULL);

	dma_map.mapping_id = 0;
	dma_map.iova += capabilities.iova_alignment;
	errno = 0;
	expect_ioctl_failure("map DMA region twice",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				   &dma_map), EINVAL);
	dma_map.iova = capabilities.iova_start;
	dma_map.mapping_id = mapping_info.mapping_id;

	errno = 0;
	expect_ioctl_failure("detach mapped DMA-test region",
			     cpu_accel_region_detach(handle, &region_ref),
			     EBUSY);

	mapping_ref.device_epoch = attach.device_epoch;
	mapping_ref.mapping_id = dma_map.mapping_id;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
		  &mapping_ref) < 0)
		fail("unmap DMA-test region");
	mapping_info.mapping_id = dma_map.mapping_id;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
		  &mapping_info) < 0)
		fail("get removed DMA mapping info");
	if (mapping_info.mapping_state !=
	    CPU_ACCEL_DEVICE_MAPPING_REMOVED) {
		fprintf(stderr, "DMA mapping was not marked removed\n");
		exit(1);
	}
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get unmapped device status");
	if (status.dma_mapping_count) {
		fprintf(stderr, "removed DMA mapping remained live\n");
		exit(1);
	}

	mapping_ref.mapping_id = 1;
	mapping_ref.flags = 1;
	errno = 0;
	expect_ioctl_failure("unmap DMA with unknown flag",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
				   &mapping_ref), EINVAL);
	mapping_ref.flags = 0;
	errno = 0;
	expect_ioctl_failure("unmap removed DMA mapping",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
				   &mapping_ref), EALREADY);

	mmio_map.device_epoch = attach.device_epoch;
	mmio_map.size_bytes = 4096;
	mmio_map.bar_index = 0;
	mmio_map.worker_index = 0;
	mmio_map.size_bytes = 8192;
	errno = 0;
	expect_ioctl_failure("map MMIO with invalid size",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.size_bytes = 4096;
	mmio_map.bar_index = 1;
	errno = 0;
	expect_ioctl_failure("map MMIO with invalid BAR index",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.bar_index = 0;
	mmio_map.worker_index = CPU_ACCEL_MAX_WORKERS;
	errno = 0;
	expect_ioctl_failure("map MMIO with invalid worker",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.worker_index = 0;
	mmio_map.flags = 1;
	errno = 0;
	expect_ioctl_failure("map MMIO with unknown flag",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.flags = 0;
	mmio_map.mapping_id = 1;
	errno = 0;
	expect_ioctl_failure("map MMIO with output mapping ID set",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.mapping_id = 0;
	mmio_map.mmap_token = 1;
	errno = 0;
	expect_ioctl_failure("map MMIO with output token set",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.mmap_token = 0;
	mmio_map.reserved_words[0] = 1;
	errno = 0;
	expect_ioctl_failure("map MMIO with reserved word",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	mmio_map.reserved_words[0] = 0;
	set_mock_provider_fail_op("map_mmio");
	errno = 0;
	expect_ioctl_failure("map mock MMIO with provider failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EIO);
	set_mock_provider_fail_op(NULL);
	errno = 0;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
		  &mmio_map) < 0)
		fail("map mock MMIO");
	if (!mmio_map.mapping_id || !mmio_map.mmap_token) {
		fprintf(stderr, "mock MMIO mapping outputs were not returned\n");
		exit(1);
	}
	mmio_mapping_id = mmio_map.mapping_id;
	mmio_mmap_token = mmio_map.mmap_token;

	mapping_info.device_epoch = attach.device_epoch;
	mapping_info.mapping_id = mmio_map.mapping_id;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
		  &mapping_info) < 0)
		fail("get mock MMIO mapping info");
	if (mapping_info.mapping_type != CPU_ACCEL_DEVICE_MAPPING_MMIO ||
	    mapping_info.mapping_state != CPU_ACCEL_DEVICE_MAPPING_MAPPED ||
	    mapping_info.size_bytes != mmio_map.size_bytes ||
	    mapping_info.bar_index != mmio_map.bar_index ||
	    mapping_info.worker_index != mmio_map.worker_index ||
	    mapping_info.mmap_token != mmio_map.mmap_token) {
		fprintf(stderr, "invalid mock MMIO mapping info\n");
		exit(1);
	}
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get mock MMIO device status");
	if (status.mmio_mapping_count != 1) {
		fprintf(stderr, "invalid mock MMIO mapping count\n");
		exit(1);
	}
	mmio_map.mapping_id = 0;
	mmio_map.mmap_token = 0;
	errno = 0;
	expect_ioctl_failure("map duplicate MMIO worker mapping",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EINVAL);
	errno = 0;
	if (mmap(NULL, mmio_map.size_bytes, PROT_READ | PROT_WRITE,
		 MAP_SHARED, handle->fd, mmio_mmap_token) != MAP_FAILED ||
	    errno != EACCES) {
		fprintf(stderr, "manager mapped a mock MMIO region\n");
		exit(1);
	}

	mapping_ref.device_epoch = attach.device_epoch;
	mapping_ref.mapping_id = mmio_mapping_id;
	set_mock_provider_fail_op("unmap_mmio");
	errno = 0;
	expect_ioctl_failure("unmap mock MMIO with provider failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP,
				   &mapping_ref), EIO);
	set_mock_provider_fail_op(NULL);
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP,
		  &mapping_ref) < 0)
		fail("unmap mock MMIO");
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
		  &mapping_info) < 0)
		fail("get removed mock MMIO mapping info");
	if (mapping_info.mapping_state !=
	    CPU_ACCEL_DEVICE_MAPPING_REMOVED) {
		fprintf(stderr, "mock MMIO mapping was not marked removed\n");
		exit(1);
	}
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get unmapped mock MMIO device status");
	if (status.mmio_mapping_count) {
		fprintf(stderr, "removed mock MMIO mapping remained live\n");
		exit(1);
	}

	mapping_info.device_epoch = attach.device_epoch;
	mapping_info.mapping_id = 1;
	mapping_info.reserved_words[0] = 1;
	errno = 0;
	expect_ioctl_failure("get mapping info with reserved word",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
				   &mapping_info), EINVAL);
	mapping_info.reserved_words[0] = 0;
	mapping_info.mapping_id = 2;
	errno = 0;
	expect_ioctl_failure("get missing mapping info",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_MAPPING_INFO,
				   &mapping_info), ENOENT);

	detach.device_epoch = attach.device_epoch;
	detach.flags = 1;
	errno = 0;
	expect_ioctl_failure("detach device with unknown flag",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH,
				   &detach), EINVAL);
	detach.flags = 0;
	detach.reserved = 1;
	errno = 0;
	expect_ioctl_failure("detach device with reserved word",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH,
				   &detach), EINVAL);
	detach.reserved = 0;
	detach.device_epoch = attach.device_epoch + 1;
	errno = 0;
	expect_ioctl_failure("detach device with stale epoch",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH,
				   &detach), EINVAL);
	detach.device_epoch = attach.device_epoch;
	set_mock_provider_fail_op("release");
	errno = 0;
	expect_ioctl_failure("detach device with provider release failure",
			     ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH,
				   &detach), EIO);
	set_mock_provider_fail_op(NULL);
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get failed-release device status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EIO) {
		fprintf(stderr, "invalid provider-release failure status\n");
		exit(1);
	}
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH, &detach) < 0)
		fail("detach mock device");
	if (cpu_accel_region_detach(handle, &region_ref) < 0)
		fail("detach DMA-test region");
	if (munmap(region_mapping, region_create.size_bytes) < 0)
		fail("unmap DMA-test region");
	if (cpu_accel_region_destroy(handle, &region_ref) < 0)
		fail("destroy DMA-test region");

	capabilities.device_epoch = attach.device_epoch;
	errno = 0;
	expect_ioctl_failure("get capabilities after detach",
			     ioctl(handle->fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), ENOENT);
}

static void test_device_mapping_limits(struct cpu_accel_handle *handle)
{
	const unsigned int region_count =
		CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS + 1;
	struct cpu_accel_region_create regions[
		CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS + 1] = {};
	struct cpu_accel_region_ref refs[
		CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS + 1] = {};
	void *region_mappings[CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS + 1] = {};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_device_dma_map dma_map = {};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_device_mapping_ref mapping_ref = {};
	struct cpu_accel_device_ref detach = {};
	uint32_t mapping_ids[CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS];
	uint32_t mmio_mapping_ids[CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS];
	unsigned int index;

	for (index = 0; index < region_count; index++) {
		regions[index] = (struct cpu_accel_region_create){
			.size_bytes = 4096,
			.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
			.numa_node = -1,
		};
		if (cpu_accel_region_create(handle, &regions[index]) < 0)
			fail("create DMA mapping-limit region");
		region_mappings[index] =
			cpu_accel_region_mmap(handle, &regions[index], true);
		if (region_mappings[index] == MAP_FAILED)
			fail("map DMA mapping-limit region");
		refs[index].region_id = regions[index].region_id;
		refs[index].epoch = regions[index].epoch;
		if (cpu_accel_region_attach(handle, &refs[index]) < 0)
			fail("attach DMA mapping-limit region");
	}

	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach mapping-limit device");
	capabilities.device_epoch = attach.device_epoch;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
		  &capabilities) < 0)
		fail("get mapping-limit device capabilities");

	dma_map.device_epoch = attach.device_epoch;
	dma_map.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL;
	for (index = 0; index < region_count; index++) {
		dma_map.mapping_id = 0;
		dma_map.region_id = regions[index].region_id;
		dma_map.iova = capabilities.iova_start +
			       index * capabilities.iova_alignment;
		errno = 0;
		if (index < CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS) {
			if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
				  &dma_map) < 0)
				fail("map DMA mapping-limit region");
			if (!dma_map.mapping_id) {
				fprintf(stderr,
					"DMA mapping-limit mapping ID was not returned\n");
				exit(1);
			}
			mapping_ids[index] = dma_map.mapping_id;
		} else {
			expect_ioctl_failure("exceed DMA mapping limit",
					     ioctl(handle->fd,
						   CPU_ACCEL_IOC_DEVICE_DMA_MAP,
						   &dma_map), EBUSY);
		}
	}

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get mapping-limit device status");
	if (status.dma_mapping_count != CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS) {
		fprintf(stderr, "invalid DMA mapping-limit count\n");
		exit(1);
	}

	mapping_ref.device_epoch = attach.device_epoch;
	for (index = 0; index < CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS; index++) {
		mapping_ref.mapping_id = mapping_ids[index];
		if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
			  &mapping_ref) < 0)
			fail("unmap DMA mapping-limit region");
	}

	mmio_map.device_epoch = attach.device_epoch;
	mmio_map.size_bytes = 4096;
	mmio_map.bar_index = 0;
	for (index = 0; index <= CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS;
	     index++) {
		mmio_map.mapping_id = 0;
		mmio_map.mmap_token = 0;
		mmio_map.worker_index = index;
		errno = 0;
		if (index < CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS) {
			if (ioctl(handle->fd,
				  CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				  &mmio_map) < 0)
				fail("map MMIO mapping-limit region");
			if (!mmio_map.mapping_id) {
				fprintf(stderr,
					"MMIO mapping-limit mapping ID was not returned\n");
				exit(1);
			}
			mmio_mapping_ids[index] = mmio_map.mapping_id;
		} else {
			mmio_map.worker_index = 0;
			expect_ioctl_failure("reject duplicate MMIO mapping at limit",
					     ioctl(handle->fd,
						   CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
						   &mmio_map), EINVAL);
		}
	}

	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get MMIO mapping-limit device status");
	if (status.mmio_mapping_count !=
	    CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS) {
		fprintf(stderr, "invalid MMIO mapping-limit count\n");
		exit(1);
	}

	mapping_ref.device_epoch = attach.device_epoch;
	for (index = 0; index < CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS; index++) {
		mapping_ref.mapping_id = mmio_mapping_ids[index];
		if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP,
			  &mapping_ref) < 0)
			fail("unmap MMIO mapping-limit region");
	}

	detach.device_epoch = attach.device_epoch;
	if (ioctl(handle->fd, CPU_ACCEL_IOC_DEVICE_DETACH, &detach) < 0)
		fail("detach mapping-limit device");
	for (index = 0; index < region_count; index++) {
		if (cpu_accel_region_detach(handle, &refs[index]) < 0)
			fail("detach DMA mapping-limit region");
		if (munmap(region_mappings[index],
			   regions[index].size_bytes) < 0)
			fail("unmap DMA mapping-limit region");
		if (cpu_accel_region_destroy(handle, &refs[index]) < 0)
			fail("destroy DMA mapping-limit region");
	}
}

static void test_invalid_abi_selection(struct cpu_accel_handle *handle)
{
	struct cpu_accel_abi_select select = {
		.requested_abi = CPU_ACCEL_ABI_MIN_VERSION - 1,
	};

	errno = 0;
	expect_ioctl_failure("select unsupported ABI",
			     cpu_accel_set_abi_version(handle, &select), EINVAL);
	select.requested_abi = CPU_ACCEL_ABI_VERSION;
	select.reserved = 1;
	errno = 0;
	expect_ioctl_failure("select ABI with reserved word",
			     cpu_accel_set_abi_version(handle, &select), EINVAL);
}

static void test_invalid_config(struct cpu_accel_handle *handle,
				unsigned int cpu)
{
	struct cpu_accel_config config = {
		.cpu = cpu,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 100000000,
		.period_ns = 1000000,
	};

	if (!cpu)
		return;
	config.flags = CPU_ACCEL_FLAG_IRQS_OFF | (1U << 31);
	errno = 0;
	expect_ioctl_failure("configure unknown flag",
			     cpu_accel_configure(handle, &config), EINVAL);
	config.flags = CPU_ACCEL_FLAG_IRQS_OFF;
	config.reserved = 1;
	errno = 0;
	expect_ioctl_failure("configure reserved word",
			     cpu_accel_configure(handle, &config), EINVAL);
	config.reserved = 0;
}

static void test_invalid_region(struct cpu_accel_handle *handle)
{
	struct cpu_accel_region_create create = {
		.size_bytes = 4096,
		.numa_node = -1,
	};

	create.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL |
		(1U << 31);
	errno = 0;
	expect_ioctl_failure("create region with unknown permission",
			     cpu_accel_region_create(handle, &create), EINVAL);
	create.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL;
	create.region_type = 2;
	errno = 0;
	expect_ioctl_failure("create region with unknown type",
			     cpu_accel_region_create(handle, &create), EINVAL);
}

static void test_unknown_ioctl(struct cpu_accel_handle *handle)
{
	unsigned long command = _IO(CPU_ACCEL_IOC_MAGIC, 0xff);

	errno = 0;
	expect_ioctl_failure("unknown ioctl", ioctl(handle->fd, command, NULL),
			     ENOTTY);
}

static void test_arch_telemetry(struct cpu_accel_handle *handle)
{
	struct cpu_accel_arch_telemetry telemetry = {};

	if (cpu_accel_get_arch_telemetry(handle, &telemetry) < 0)
		fail("get architecture telemetry");
	if (telemetry.reserved) {
		fprintf(stderr, "architecture telemetry reserved word was set\n");
		exit(1);
	}
}

static void test_x86_image_admission(struct cpu_accel_handle *handle)
{
	struct cpu_accel_x86_image_admission image = {
		.user_entry_ip = 1,
		.user_stack_top = 2,
		.user_stack_bytes = 3,
		.user_image_start = 4,
		.user_image_bytes = 5,
		.user_arg = 6,
		.user_escape_ip = 7,
	};

	image.reserved = 1;
	errno = 0;
	expect_ioctl_failure("admit x86 image with reserved word",
			     cpu_accel_x86_image_admission(handle, &image), EINVAL);
	image.reserved = 0;
	image.user_entry_ip = 0;
	errno = 0;
	expect_ioctl_failure("admit x86 image without entry IP",
			     cpu_accel_x86_image_admission(handle, &image), EINVAL);
	image.user_entry_ip = 1;
	if (cpu_accel_x86_image_admission(handle, &image) < 0)
		fail("admit x86 image");
	if (!image.image_handle) {
		fprintf(stderr, "x86 image handle was not returned\n");
		exit(1);
	}
}

int main(void)
{
	struct cpu_accel_handle handle;
	unsigned int cpu = test_target_cpu();

	if (cpu_accel_open(&handle) < 0)
		fail("open cpu accelerator");
	test_abi_negotiation(&handle);
	test_invalid_abi_selection(&handle);
	{
		struct cpu_accel_abi_select select = {
			.requested_abi = CPU_ACCEL_ABI_DOMAIN_VERSION - 1,
		};

		if (cpu_accel_set_abi_version(&handle, &select) < 0)
			fail("select ABI 24 for legacy contract");
	}
	test_invalid_config(&handle, cpu);
	{
		struct cpu_accel_abi_select select = {
			.requested_abi = CPU_ACCEL_ABI_VERSION,
		};

		if (cpu_accel_set_abi_version(&handle, &select) < 0)
			fail("select ABI 26 for domain contract");
	}
	test_invalid_domain_config(&handle, cpu);
	test_invalid_domain_worker_escape(&handle);
	test_device_contract(&handle);
	test_device_mapping_limits(&handle);
	test_invalid_region(&handle);
	test_unknown_ioctl(&handle);
	test_arch_telemetry(&handle);
	test_x86_image_admission(&handle);
	cpu_accel_close(&handle);
	return 0;
}
