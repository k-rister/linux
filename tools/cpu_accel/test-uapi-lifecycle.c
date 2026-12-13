// SPDX-License-Identifier: GPL-2.0-only

#include "cpu_accel.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char *message)
{
	perror(message);
	exit(1);
}

static bool terminal_state(uint32_t state)
{
	return state == CPU_ACCEL_STATE_COMPLETE ||
		state == CPU_ACCEL_STATE_STOPPED ||
		state == CPU_ACCEL_STATE_ERROR ||
		state == CPU_ACCEL_STATE_WATCHDOG ||
		state == CPU_ACCEL_STATE_ESCAPED;
}

static void wait_for_domain_terminal(struct cpu_accel_handle *handle,
				     struct cpu_accel_domain_status *status);

static void expect_ioctl_failure(const char *message, int result,
				 int expected)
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

static bool selected_abi_supports_device_tests(void)
{
	struct cpu_accel_handle handle;
	bool supported;

	if (cpu_accel_open(&handle) < 0)
		fail("open device ABI test probe");
	supported = handle.shared->abi_version >=
		    CPU_ACCEL_ABI_DEVICE_VERSION;
	cpu_accel_close(&handle);
	return supported;
}

static void pin_lifecycle_controller(void)
{
	cpu_set_t controller_affinity;

	CPU_ZERO(&controller_affinity);
	CPU_SET(0, &controller_affinity);
	if (sched_setaffinity(0, sizeof(controller_affinity),
			      &controller_affinity) < 0)
		fail("pin lifecycle controller to Linux CPU 0");
}

static void set_activation_fail_worker(uint32_t worker_index)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/domain_activation_fail_worker";
	FILE *parameter = fopen(path, "w");
	int write_result;
	int close_result;

	if (!parameter)
		fail("set domain activation failure worker");
	write_result = fprintf(parameter, "%u\n", worker_index);
	close_result = fclose(parameter);
	if (write_result < 0 || close_result) {
		errno = errno ? errno : EIO;
		fail("set domain activation failure worker");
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

static void set_mock_provider_route_irq_cpu(int cpu)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_route_irq_cpu";
	FILE *parameter = fopen(path, "w");
	int write_result;
	int close_result;

	if (!parameter)
		fail("set mock provider synthetic IRQ CPU");
	write_result = fprintf(parameter, "%d\n", cpu);
	close_result = fclose(parameter);
	if (write_result < 0 || close_result) {
		errno = errno ? errno : EIO;
		fail("set mock provider synthetic IRQ CPU");
	}
}

static void set_mock_provider_signal_active_event(int request)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_signal_active_event";
	FILE *parameter = fopen(path, "w");
	int write_result;
	int close_result;

	if (!parameter)
		fail("set mock provider active device event");
	write_result = fprintf(parameter, "%d\n", request);
	close_result = fclose(parameter);
	if (write_result < 0 || close_result) {
		errno = errno ? errno : EIO;
		fail("set mock provider active device event");
	}
}

static unsigned long long read_mock_provider_event_count(void)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_event_count";
	FILE *parameter = fopen(path, "r");
	unsigned long long count;

	if (!parameter)
		fail("read mock provider device event count");
	if (fscanf(parameter, "%llu", &count) != 1) {
		fclose(parameter);
		errno = EIO;
		fail("read mock provider device event count");
	}
	if (fclose(parameter))
		fail("close mock provider device event count");
	return count;
}

static int read_mock_provider_event_cpu(void)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_event_cpu";
	FILE *parameter = fopen(path, "r");
	int cpu;

	if (!parameter)
		fail("read mock provider device event CPU");
	if (fscanf(parameter, "%d", &cpu) != 1) {
		fclose(parameter);
		errno = EIO;
		fail("read mock provider device event CPU");
	}
	if (fclose(parameter))
		fail("close mock provider device event CPU");
	return cpu;
}

static unsigned long long read_mock_provider_quiesce_sequence(void)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_quiesce_sequence";
	FILE *parameter = fopen(path, "r");
	unsigned long long sequence;

	if (!parameter)
		fail("read mock provider quiesce sequence");
	if (fscanf(parameter, "%llu", &sequence) != 1) {
		fclose(parameter);
		errno = EIO;
		fail("read mock provider quiesce sequence");
	}
	if (fclose(parameter))
		fail("close mock provider quiesce sequence");
	return sequence;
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

static unsigned int parse_smp_cpus(unsigned int cpus[CPU_ACCEL_MAX_WORKERS])
{
	const char *list = getenv("CPU_ACCEL_UAPI_SMP_CPUS");
	unsigned int count = 0;

	if (!list || !*list)
		return 0;
	while (*list) {
		char *end = NULL;
		unsigned long cpu;

		errno = 0;
		cpu = strtoul(list, &end, 10);
		if (errno || end == list || (*end != ',' && *end != '\0') ||
		    cpu >= CPU_SETSIZE || !cpu || count >= CPU_ACCEL_MAX_WORKERS)
			fail("parse CPU_ACCEL_UAPI_SMP_CPUS");
		for (unsigned int index = 0; index < count; index++) {
			if (cpus[index] == cpu)
				fail("parse CPU_ACCEL_UAPI_SMP_CPUS");
		}
		cpus[count++] = cpu;
		list = end;
		if (!*list)
			break;
		if (*list++ != ',' || !*list)
			fail("parse CPU_ACCEL_UAPI_SMP_CPUS");
	}
	if (count < 2)
		fail("parse CPU_ACCEL_UAPI_SMP_CPUS");
	return count;
}

static void copy_smp_cpus(struct cpu_accel_domain_config *config,
			  const unsigned int *cpus, unsigned int cpu_count)
{
	config->cpu_count = cpu_count;
	for (unsigned int index = 0; index < cpu_count; index++)
		config->cpus[index] = cpus[index];
}

static int send_fd(int socket, int fd)
{
	struct msghdr message = {};
	struct iovec iov = {
		.iov_base = (void *)"f",
		.iov_len = 1,
	};
	char control[CMSG_SPACE(sizeof(int))];
	struct cmsghdr *cmsg;

	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	cmsg = CMSG_FIRSTHDR(&message);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
	return sendmsg(socket, &message, 0);
}

static int recv_fd(int socket, int *fd)
{
	struct msghdr message = {};
	struct iovec iov = {
		.iov_base = (void *)malloc(1),
		.iov_len = 1,
	};
	char control[CMSG_SPACE(sizeof(int))];
	struct cmsghdr *cmsg;
	int ret;

	if (!iov.iov_base)
		fail("allocate receive buffer");
	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	ret = recvmsg(socket, &message, 0);
	free(iov.iov_base);
	if (ret < 0)
		return ret;
	cmsg = CMSG_FIRSTHDR(&message);
	if (!cmsg || cmsg->cmsg_level != SOL_SOCKET ||
	    cmsg->cmsg_type != SCM_RIGHTS ||
	    cmsg->cmsg_len != CMSG_LEN(sizeof(int)))
		return -1;
	memcpy(fd, CMSG_DATA(cmsg), sizeof(int));
	return 0;
}

static void test_manager_crash(unsigned int cpu)
{
	struct cpu_accel_config config = {
		.cpu = cpu,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF |
			 CPU_ACCEL_FLAG_PERSISTENT,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 5000000000ULL,
		.period_ns = 1000000,
	};
	int pipes[2];
	pid_t child;
	char marker;
	struct cpu_accel_handle handle;
	struct cpu_accel_abi_select select = {
		.requested_abi = CPU_ACCEL_ABI_DOMAIN_VERSION - 1,
	};
	uint32_t state;
	uint32_t mode;

	if (!cpu)
		return;
	if (pipe(pipes) < 0)
		fail("create manager crash pipe");
	child = fork();
	if (child < 0)
		fail("fork manager crash child");
	if (!child) {
		cpu_set_t manager_affinity;

		close(pipes[0]);
		CPU_ZERO(&manager_affinity);
		CPU_SET(cpu ? 0 : 1, &manager_affinity);
		if (sched_setaffinity(0, sizeof(manager_affinity),
				      &manager_affinity) < 0)
			fail("pin manager crash child");
		if (cpu_accel_open(&handle) < 0)
			fail("open manager crash device");
		if (cpu_accel_set_abi_version(&handle, &select) < 0)
			fail("select ABI 24 for manager crash");
		if (cpu_accel_configure(&handle, &config) < 0)
			fail("configure manager crash workload");
		if (cpu_accel_start(&handle) < 0)
			fail("start manager crash workload");
		if (write(pipes[1], "R", 1) != 1)
			fail("signal manager crash start");
		pause();
		_exit(0);
	}
	close(pipes[1]);
	if (read(pipes[0], &marker, 1) != 1 || marker != 'R')
		fail("wait for manager crash start");
	close(pipes[0]);
	if (kill(child, SIGKILL) < 0)
		fail("kill manager crash child");
	if (waitpid(child, NULL, 0) < 0)
		fail("reap manager crash child");
	if (cpu_accel_open(&handle) < 0)
		fail("reopen after manager crash");
	state = handle.shared->state;
	mode = handle.shared->mode;
	if (mode != CPU_ACCEL_MODE_LINUX ||
	    (state != CPU_ACCEL_STATE_COMPLETE &&
	     state != CPU_ACCEL_STATE_STOPPED &&
	     state != CPU_ACCEL_STATE_ERROR)) {
		fprintf(stderr, "manager crash left invalid state %u mode %u\n",
			state, mode);
		exit(1);
	}
	if (cpu_accel_reset(&handle) < 0)
		fail("reset after manager crash");
	cpu_accel_close(&handle);
}

static void test_device_reset(void)
{
	struct cpu_accel_region_create region_create = {
		.size_bytes = 4096,
		.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
		.numa_node = -1,
	};
	struct cpu_accel_region_ref region_ref = {};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_dma_map dma_map = {};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_handle handle;
	void *region_mapping;

	if (cpu_accel_open(&handle) < 0)
		fail("open device reset test");
	if (cpu_accel_region_create(&handle, &region_create) < 0)
		fail("create device reset test region");
	region_mapping = cpu_accel_region_mmap(&handle, &region_create, true);
	if (region_mapping == MAP_FAILED)
		fail("map device reset test region");
	region_ref.region_id = region_create.region_id;
	region_ref.epoch = region_create.epoch;
	if (cpu_accel_region_attach(&handle, &region_ref) < 0)
		fail("attach device reset test region");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device reset test device");
	dma_map.device_epoch = attach.device_epoch;
	dma_map.region_id = region_create.region_id;
	dma_map.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL;
	dma_map.iova = 1ULL << 30;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP, &dma_map) < 0)
		fail("map device reset test DMA region");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device state");
	capabilities.device_epoch = attach.device_epoch;
	errno = 0;
	expect_ioctl_failure("get capabilities after device reset",
			     ioctl(handle.fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), ENOENT);
	if (munmap(region_mapping, region_create.size_bytes) < 0)
		fail("unmap device reset test region");
	cpu_accel_close(&handle);
}

static void test_device_manager_death(void)
{
	struct cpu_accel_region_create region_create = {
		.size_bytes = 4096,
		.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
		.numa_node = -1,
	};
	struct cpu_accel_region_ref region_ref = {};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_dma_map dma_map = {};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_handle handle;
	uint64_t device_epoch;
	int pipes[2];
	pid_t child;

	if (pipe(pipes) < 0)
		fail("create device manager-death pipe");
	child = fork();
	if (child < 0)
		fail("fork device manager-death child");
	if (!child) {
		void *region_mapping;

		close(pipes[0]);
		if (cpu_accel_open(&handle) < 0)
			fail("open device manager-death device");
		if (cpu_accel_region_create(&handle, &region_create) < 0)
			fail("create device manager-death region");
		region_mapping =
			cpu_accel_region_mmap(&handle, &region_create, true);
		if (region_mapping == MAP_FAILED)
			fail("map device manager-death region");
		region_ref.region_id = region_create.region_id;
		region_ref.epoch = region_create.epoch;
		if (cpu_accel_region_attach(&handle, &region_ref) < 0)
			fail("attach device manager-death region");
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
			fail("attach device manager-death device");
		dma_map.device_epoch = attach.device_epoch;
		dma_map.region_id = region_create.region_id;
		dma_map.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL;
		dma_map.iova = 1ULL << 30;
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP, &dma_map) < 0)
			fail("map device manager-death DMA region");
		if (write(pipes[1], &attach.device_epoch,
			  sizeof(attach.device_epoch)) !=
		    sizeof(attach.device_epoch))
			fail("signal device manager-death mapping");
		pause();
		_exit(0);
	}
	close(pipes[1]);
	if (read(pipes[0], &device_epoch, sizeof(device_epoch)) !=
	    sizeof(device_epoch))
		fail("wait for device manager-death mapping");
	close(pipes[0]);
	if (kill(child, SIGKILL) < 0)
		fail("kill device manager-death child");
	if (waitpid(child, NULL, 0) < 0)
		fail("reap device manager-death child");
	if (cpu_accel_open(&handle) < 0)
		fail("reopen after device manager death");
	capabilities.device_epoch = device_epoch;
	errno = 0;
	expect_ioctl_failure("get capabilities after manager death",
			     ioctl(handle.fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), ENOENT);
	cpu_accel_close(&handle);
}

static void test_device_descriptor_lifecycle(unsigned int cpu)
{
	struct cpu_accel_device_attach attach = {
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 5000000000ULL,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_capabilities capabilities = {};
	struct cpu_accel_device_status device_status = {};
	struct cpu_accel_domain_status status = {};
	struct cpu_accel_handle handle;
	int sockets[2];
	int exit_pipe[2];
	pid_t child;
	uint64_t device_epoch;
	char done_marker = 'D';
	int iommufd;
	int device_fd;
	int received_fd;
	int child_status;

	config.cpus[0] = cpu;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0)
		fail("create device descriptor lifecycle socketpair");
	if (pipe(exit_pipe) < 0)
		fail("create device descriptor lifecycle pipe");
	iommufd = eventfd(0, EFD_CLOEXEC);
	device_fd = eventfd(0, EFD_CLOEXEC);
	if (iommufd < 0 || device_fd < 0)
		fail("create device descriptor lifecycle eventfds");

	child = fork();
	if (child < 0)
		fail("fork device descriptor lifecycle child");
	if (!child) {
		close(sockets[0]);
		close(exit_pipe[1]);
		close(iommufd);
		if (recv_fd(sockets[1], &received_fd) < 0)
			_exit(1);
		close(sockets[1]);
		if (read(exit_pipe[0], &done_marker, 1) != 1)
			_exit(1);
		close(received_fd);
		close(exit_pipe[0]);
		_exit(0);
	}

	close(sockets[1]);
	close(exit_pipe[0]);
	if (cpu_accel_open(&handle) < 0)
		fail("open device descriptor lifecycle test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device descriptor lifecycle domain");

	attach.iommufd = iommufd;
	attach.device_fd = device_fd;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device descriptor lifecycle provider");
	device_epoch = attach.device_epoch;
	close(iommufd);

	if (cpu_accel_domain_start(&handle) < 0)
		fail("start device descriptor lifecycle domain");
	if (send_fd(sockets[0], device_fd) < 0)
		fail("pass device descriptor lifecycle fd");
	close(device_fd);

	device_status.device_epoch = device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
		  &device_status) < 0)
		fail("get active device descriptor lifecycle status");
	if (device_status.state != CPU_ACCEL_DEVICE_STATE_ACTIVE ||
	    device_status.dma_mapping_count ||
	    device_status.mmio_mapping_count) {
		fprintf(stderr,
			"descriptor lifecycle device did not stay active: state=%u dma=%u mmio=%u result=%d\n",
			device_status.state,
			device_status.dma_mapping_count,
			device_status.mmio_mapping_count,
			device_status.result);
		exit(1);
	}

	if (cpu_accel_domain_status(&handle, &status) < 0)
		fail("get active device descriptor lifecycle status");
	if (status.state != CPU_ACCEL_STATE_RUNNING ||
	    status.terminal_workers != 0) {
		fprintf(stderr,
			"descriptor lifecycle domain did not remain active\n");
		exit(1);
	}

	if (cpu_accel_stop(&handle) < 0 && errno != EALREADY)
		fail("stop device descriptor lifecycle domain");
	wait_for_domain_terminal(&handle, &status);
	if (status.state != CPU_ACCEL_STATE_STOPPED || status.result) {
		fprintf(stderr,
			"descriptor lifecycle domain ended with state %u result %d\n",
			status.state, status.result);
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device descriptor lifecycle domain");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device descriptor lifecycle test");
	cpu_accel_close(&handle);

	if (write(exit_pipe[1], &done_marker, 1) != 1)
		fail("release device descriptor lifecycle holder");
	close(exit_pipe[1]);
	if (waitpid(child, &child_status, 0) < 0)
		fail("wait device descriptor lifecycle child");
	if (!WIFEXITED(child_status) || WEXITSTATUS(child_status)) {
		fprintf(stderr, "device descriptor lifecycle child failed\n");
		exit(1);
	}

	if (cpu_accel_open(&handle) < 0)
		fail("reopen after device descriptor lifecycle");
	capabilities.device_epoch = device_epoch;
	errno = 0;
	expect_ioctl_failure("get capabilities after descriptor lifecycle",
			     ioctl(handle.fd,
				   CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES,
				   &capabilities), ENOENT);
	cpu_accel_close(&handle);
}

static void wait_for_domain_terminal(struct cpu_accel_handle *handle,
				     struct cpu_accel_domain_status *status)
{
	for (;;) {
		if (cpu_accel_domain_status(handle, status) < 0)
			fail("get device domain status");
		if (terminal_state(status->state))
			return;
		usleep(1000);
	}
}

static void test_device_domain_lifecycle(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 5000000000ULL,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_mapping_ref mmio_ref = {};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device domain lifecycle test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device domain lifecycle test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device domain lifecycle test device");

	mmio_map.device_epoch = attach.device_epoch;
	mmio_map.size_bytes = 4096;
	mmio_map.bar_index = 0;
	mmio_map.worker_index = 0;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP, &mmio_map) < 0)
		fail("map device domain MMIO region");
	mmio_ref.device_epoch = attach.device_epoch;
	mmio_ref.mapping_id = mmio_map.mapping_id;

	if (cpu_accel_domain_start(&handle) < 0)
		fail("start device domain lifecycle test");

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get active device domain lifecycle status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_ACTIVE) {
		fprintf(stderr, "device did not enter active state\n");
		exit(1);
	}
	if (status.mmio_mapping_count != 1) {
		fprintf(stderr, "device did not preserve MMIO mapping count\n");
		exit(1);
	}

	mmio_map.mapping_id = 0;
	mmio_map.mmap_token = 0;
	errno = 0;
	expect_ioctl_failure("map MMIO while device domain is active",
			     ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				   &mmio_map), EBUSY);
	errno = 0;
	expect_ioctl_failure("unmap MMIO while device domain is active",
			     ioctl(handle.fd,
				   CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP,
				   &mmio_ref), EBUSY);

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get mutation-rejected device domain status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_ACTIVE ||
	    status.mmio_mapping_count != 1) {
		fprintf(stderr, "active device mapping state changed\n");
		exit(1);
	}

	if (cpu_accel_stop(&handle) < 0 && errno != EALREADY)
		fail("stop device domain lifecycle test");
	wait_for_domain_terminal(&handle, &domain_status);
	if (domain_status.state != CPU_ACCEL_STATE_STOPPED ||
	    domain_status.result) {
		fprintf(stderr, "device domain lifecycle test failed\n");
		exit(1);
	}

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get stopped device domain lifecycle status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_ATTACHED ||
	    status.dma_mapping_count || status.mmio_mapping_count ||
	    status.result) {
		fprintf(stderr, "device did not return to attached state\n");
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device domain lifecycle test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device domain lifecycle test");
	cpu_accel_close(&handle);
}

static void test_device_mmio_unmap_failure(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 500000000,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_mapping_info mapping_info = {};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device MMIO unmap failure test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device MMIO unmap failure test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device MMIO unmap failure test device");

	mmio_map.device_epoch = attach.device_epoch;
	mmio_map.size_bytes = 4096;
	mmio_map.bar_index = 0;
	mmio_map.worker_index = 0;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP, &mmio_map) < 0)
		fail("map device MMIO unmap failure test region");
	set_mock_provider_fail_op("unmap_mmio");
	if (cpu_accel_domain_start(&handle) < 0)
		fail("start device MMIO unmap failure test");
	wait_for_domain_terminal(&handle, &domain_status);
	set_mock_provider_fail_op(NULL);
	if (domain_status.state != CPU_ACCEL_STATE_ERROR ||
	    domain_status.result != -EIO) {
		fprintf(stderr, "MMIO unmap failure left domain state %u result %d\n",
			domain_status.state, domain_status.result);
		exit(1);
	}

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get device MMIO unmap failure status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EIO || status.dma_mapping_count ||
	    status.mmio_mapping_count != 1) {
		fprintf(stderr,
			"MMIO unmap failure left device state %u result %d mappings %u/%u\n",
			status.state, status.result, status.dma_mapping_count,
			status.mmio_mapping_count);
		exit(1);
	}

	mapping_info.device_epoch = attach.device_epoch;
	mapping_info.mapping_id = mmio_map.mapping_id;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_MAPPING_INFO, &mapping_info) < 0)
		fail("get failed MMIO mapping info");
	if (mapping_info.mapping_type != CPU_ACCEL_DEVICE_MAPPING_MMIO ||
	    mapping_info.mapping_state != CPU_ACCEL_DEVICE_MAPPING_FAILED ||
	    mapping_info.size_bytes != 4096 || mapping_info.bar_index ||
	    mapping_info.worker_index) {
		fprintf(stderr,
			"MMIO unmap failure left mapping type %u state %u size %llu bar %u worker %u\n",
			mapping_info.mapping_type, mapping_info.mapping_state,
			(unsigned long long)mapping_info.size_bytes,
			mapping_info.bar_index, mapping_info.worker_index);
		exit(1);
	}

	if (cpu_accel_exit(&handle) < 0)
		fail("exit device MMIO unmap failure test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device MMIO unmap failure test");
	cpu_accel_close(&handle);
}

static void test_device_activation_failure(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 100000000,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device activation failure test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device activation failure test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device activation failure test device");
	set_mock_provider_fail_op("mask_interrupts");
	errno = 0;
	if (cpu_accel_domain_start(&handle) == 0 || errno != EIO)
		fail("start device activation failure test");
	set_mock_provider_fail_op(NULL);

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get device activation failure status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EIO) {
		fprintf(stderr, "invalid device activation failure status\n");
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device activation failure test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device activation failure test");
	cpu_accel_close(&handle);
}

static void test_device_interrupt_route_failure(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 100000000,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device interrupt-route failure test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device interrupt-route failure test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device interrupt-route failure test device");
	set_mock_provider_route_irq_cpu(cpu);
	errno = 0;
	if (cpu_accel_domain_start(&handle) == 0 || errno != EPERM) {
		errno = errno ? errno : EINVAL;
		fail("start device interrupt-route failure test");
	}
	set_mock_provider_route_irq_cpu(-1);

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get device interrupt-route failure status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EPERM) {
		fprintf(stderr,
			"device interrupt-route failure left state %u result %d\n",
			status.state, status.result);
		exit(1);
	}
	if (cpu_accel_domain_status(&handle, &domain_status) < 0)
		fail("get device interrupt-route domain status");
	if (domain_status.state != CPU_ACCEL_STATE_IDLE ||
	    domain_status.worker_count != 1 || domain_status.joined_workers ||
	    domain_status.active_workers || domain_status.terminal_workers ||
	    domain_status.result || handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
		fprintf(stderr,
			"device interrupt-route failure left domain state %u workers %u/%u/%u\n",
			domain_status.state, domain_status.worker_count,
			domain_status.joined_workers,
			domain_status.terminal_workers);
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device interrupt-route failure test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device interrupt-route failure test");
	cpu_accel_close(&handle);
}

static void test_device_active_event(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF |
			 CPU_ACCEL_FLAG_PERSISTENT,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 5000000000ULL,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_handle handle;
	unsigned long long event_count_before;
	unsigned long long event_count_after;
	int event_cpu;

	if (cpu_accel_open(&handle) < 0)
		fail("open device active-event test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device active-event test");
	if (!cpu_accel_worker_mmap(&handle, config.mmap_tokens[0]))
		fail("map device active-event worker telemetry");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device active-event test device");

	event_count_before = read_mock_provider_event_count();
	set_mock_provider_signal_active_event(1);
	status.device_epoch = attach.device_epoch;
	errno = 0;
	expect_ioctl_failure("signal inactive device event",
			     ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
				   &status), EBUSY);
	if (read_mock_provider_event_count() != event_count_before) {
		fprintf(stderr, "inactive device event was counted\n");
		exit(1);
	}

	set_mock_provider_signal_active_event(1);
	if (cpu_accel_domain_start(&handle) < 0)
		fail("start device active-event test");
	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("signal active device event");
	event_count_after = read_mock_provider_event_count();
	event_cpu = read_mock_provider_event_cpu();
	if (status.state != CPU_ACCEL_DEVICE_STATE_ACTIVE ||
	    event_count_after != event_count_before + 1 ||
	    event_cpu == (int)cpu || event_cpu < 0) {
		fprintf(stderr,
			"active device event failed with state %u count delta %llu CPU %d\n",
			status.state,
			event_count_after - event_count_before,
			event_cpu);
		exit(1);
	}

	if (cpu_accel_stop(&handle) < 0 && errno != EALREADY)
		fail("stop device active-event test");
	wait_for_domain_terminal(&handle, &domain_status);
	if (!terminal_state(domain_status.state) || domain_status.result ||
	    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
		fprintf(stderr,
			"device active-event domain failed with state %u result %d mode %u\n",
			domain_status.state, domain_status.result,
			handle.shared->mode);
		exit(1);
	}
	if (handle.worker_shared->irq_count ||
	    handle.worker_shared->arch_irq_count ||
	    !handle.worker_shared->arch_counters_valid) {
		fprintf(stderr,
			"device active-event owner saw irq %llu arch irq %llu valid %u\n",
			(unsigned long long)handle.worker_shared->irq_count,
			(unsigned long long)handle.worker_shared->arch_irq_count,
			handle.worker_shared->arch_counters_valid);
		exit(1);
	}

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get stopped device active-event status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_ATTACHED ||
	    status.dma_mapping_count || status.mmio_mapping_count ||
	    status.result) {
		fprintf(stderr,
			"device active-event cleanup left state %u mappings %u/%u result %d\n",
			status.state, status.dma_mapping_count,
			status.mmio_mapping_count, status.result);
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device active-event test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device active-event test");
	cpu_accel_close(&handle);
}

static void test_device_terminal_failure(unsigned int cpu,
					 const char *operation)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 500000000,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device terminal failure test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device terminal failure test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device terminal failure test device");
	set_mock_provider_fail_op(operation);
	if (cpu_accel_domain_start(&handle) < 0)
		fail("start device terminal failure test");
	wait_for_domain_terminal(&handle, &domain_status);
	set_mock_provider_fail_op(NULL);

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get device terminal failure status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EIO) {
		fprintf(stderr,
			"invalid device terminal failure op %s state %u result %d\n",
			operation, status.state, status.result);
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device terminal failure test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device terminal failure test");
	cpu_accel_close(&handle);
}

static void test_device_reset_failure(unsigned int cpu)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 100000000,
		.period_ns = 1000000,
		.cpus = { cpu },
	};
	struct cpu_accel_device_attach attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_status status = {};
	struct cpu_accel_handle handle;

	if (cpu_accel_open(&handle) < 0)
		fail("open device reset failure test");
	if (cpu_accel_domain_config(&handle, &config) < 0)
		fail("configure device reset failure test");
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH, &attach) < 0)
		fail("attach device reset failure test device");
	set_mock_provider_fail_op("reset");
	set_activation_fail_worker(0);
	errno = 0;
	if (cpu_accel_domain_start(&handle) == 0 || errno != ENOMEM)
		fail("start device reset failure test");
	set_activation_fail_worker(UINT32_MAX);
	set_mock_provider_fail_op(NULL);

	status.device_epoch = attach.device_epoch;
	if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS, &status) < 0)
		fail("get device reset failure status");
	if (status.state != CPU_ACCEL_DEVICE_STATE_FAILED ||
	    status.result != -EIO) {
		fprintf(stderr, "invalid device reset failure status\n");
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0)
		fail("exit device reset failure test");
	if (cpu_accel_reset(&handle) < 0)
		fail("reset device reset failure test");
	cpu_accel_close(&handle);
}

static void test_smp_manager_crash(const unsigned int *cpus,
					   unsigned int cpu_count)
{
	struct cpu_accel_device_attach device_attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_status device_status = {};
	struct cpu_accel_domain_config config = {
		.cpu_count = cpu_count,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF |
			 CPU_ACCEL_FLAG_PERSISTENT,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 60000000000ULL,
		.period_ns = 1000000,
	};
	struct cpu_accel_domain_status status = {};
	int pipes[2];
	pid_t child;
	uint64_t device_epoch;
	unsigned long long initial_quiesce_sequence;
	unsigned long long final_quiesce_sequence;
	struct cpu_accel_handle handle;

	copy_smp_cpus(&config, cpus, cpu_count);
	initial_quiesce_sequence = read_mock_provider_quiesce_sequence();
	if (pipe(pipes) < 0)
		fail("create SMP manager crash pipe");
	child = fork();
	if (child < 0)
		fail("fork SMP manager crash child");
	if (!child) {
		cpu_set_t manager_affinity;

		close(pipes[0]);
		CPU_ZERO(&manager_affinity);
		CPU_SET(0, &manager_affinity);
		if (sched_setaffinity(0, sizeof(manager_affinity),
				      &manager_affinity) < 0)
			fail("pin SMP manager crash child");
		if (cpu_accel_open(&handle) < 0)
			fail("open SMP manager crash device");
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
			  &device_attach) < 0)
			fail("attach SMP manager crash mock device");
		for (unsigned int index = 0; index < cpu_count; index++) {
			mmio_map = (struct cpu_accel_device_mmio_map){
				.device_epoch = device_attach.device_epoch,
				.size_bytes = 4096,
				.bar_index = 0,
				.worker_index = index,
			};
			if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
				  &mmio_map) < 0)
				fail("map SMP manager crash MMIO region");
		}
		if (cpu_accel_domain_config(&handle, &config) < 0)
			fail("configure SMP manager crash domain");
		if (cpu_accel_domain_start(&handle) < 0)
			fail("start SMP manager crash domain");
		device_status.device_epoch = device_attach.device_epoch;
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
			  &device_status) < 0)
			fail("get active SMP manager crash device status");
		if (device_status.state !=
			    CPU_ACCEL_DEVICE_STATE_ACTIVE ||
		    device_status.dma_mapping_count ||
		    device_status.mmio_mapping_count != cpu_count) {
			fprintf(stderr,
				"SMP manager crash device did not stay active\n");
			_exit(1);
		}
		if (write(pipes[1], &device_attach.device_epoch,
			  sizeof(device_attach.device_epoch)) !=
		    sizeof(device_attach.device_epoch))
			fail("signal SMP manager crash start");
		pause();
		_exit(0);
	}
	close(pipes[1]);
	if (read(pipes[0], &device_epoch, sizeof(device_epoch)) !=
	    sizeof(device_epoch))
		fail("wait for SMP manager crash start");
	close(pipes[0]);
	if (kill(child, SIGKILL) < 0)
		fail("kill SMP manager crash child");
	if (waitpid(child, NULL, 0) < 0)
		fail("reap SMP manager crash child");
	if (cpu_accel_open(&handle) < 0)
		fail("reopen after SMP manager crash");
	if (cpu_accel_domain_status(&handle, &status) < 0)
		fail("get SMP manager crash status");
	if (status.worker_count != cpu_count ||
	    status.joined_workers != cpu_count ||
	    status.terminal_workers != cpu_count ||
	    !terminal_state(status.state) ||
	    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
		fprintf(stderr,
			"SMP manager crash left invalid state %u mode %u workers %u/%u\n",
			status.state, handle.shared->mode,
			status.terminal_workers, status.worker_count);
		exit(1);
	}
	final_quiesce_sequence = read_mock_provider_quiesce_sequence();
	if (final_quiesce_sequence - initial_quiesce_sequence != 4) {
		fprintf(stderr,
			"SMP manager crash left quiesce sequence delta %llu\n",
			final_quiesce_sequence - initial_quiesce_sequence);
		exit(1);
	}
	device_status = (struct cpu_accel_device_status){
		.device_epoch = device_epoch,
	};
	errno = 0;
	expect_ioctl_failure("get released SMP manager crash device",
			     ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
				   &device_status), ENOENT);
	if (cpu_accel_reset(&handle) < 0)
		fail("reset after SMP manager crash");
	cpu_accel_close(&handle);
}

static void test_smp_activation_rollback(const unsigned int *cpus,
					 unsigned int cpu_count)
{
	struct cpu_accel_domain_config config = {
		.cpu_count = cpu_count,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF |
			 CPU_ACCEL_FLAG_PERSISTENT,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = 5000000000ULL,
		.period_ns = 1000000,
	};
	struct cpu_accel_domain_queue_config queue_config = {
		.queue_count = 1,
		.region_ids[0] = 1,
		.capacities[0] = 16,
	};
	struct cpu_accel_domain_status status = {};
	struct cpu_accel_handle handle;
	int start_result;
	int start_errno;

	copy_smp_cpus(&config, cpus, cpu_count);
	if (cpu_accel_open(&handle) < 0)
		fail("open SMP activation rollback device");
	if (cpu_accel_domain_config(&handle, &config) < 0) {
		cpu_accel_close(&handle);
		fail("configure SMP activation rollback domain");
	}
	errno = 0;
	if (cpu_accel_domain_queue_config(&handle, &queue_config) == 0 ||
	    errno != EINVAL) {
		cpu_accel_close(&handle);
		fail("reject SPSC queue topology for non-pipeline domain");
	}
	set_activation_fail_worker(1);
	errno = 0;
	start_result = cpu_accel_domain_start(&handle);
	start_errno = errno;
	set_activation_fail_worker(UINT32_MAX);
	if (start_result == 0)
		(void)cpu_accel_stop(&handle);
	if (cpu_accel_domain_status(&handle, &status) < 0) {
		cpu_accel_close(&handle);
		fail("get SMP activation rollback status");
	}
	if (start_result == 0 || start_errno != ENOMEM ||
	    status.state != CPU_ACCEL_STATE_ERROR ||
	    status.worker_count != cpu_count ||
	    status.terminal_workers != cpu_count ||
	    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
		fprintf(stderr,
			"SMP activation rollback failed with errno %d state %u mode %u\n",
			start_errno, status.state, handle.shared->mode);
		exit(1);
	}
	if (cpu_accel_exit(&handle) < 0) {
		cpu_accel_close(&handle);
		fail("exit SMP activation rollback domain");
	}
	if (cpu_accel_reset(&handle) < 0) {
		cpu_accel_close(&handle);
		fail("reset SMP activation rollback domain");
	}
	cpu_accel_close(&handle);
}

static void test_descriptor_passing(void)
{
	struct cpu_accel_handle handle;
	int sockets[2];
	pid_t child;
	int status;

	if (cpu_accel_open(&handle) < 0)
		fail("open descriptor passing device");
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0)
		fail("create descriptor passing socketpair");
	child = fork();
	if (child < 0)
		fail("fork descriptor passing child");
	if (!child) {
		struct cpu_accel_handle handle;
		int fd;

		close(sockets[0]);
		if (recv_fd(sockets[1], &fd) < 0)
			fail("receive accelerator descriptor");
		close(sockets[1]);
		if (cpu_accel_attach_fd(&handle, fd) < 0)
			fail("attach passed accelerator descriptor");
		if (handle.shared->abi_version < CPU_ACCEL_ABI_MIN_VERSION ||
		    handle.shared->abi_version > CPU_ACCEL_ABI_VERSION) {
			fprintf(stderr, "passed descriptor used invalid ABI\n");
			_exit(1);
		}
		cpu_accel_close(&handle);
		_exit(0);
	}
	close(sockets[1]);
	if (send_fd(sockets[0], handle.fd) < 0)
		fail("send accelerator descriptor");
	close(sockets[0]);
	if (waitpid(child, &status, 0) < 0)
		fail("reap descriptor passing child");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "descriptor passing child failed\n");
		exit(1);
	}
	cpu_accel_close(&handle);
}

static void test_exec_cloexec(bool clear_cloexec)
{
	struct cpu_accel_handle handle;
	pid_t child;
	int status;
	char fd_arg[16];
	char clear_arg[2] = { clear_cloexec ? '1' : '0', '\0' };
	char *const argv[] = {
		"/proc/self/exe",
		"--cpu-accel-exec-child",
		fd_arg,
		clear_arg,
		NULL,
	};

	if (cpu_accel_open(&handle) < 0)
		fail("open exec test device");
	snprintf(fd_arg, sizeof(fd_arg), "%d", handle.fd);
	child = fork();
	if (child < 0)
		fail("fork exec test child");
	if (!child) {
		int fd_flags;

		if (clear_cloexec) {
			fd_flags = fcntl(handle.fd, F_GETFD);
			if (fd_flags < 0 ||
			    fcntl(handle.fd, F_SETFD,
				  fd_flags & ~FD_CLOEXEC) < 0)
				fail("clear FD_CLOEXEC");
		}
		execv("/proc/self/exe", argv);
		fail("exec cpu-accel lifecycle child");
	}
	if (waitpid(child, &status, 0) < 0)
		fail("reap exec test child");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "exec test child failed\n");
		exit(1);
	}
	cpu_accel_close(&handle);
}

static void test_fork_without_exec(void)
{
	struct cpu_accel_handle handle;
	pid_t child;
	int status;

	if (cpu_accel_open(&handle) < 0)
		fail("open fork test device");
	child = fork();
	if (child < 0)
		fail("fork without exec child");
	if (!child) {
		struct cpu_accel_handle child_handle;

		memset(&child_handle, 0, sizeof(child_handle));
		child_handle.fd = handle.fd;
		child_handle.shared = handle.shared;
		if (child_handle.shared->abi_version <
			    CPU_ACCEL_ABI_MIN_VERSION ||
		    child_handle.shared->abi_version > CPU_ACCEL_ABI_VERSION) {
			fprintf(stderr, "forked descriptor used invalid ABI\n");
			_exit(1);
		}
		_exit(0);
	}
	if (waitpid(child, &status, 0) < 0)
		fail("reap fork without exec child");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "fork without exec child failed\n");
		exit(1);
	}
	cpu_accel_close(&handle);
}

int main(int argc, char **argv)
{
	unsigned int cpu = test_target_cpu();
	unsigned int smp_cpus[CPU_ACCEL_MAX_WORKERS];
	unsigned int smp_cpu_count;
	bool device_abi;

	if (argc == 4 && !strcmp(argv[1], "--cpu-accel-exec-child")) {
		struct cpu_accel_handle handle;
		int fd = atoi(argv[2]);
		bool clear_cloexec = argv[3][0] == '1';

		if (cpu_accel_attach_fd(&handle, fd) < 0) {
			if (!clear_cloexec && errno == EBADF)
				_exit(0);
			fail("attach exec child descriptor");
		}
		if (!clear_cloexec) {
			fprintf(stderr, "accidental exec retained descriptor\n");
			_exit(1);
		}
		cpu_accel_close(&handle);
		_exit(0);
	}
	if (argc != 1) {
		fprintf(stderr, "unexpected arguments\n");
		return 1;
	}
	pin_lifecycle_controller();
	device_abi = selected_abi_supports_device_tests();
	if (device_abi) {
		test_device_reset();
		test_device_manager_death();
		test_device_descriptor_lifecycle(cpu);
		test_device_domain_lifecycle(cpu);
		test_device_mmio_unmap_failure(cpu);
		test_device_interrupt_route_failure(cpu);
		test_device_active_event(cpu);
		test_device_activation_failure(cpu);
		test_device_terminal_failure(cpu, "begin_quiesce");
		test_device_terminal_failure(cpu, "end_quiesce");
		test_device_reset_failure(cpu);
	}
	smp_cpu_count = parse_smp_cpus(smp_cpus);
	if (smp_cpu_count) {
		test_smp_activation_rollback(smp_cpus, smp_cpu_count);
		test_smp_manager_crash(smp_cpus, smp_cpu_count);
		return 0;
	}
	test_manager_crash(cpu);
	test_descriptor_passing();
	test_exec_cloexec(false);
	test_exec_cloexec(true);
	test_fork_without_exec();
	return 0;
}
