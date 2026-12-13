// SPDX-License-Identifier: GPL-2.0-only

#include "cpu_accel.h"
#include "cpu_accel_workload.h"
#include "cpu_accel_user_image.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__)
/* Optional glibc exports describing this thread's registered rseq area. */
extern const ptrdiff_t __rseq_offset __attribute__((weak));
extern const unsigned int __rseq_size __attribute__((weak));
#endif

/* Keep the bounded ring-3 code in one page-aligned linker section. */
#define CPU_ACCEL_USER_IMAGE \
	__attribute__((section("cpu_accel_user_image"), aligned(4096)))
#define CPU_ACCEL_VSYSCALL_ADDR	(-10UL << 20)
#define CPU_ACCEL_MAX_USER_RECLAIM_BYTES	(64UL * 1024UL * 1024UL)
#define CPU_ACCEL_USER_PTE_TABLE_PAGES	512UL
/* A1: fixed-point scale for cycles-per-ns (milli-cycles) so a non-integer-GHz
 * TSC is not truncated to a whole integer by the calibration. */
#define CPU_ACCEL_CP_SCALE	1000UL
#define CPU_ACCEL_MAX_MOCK_DMA_BUSY_DELAY_MS	1000
#define CPU_ACCEL_MAX_MOCK_QUIESCE_TIMEOUT_MS	1000
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_COMPLETE	0x3fU
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_DMA_UNMAP_FAILED	0x37U

static volatile sig_atomic_t interrupted;

static void handle_signal(int signal_number)
{
	(void)signal_number;
	interrupted = 1;
}

struct cpu_accel_user_unmap_range;

struct cpu_accel_user_context {
	unsigned long stack_top;
	unsigned long reclaim_page;
	unsigned long reclaim_bytes;
	struct cpu_accel_shared *shared;
	struct cpu_accel_workload_region *region;
	void *mmio_mapping;
	uint64_t mmio_size;
	bool mmio_fault;
	struct cpu_accel_spsc_queue *input_queue;
	struct cpu_accel_spsc_queue *output_queue;
	int fd;
	uint64_t cycles_per_ns;
	uint32_t worker_index;
	uint32_t worker_count;
	struct cpu_accel_user_unmap_range *unmap_ranges;
	unsigned long nr_unmap_ranges;
	struct cpu_accel_domain_worker_join domain_join;
	bool use_domain_join;
};

struct cpu_accel_user_unmap_range {
	unsigned long start;
	unsigned long length;
};

struct cpu_accel_user_queue_spec {
	uint64_t token;
	uint64_t size;
	uint64_t epoch;
	uint64_t capacity;
	bool present;
};

struct cpu_accel_user_pipeline_spec {
	struct cpu_accel_user_queue_spec input;
	struct cpu_accel_user_queue_spec output;
	uint32_t worker_index;
	uint32_t worker_count;
};

#define CPU_ACCEL_MAX_USER_UNMAP_RANGES	256

static int cpu_accel_populate_file_mapping(void *mapping, size_t bytes,
					   size_t page_size,
					   bool preserve_pte_tables)
{
	for (size_t offset = 0; offset < bytes; offset += page_size) {
		const char *address = (const char *)mapping + offset;

		__asm__ volatile("movb (%0), %%al" : : "r" (address) : "rax", "memory");
	}
	if (preserve_pte_tables) {
		size_t table_bytes = page_size * CPU_ACCEL_USER_PTE_TABLE_PAGES;

		for (size_t offset = table_bytes - page_size;
		     offset < bytes; offset += table_bytes) {
			const char *address = (const char *)mapping + offset;

			/* Keep one anonymous COW PTE in each table through hole punch. */
			__asm__ volatile("movb $0x5a, (%0)" : : "r" (address) : "memory");
		}
		if (mprotect(mapping, bytes, PROT_READ))
			return -errno;
	}
	return 0;
}

struct cpu_accel_user_keep_range {
	unsigned long start;
	unsigned long end;
};

static inline uint64_t cpu_accel_read_tsc(void)
{
	uint32_t low;
	uint32_t high;

	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

/* Ordered (lfence;rdtsc) read so the oslat inter-iteration delta is not
 * skewed by a speculated-early counter.
 */
static inline uint64_t cpu_accel_read_tsc_ordered(void)
{
	uint32_t low;
	uint32_t high;

	__asm__ volatile("lfence\n\t"
			 "rdtsc"
			 : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

static inline void cpu_relax(void)
{
	__asm__ volatile("pause" ::: "memory");
}

CPU_ACCEL_USER_IMAGE
static bool cpu_accel_spsc_wait_owners(
	struct cpu_accel_spsc_queue *queue, bool producer,
	const struct cpu_accel_shared *shared)
{
	uint32_t bit = producer ? CPU_ACCEL_SPSC_OWNER_PRODUCER_READY :
				  CPU_ACCEL_SPSC_OWNER_CONSUMER_READY;

	__atomic_fetch_or(&queue->owner_ready, bit, __ATOMIC_RELEASE);
	while ((__atomic_load_n(&queue->owner_ready, __ATOMIC_ACQUIRE) &
		 (CPU_ACCEL_SPSC_OWNER_PRODUCER_READY |
		  CPU_ACCEL_SPSC_OWNER_CONSUMER_READY)) !=
	       (CPU_ACCEL_SPSC_OWNER_PRODUCER_READY |
		CPU_ACCEL_SPSC_OWNER_CONSUMER_READY)) {
		if (__atomic_load_n(&shared->stop_requested,
				    __ATOMIC_ACQUIRE))
			return false;
		cpu_relax();
	}
	return true;
}

CPU_ACCEL_USER_IMAGE
static void cpu_accel_spsc_producer_done(struct cpu_accel_spsc_queue *queue)
{
	__atomic_fetch_or(&queue->owner_ready,
			  CPU_ACCEL_SPSC_PRODUCER_DONE, __ATOMIC_RELEASE);
}

static __attribute__((always_inline)) inline long
cpu_accel_user_syscall1(long number, unsigned long arg1)
{
	long ret;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(number), "D"(arg1)
		     : "rcx", "r11", "memory");
	return ret;
}

static __attribute__((always_inline)) inline long
cpu_accel_user_syscall2(long number, unsigned long arg1, unsigned long arg2)
{
	long ret;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(number), "D"(arg1), "S"(arg2)
		     : "rcx", "r11", "memory");
	return ret;
}

static __attribute__((always_inline)) inline long
cpu_accel_user_syscall3(long number, unsigned long arg1, unsigned long arg2,
			unsigned long arg3)
{
	long ret;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(number), "D"(arg1), "S"(arg2), "d"(arg3)
		     : "rcx", "r11", "memory");
	return ret;
}

/* Switch to the admitted stack before removing the worker's normal mappings. */
CPU_ACCEL_USER_IMAGE
__attribute__((naked, noreturn))
static void cpu_accel_user_launch(struct cpu_accel_user_context *)
{
	__asm__ volatile("movq (%rdi), %rsp\n"
			 "andq $-16, %rsp\n"
			 "subq $8, %rsp\n"
			 "jmp cpu_accel_user_seal_and_start\n");
}

CPU_ACCEL_USER_IMAGE
__attribute__((noinline, noreturn, used))
static void cpu_accel_user_seal_and_start(
	struct cpu_accel_user_context *context)
{
	long ret;

	for (unsigned long i = 0; i < context->nr_unmap_ranges; i++) {
		const struct cpu_accel_user_unmap_range *range =
			&context->unmap_ranges[i];

		ret = cpu_accel_user_syscall2(SYS_munmap, range->start,
					     range->length);
		if (ret) {
			cpu_accel_user_syscall1(SYS_exit_group, 125);
			__builtin_unreachable();
		}
	}

	if (context->use_domain_join)
		ret = cpu_accel_user_syscall3(SYS_ioctl, context->fd,
					      CPU_ACCEL_IOC_DOMAIN_WORKER_JOIN,
					      (unsigned long)&context->domain_join);
	else
		ret = cpu_accel_user_syscall3(SYS_ioctl, context->fd,
					      CPU_ACCEL_IOC_START, 0);
	cpu_accel_user_syscall1(SYS_exit_group, ret < 0 ? 126 : 0);
	__builtin_unreachable();
}

CPU_ACCEL_USER_IMAGE
static long cpu_accel_user_exit_syscall(int fd)
{
	long ret;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(SYS_ioctl), "D"(fd),
		       "S"((unsigned long)CPU_ACCEL_IOC_USER_EXIT), "d"(0UL)
		     : "rcx", "r11", "memory");
	return ret;
}

CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_escape_image(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	long ret;

	__asm__ volatile("syscall"
		     : "=a"(ret)
		     : "a"(SYS_ioctl), "D"(context->fd),
		       "S"((unsigned long)CPU_ACCEL_IOC_USER_EXIT), "d"(0UL)
		     : "rcx", "r11", "memory");
	(void)ret;
	__builtin_unreachable();
}

CPU_ACCEL_USER_IMAGE
static unsigned int cpu_accel_user_lateness_bin(uint64_t lateness_ns)
{
	if (!lateness_ns)
		return 0;
	return lateness_ns > (1ULL << (CPU_ACCEL_WORKLOAD_LATENESS_BINS - 1)) ?
		CPU_ACCEL_WORKLOAD_LATENESS_BINS - 1 :
		64U - __builtin_clzll(lateness_ns);
}

CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_cyclictest(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	struct cpu_accel_workload_region *region = context->region;
	uint64_t cpm = context->cycles_per_ns;
	uint64_t start_tsc = cpu_accel_read_tsc();
	uint64_t period_ns = __atomic_load_n(&context->shared->period_ns,
					     __ATOMIC_RELAXED);
	uint64_t period_cycles;
	uint64_t deadline;
	uint64_t samples = 0;
	uint64_t max_lateness = 0;
	uint64_t min_lateness = UINT64_MAX;
	uint64_t last_lateness = 0;
	uint64_t sum_lateness = 0;
	uint32_t samples_valid = 0;

	if (!region) {
		cpu_accel_user_syscall1(SYS_exit_group, 124);
		__builtin_unreachable();
	}
	if (!cpm)
		cpm = CPU_ACCEL_CP_SCALE;
	period_cycles = (period_ns * cpm) / CPU_ACCEL_CP_SCALE;
	if (!period_cycles)
		period_cycles = 1;
	deadline = start_tsc + period_cycles;
	if (context->reclaim_page)
		(void)*(volatile unsigned char *)context->reclaim_page;

	for (;;) {
		uint64_t now = cpu_accel_read_tsc();
		uint64_t lateness_cycles;
		uint64_t lateness_ns;
		uint64_t timestamp_ns;

		if (now < deadline) {
			__asm__ volatile("pause" ::: "memory");
			continue;
		}
		lateness_cycles = now - deadline;
		lateness_ns = (lateness_cycles * CPU_ACCEL_CP_SCALE) / cpm;
		timestamp_ns = __atomic_load_n(&context->shared->start_ns,
					       __ATOMIC_RELAXED) +
			((now - start_tsc) * CPU_ACCEL_CP_SCALE) / cpm;
		if (samples_valid < CPU_ACCEL_WORKLOAD_MAX_SAMPLES) {
			((struct cpu_accel_workload_sample *)
			 (region->payload + region->samples_offset))
				[samples_valid].timestamp_ns = timestamp_ns;
			((struct cpu_accel_workload_sample *)
			 (region->payload + region->samples_offset))
				[samples_valid].lateness_ns =
				(int64_t)lateness_ns;
			samples_valid++;
		}
		samples++;
		if (lateness_ns > max_lateness)
			max_lateness = lateness_ns;
		if (lateness_ns < min_lateness)
			min_lateness = lateness_ns;
		last_lateness = lateness_ns;
		((uint64_t *)(region->payload + region->lateness_hist_offset))
			[cpu_accel_user_lateness_bin(lateness_ns)]++;
		if (lateness_ns < CPU_ACCEL_WORKLOAD_LINEAR_BINS)
			((uint64_t *)(region->payload +
				      region->linear_hist_offset))
				[lateness_ns]++;
		else
			((uint64_t *)(region->payload +
				      region->linear_hist_offset))
				[CPU_ACCEL_WORKLOAD_LINEAR_BINS]++;
		sum_lateness += lateness_ns;
		if (__atomic_load_n(&context->shared->stop_requested,
				    __ATOMIC_RELAXED))
			break;
		if (deadline > UINT64_MAX - period_cycles)
			break;
		deadline += period_cycles;
	}

	__atomic_store_n(&region->samples_produced, samples,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->samples_valid, samples_valid,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->max_lateness_ns, max_lateness,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->min_lateness_ns,
			 samples ? min_lateness : 0, __ATOMIC_RELAXED);
	__atomic_store_n(&region->last_lateness_ns, last_lateness,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->sum_lateness_ns, sum_lateness,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->work_iterations, samples,
			 __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&region->completion_sequence, 1, __ATOMIC_RELEASE);
	(void)cpu_accel_user_exit_syscall(context->fd);
	__builtin_unreachable();
}

/*
 * Tight-loop (oslat) inter-iteration latency probe. Unlike the cyclictest
 * image's periodic deadline, this runs back-to-back and records the time
 * between consecutive ordered TSC reads. On a clean owned CPU each delta is
 * small and stable; any IPI, IRQ or forced reschedule widens one delta, so
 * the histogram spikes reveal OS latency on the owned CPU.
 */
CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_oslat(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	struct cpu_accel_workload_region *region = context->region;
	uint64_t cpm = context->cycles_per_ns;
	uint64_t start_tsc;
	uint64_t prev;
	uint64_t samples = 0;
	uint64_t max_delta = 0;
	uint64_t min_delta = UINT64_MAX;
	uint64_t last_delta = 0;
	uint64_t sum_delta = 0;
	uint32_t samples_valid = 0;

	if (!region) {
		cpu_accel_user_syscall1(SYS_exit_group, 124);
		__builtin_unreachable();
	}
	if (!cpm)
		cpm = CPU_ACCEL_CP_SCALE;

	while (__atomic_load_n(&context->shared->state, __ATOMIC_ACQUIRE) !=
	       CPU_ACCEL_STATE_RUNNING) {
		if (__atomic_load_n(&context->shared->stop_requested,
				    __ATOMIC_ACQUIRE)) {
			(void)cpu_accel_user_exit_syscall(context->fd);
			__builtin_unreachable();
		}
		cpu_relax();
	}
	if (context->mmio_mapping) {
		uint8_t *mmio = context->mmio_mapping;
		uint64_t mmio_store = 0x1234567890abcdefULL;
		uint64_t mmio_load;
		bool mmio_valid = true;

		__atomic_store_n(mmio, 0xa5, __ATOMIC_RELAXED);
		mmio_valid = mmio_valid &&
			__atomic_load_n(mmio, __ATOMIC_RELAXED) == 0xa5;
		__atomic_store_n((uint16_t *)(mmio + 1), 0x1234,
				 __ATOMIC_RELAXED);
		mmio_valid = mmio_valid &&
			__atomic_load_n((uint16_t *)(mmio + 1),
					__ATOMIC_RELAXED) == 0x1234;
		__atomic_store_n((uint32_t *)(mmio + 3), 0x89abcdef,
				 __ATOMIC_RELAXED);
		mmio_valid = mmio_valid &&
			__atomic_load_n((uint32_t *)(mmio + 3),
					__ATOMIC_RELAXED) == 0x89abcdef;
		__atomic_store_n((uint64_t *)(mmio + 7), mmio_store,
				 __ATOMIC_RELAXED);
		mmio_load = __atomic_load_n((uint64_t *)(mmio + 7),
					    __ATOMIC_RELAXED);
		mmio_valid = mmio_valid && mmio_load == mmio_store;
		region->mmio_store_value = mmio_store;
		region->mmio_load_value = mmio_load;
		region->mmio_test_valid = mmio_valid;
		if (context->mmio_fault) {
			(void)__atomic_load_n(mmio + context->mmio_size,
					      __ATOMIC_RELAXED);
		}
	}
	start_tsc = cpu_accel_read_tsc_ordered();
	prev = start_tsc;

	for (;;) {
		uint64_t now = cpu_accel_read_tsc_ordered();
		uint64_t delta_ns = ((now - prev) * CPU_ACCEL_CP_SCALE) / cpm;

		prev = now;
		if (samples_valid < CPU_ACCEL_WORKLOAD_MAX_SAMPLES) {
			struct cpu_accel_workload_sample *sample =
				(void *)(region->payload +
					 region->samples_offset);

			sample[samples_valid].timestamp_ns =
				__atomic_load_n(&context->shared->start_ns,
						__ATOMIC_RELAXED) +
				((now - start_tsc) * CPU_ACCEL_CP_SCALE) / cpm;
			sample[samples_valid].lateness_ns = delta_ns;
			samples_valid++;
		}
		samples++;
		if (delta_ns > max_delta)
			max_delta = delta_ns;
		if (delta_ns < min_delta)
			min_delta = delta_ns;
		last_delta = delta_ns;
		((uint64_t *)(region->payload + region->lateness_hist_offset))
			[cpu_accel_user_lateness_bin(delta_ns)]++;
		if (delta_ns < CPU_ACCEL_WORKLOAD_LINEAR_BINS)
			((uint64_t *)(region->payload +
				      region->linear_hist_offset))
				[delta_ns]++;
		else
			((uint64_t *)(region->payload +
				      region->linear_hist_offset))
				[CPU_ACCEL_WORKLOAD_LINEAR_BINS]++;
		sum_delta += delta_ns;
		if (__atomic_load_n(&context->shared->stop_requested,
				    __ATOMIC_RELAXED))
			break;
	}

	__atomic_store_n(&region->samples_produced, samples,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->samples_valid, samples_valid,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->max_lateness_ns, max_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->min_lateness_ns,
			 samples ? min_delta : 0, __ATOMIC_RELAXED);
	__atomic_store_n(&region->last_lateness_ns, last_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->sum_lateness_ns, sum_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->work_iterations, samples,
			 __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&region->completion_sequence, 1, __ATOMIC_RELEASE);
	(void)cpu_accel_user_exit_syscall(context->fd);
	__builtin_unreachable();
}

CPU_ACCEL_USER_IMAGE
static bool cpu_accel_spsc_enqueue(struct cpu_accel_spsc_queue *queue,
				   uint64_t sequence, uint64_t value,
				   const struct cpu_accel_shared *shared)
{
	for (;;) {
		uint64_t head = __atomic_load_n(&queue->producer.head,
						__ATOMIC_RELAXED);
		uint64_t tail = __atomic_load_n(&queue->consumer.tail,
						__ATOMIC_ACQUIRE);
		struct cpu_accel_spsc_slot *slot;
		bool counted_full = false;

		while (head - tail >= queue->capacity) {
			if (!counted_full) {
				queue->producer.full_events++;
				counted_full = true;
			}
			if (__atomic_load_n(&shared->stop_requested,
					    __ATOMIC_ACQUIRE))
				return false;
			cpu_relax();
			tail = __atomic_load_n(&queue->consumer.tail,
					       __ATOMIC_ACQUIRE);
		}
		slot = &queue->slots[head & queue->slot_mask];
		slot->sequence = sequence;
		slot->value = value;
		__atomic_store_n(&queue->producer.head, head + 1,
				 __ATOMIC_RELEASE);
		queue->producer.enqueued++;
		queue->producer.checksum += sequence ^ value;
		return true;
	}
}

CPU_ACCEL_USER_IMAGE
static bool cpu_accel_spsc_dequeue(struct cpu_accel_spsc_queue *queue,
				   uint64_t *sequence, uint64_t *value,
				   const struct cpu_accel_shared *shared)
{
	for (;;) {
		uint64_t tail = __atomic_load_n(&queue->consumer.tail,
						__ATOMIC_RELAXED);
		uint64_t head = __atomic_load_n(&queue->producer.head,
						__ATOMIC_ACQUIRE);
		const struct cpu_accel_spsc_slot *slot;
		bool counted_empty = false;

		while (head == tail) {
			if (!counted_empty) {
				queue->consumer.empty_events++;
				counted_empty = true;
			}
			if (__atomic_load_n(&shared->stop_requested,
					    __ATOMIC_ACQUIRE))
				return false;
			if (__atomic_load_n(&queue->owner_ready,
					    __ATOMIC_ACQUIRE) &
			    CPU_ACCEL_SPSC_PRODUCER_DONE)
				return false;
			cpu_relax();
			head = __atomic_load_n(&queue->producer.head,
					       __ATOMIC_ACQUIRE);
		}
		slot = &queue->slots[tail & queue->slot_mask];
		*sequence = slot->sequence;
		*value = slot->value;
		__atomic_store_n(&queue->consumer.tail, tail + 1,
				 __ATOMIC_RELEASE);
		queue->consumer.dequeued++;
		queue->consumer.checksum += *sequence ^ *value;
		return true;
	}
}

CPU_ACCEL_USER_IMAGE
struct cpu_accel_user_latency_state {
	uint64_t samples;
	uint64_t max_delta;
	uint64_t min_delta;
	uint64_t last_delta;
	uint64_t sum_delta;
	uint32_t samples_valid;
};

CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_record_latency(
	struct cpu_accel_workload_region *region,
	struct cpu_accel_user_latency_state *latency,
	uint64_t delta_ns, uint64_t timestamp_ns)
{
	if (latency->samples_valid < CPU_ACCEL_WORKLOAD_MAX_SAMPLES) {
		struct cpu_accel_workload_sample *sample =
			(void *)(region->payload + region->samples_offset);

		sample[latency->samples_valid].timestamp_ns = timestamp_ns;
		sample[latency->samples_valid].lateness_ns = delta_ns;
		latency->samples_valid++;
	}
	latency->samples++;
	if (delta_ns > latency->max_delta)
		latency->max_delta = delta_ns;
	if (delta_ns < latency->min_delta)
		latency->min_delta = delta_ns;
	latency->last_delta = delta_ns;
	((uint64_t *)(region->payload + region->lateness_hist_offset))
		[cpu_accel_user_lateness_bin(delta_ns)]++;
	if (delta_ns < CPU_ACCEL_WORKLOAD_LINEAR_BINS)
		((uint64_t *)(region->payload + region->linear_hist_offset))
			[delta_ns]++;
	else
		((uint64_t *)(region->payload + region->linear_hist_offset))
			[CPU_ACCEL_WORKLOAD_LINEAR_BINS]++;
	latency->sum_delta += delta_ns;
}

CPU_ACCEL_USER_IMAGE
__attribute__((optimize("no-tree-vectorize", "no-tree-slp-vectorize")))
static void cpu_accel_user_pipeline(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	struct cpu_accel_workload_region *region = context->region;
	struct cpu_accel_user_latency_state latency = {
		.min_delta = UINT64_MAX,
	};
	uint64_t cpm = context->cycles_per_ns;
	uint64_t start_tsc;
	uint64_t duration_cycles;
	uint64_t input_sequence = 0;
	uint64_t output_sequence = 0;
	uint64_t enqueued = 0;
	uint64_t dequeued = 0;
	uint64_t max_backlog = 0;

	if (!region || context->worker_index >= context->worker_count ||
	    (!context->input_queue && context->worker_index) ||
	    (context->input_queue && context->worker_index + 1 >
	     context->worker_count) ||
	    (!context->output_queue &&
	     context->worker_index + 1 != context->worker_count) ||
	    (context->output_queue &&
	     context->worker_index + 1 >= context->worker_count)) {
		cpu_accel_user_syscall1(SYS_exit_group, 124);
		__builtin_unreachable();
	}
	if (!cpm)
		cpm = CPU_ACCEL_CP_SCALE;
	while (__atomic_load_n(&context->shared->state, __ATOMIC_ACQUIRE) !=
	       CPU_ACCEL_STATE_RUNNING) {
		if (__atomic_load_n(&context->shared->stop_requested,
				    __ATOMIC_ACQUIRE)) {
			(void)cpu_accel_user_exit_syscall(context->fd);
			__builtin_unreachable();
		}
		cpu_relax();
	}

	start_tsc = cpu_accel_read_tsc_ordered();
	duration_cycles = (__atomic_load_n(&context->shared->duration_ns,
					   __ATOMIC_RELAXED) * cpm) /
		CPU_ACCEL_CP_SCALE;
	for (;;) {
		uint64_t now = cpu_accel_read_tsc_ordered();
		bool duration_done = now - start_tsc >= duration_cycles;
		bool stop_requested = __atomic_load_n(
			&context->shared->stop_requested, __ATOMIC_RELAXED);
		uint64_t operation_start;
		uint64_t operation_end;
		uint64_t sequence;
		uint64_t value;

		if (stop_requested)
			break;
		if (!context->input_queue) {
			if (duration_done)
				break;
			operation_start = cpu_accel_read_tsc_ordered();
			if (!cpu_accel_spsc_enqueue(context->output_queue,
						    output_sequence,
						    output_sequence ^ 0x5a,
						    context->shared))
				break;
			output_sequence++;
			enqueued++;
			operation_end = cpu_accel_read_tsc_ordered();
			cpu_accel_user_record_latency(
				region, &latency,
				((operation_end - operation_start) *
				 CPU_ACCEL_CP_SCALE) / cpm,
				__atomic_load_n(&context->shared->start_ns,
						__ATOMIC_RELAXED) +
				((operation_end - start_tsc) *
				 CPU_ACCEL_CP_SCALE) / cpm);
		} else {
			operation_start = cpu_accel_read_tsc_ordered();
			if (!cpu_accel_spsc_dequeue(context->input_queue,
						    &sequence, &value,
						    context->shared)) {
				if (duration_done)
					break;
				continue;
			}
			if (sequence != input_sequence ||
			    value != (input_sequence ^ 0x5a)) {
				cpu_accel_user_syscall1(SYS_exit_group, 91);
				__builtin_unreachable();
			}
			input_sequence++;
			dequeued++;
			operation_end = cpu_accel_read_tsc_ordered();
			cpu_accel_user_record_latency(
				region, &latency,
				((operation_end - operation_start) *
				 CPU_ACCEL_CP_SCALE) / cpm,
				__atomic_load_n(&context->shared->start_ns,
						__ATOMIC_RELAXED) +
				((operation_end - start_tsc) *
				 CPU_ACCEL_CP_SCALE) / cpm);
			if (context->output_queue) {
				operation_start = cpu_accel_read_tsc_ordered();
				if (!cpu_accel_spsc_enqueue(
						context->output_queue,
						output_sequence,
						output_sequence ^ 0x5a,
						context->shared))
					break;
				output_sequence++;
				enqueued++;
				operation_end = cpu_accel_read_tsc_ordered();
				cpu_accel_user_record_latency(
					region, &latency,
					((operation_end - operation_start) *
					 CPU_ACCEL_CP_SCALE) / cpm,
					__atomic_load_n(
						&context->shared->start_ns,
						__ATOMIC_RELAXED) +
					((operation_end - start_tsc) *
					 CPU_ACCEL_CP_SCALE) / cpm);
			}
		}
		if (context->output_queue) {
			uint64_t backlog =
				__atomic_load_n(
					&context->output_queue->producer.head,
					__ATOMIC_RELAXED) -
				__atomic_load_n(
					&context->output_queue->consumer.tail,
					__ATOMIC_RELAXED);

			if (backlog > max_backlog)
				max_backlog = backlog;
		}
	}

	if (context->output_queue)
		cpu_accel_spsc_producer_done(context->output_queue);

	__atomic_store_n(&region->samples_produced, latency.samples,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->samples_valid, latency.samples_valid,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->max_lateness_ns, latency.max_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->min_lateness_ns,
			 latency.samples ? latency.min_delta : 0,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->last_lateness_ns, latency.last_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->sum_lateness_ns, latency.sum_delta,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->work_iterations, enqueued + dequeued,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_enqueued, enqueued,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_dequeued, dequeued,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_full_events,
			 context->output_queue ?
			 context->output_queue->producer.full_events : 0,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_empty_events,
			 context->input_queue ?
			 context->input_queue->consumer.empty_events : 0,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_max_backlog, max_backlog,
			 __ATOMIC_RELAXED);
	__atomic_store_n(&region->queue_checksum,
			 (context->output_queue ?
			  context->output_queue->producer.checksum : 0) +
			 (context->input_queue ?
			  context->input_queue->consumer.checksum : 0),
			 __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&region->completion_sequence, 1, __ATOMIC_RELEASE);
	(void)cpu_accel_user_exit_syscall(context->fd);
	__builtin_unreachable();
}

CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_region_workload(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	struct cpu_accel_workload_region *region = context->region;
	uint64_t bytes;
	uint64_t entries;
	uint64_t block_bytes;
	uint64_t input_offset;
	uint64_t output_offset;
	uint64_t manager_ready;

	if (!region || region->region_role !=
	    CPU_ACCEL_WORKLOAD_ROLE_BUFFER) {
		cpu_accel_user_syscall1(SYS_exit_group, 124);
		__builtin_unreachable();
	}
	bytes = region->work_bytes;
	entries = __atomic_load_n(&region->ring_entries,
				  __ATOMIC_RELAXED);
	block_bytes = __atomic_load_n(&region->ring_block_bytes,
				      __ATOMIC_RELAXED);
	if (!bytes || !entries || !block_bytes ||
	    entries > CPU_ACCEL_WORKLOAD_RING_MAX_ENTRIES ||
	    block_bytes != (bytes + entries - 1) / entries) {
		cpu_accel_user_syscall1(SYS_exit_group, 124);
		__builtin_unreachable();
	}
	do {
		manager_ready = __atomic_load_n(&region->manager_ready,
						__ATOMIC_ACQUIRE);
		if (manager_ready != 1)
			__asm__ volatile("pause" ::: "memory");
	} while (manager_ready == 0);
	if (manager_ready != 1) {
		cpu_accel_user_syscall1(SYS_exit_group, 127);
		__builtin_unreachable();
	}
	input_offset = region->payload_offset;
	output_offset = region->payload_offset + bytes;
	for (uint64_t entry = 0; entry < entries; entry++) {
		uint64_t base = entry * block_bytes;
		uint64_t count = block_bytes;

		if (count > bytes - base)
			count = bytes - base;
		while (__atomic_load_n(&region->command_sequence,
				       __ATOMIC_ACQUIRE) <= entry)
			__asm__ volatile("pause" ::: "memory");
		for (uint64_t index = 0; index < count; index++)
			region->payload[output_offset + base + index] =
				(uint8_t)(region->payload[input_offset + base +
							  index] ^ 0x5a);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		__atomic_store_n(&region->result_sequence, entry + 1,
				 __ATOMIC_RELEASE);
	}
	__atomic_store_n(&region->work_iterations, 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&region->completion_sequence, 1, __ATOMIC_RELEASE);
	(void)cpu_accel_user_exit_syscall(context->fd);
	__builtin_unreachable();
}

/* Deliberately ignores the control mapping; recovery must be used to exit. */
CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_hang(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	uint64_t value = context->cycles_per_ns;

	for (;;) {
		value ^= cpu_accel_read_tsc();
		__asm__ volatile("pause" : "+r"(value) :: "memory");
	}
}

/*
 * Test-only owner-death workload.  Unlike cyclictest/hang this loop takes a
 * signal checkpoint (getpid) once per period, so a pending SIGKILL is
 * delivered while the user image is still active.  The owner then exits
 * through do_exit() without the USER_EXIT ioctl, exercising the
 * sched_process_exit death-detection path.  A clean duration/stop exit
 * still uses USER_EXIT.
 */
CPU_ACCEL_USER_IMAGE
static void cpu_accel_user_death(void *argument)
{
	struct cpu_accel_user_context *context = argument;
	struct cpu_accel_shared *shared = context->shared;
	uint64_t cycles_per_ns = context->cycles_per_ns;
	uint64_t start_tsc = cpu_accel_read_tsc();
	uint64_t period_ns = __atomic_load_n(&shared->period_ns,
					      __ATOMIC_RELAXED);
	uint64_t duration_ns = __atomic_load_n(&shared->duration_ns,
					       __ATOMIC_RELAXED);
	uint64_t period_cycles;
	uint64_t duration_cycles;
	uint64_t now;

	if (!cycles_per_ns)
		cycles_per_ns = 1;
	period_cycles = period_ns * cycles_per_ns;
	duration_cycles = duration_ns * cycles_per_ns;
	if (!period_cycles)
		period_cycles = 1;
	if (!duration_cycles)
		duration_cycles = period_cycles;

	for (;;) {
		(void)cpu_accel_user_syscall1(SYS_getpid, 0);
		now = cpu_accel_read_tsc();
		if (__atomic_load_n(&shared->stop_requested, __ATOMIC_RELAXED) ||
		    now - start_tsc >= duration_cycles)
			break;
		while (cpu_accel_read_tsc() < now + period_cycles)
			__asm__ volatile("pause" ::: "memory");
	}

	(void)cpu_accel_user_exit_syscall(context->fd);
	__builtin_unreachable();
}

static uint64_t cpu_accel_calibrate_cycles_per_ns(void)
{
	struct timespec start, end, delay = {
		.tv_sec = 0,
		.tv_nsec = 10000000,
	};
	uint64_t start_tsc;
	uint64_t end_tsc;
	uint64_t start_ns;
	uint64_t end_ns;
	uint64_t elapsed_ns;
	uint64_t cycles;

	if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
		return 1;
	start_tsc = cpu_accel_read_tsc();
	nanosleep(&delay, NULL);
	end_tsc = cpu_accel_read_tsc();
	if (clock_gettime(CLOCK_MONOTONIC, &end) < 0)
		return 1;
	start_ns = (uint64_t)start.tv_sec * 1000000000ULL + start.tv_nsec;
	end_ns = (uint64_t)end.tv_sec * 1000000000ULL + end.tv_nsec;
	elapsed_ns = end_ns - start_ns;
	cycles = end_tsc - start_tsc;
	if (!elapsed_ns || (cycles * CPU_ACCEL_CP_SCALE) / elapsed_ns == 0)
		return CPU_ACCEL_CP_SCALE;
	/* A1: milli-cycles per ns (1000x) so a non-integer-GHz TSC keeps its
	 * fractional part instead of being truncated to a whole integer. */
	return (cycles * CPU_ACCEL_CP_SCALE) / elapsed_ns;
}

static int cpu_accel_add_unmap_range(struct cpu_accel_user_context *context,
				     unsigned long start,
				     unsigned long end)
{
	struct cpu_accel_user_unmap_range *range;

	if (start >= end)
		return 0;
	if (context->nr_unmap_ranges >= CPU_ACCEL_MAX_USER_UNMAP_RANGES)
		return -E2BIG;

	range = &context->unmap_ranges[context->nr_unmap_ranges++];
	range->start = start;
	range->length = end - start;
	return 0;
}

static void cpu_accel_sort_keep_ranges(struct cpu_accel_user_keep_range *ranges,
				       unsigned int nr_ranges)
{
	for (unsigned int i = 1; i < nr_ranges; i++) {
		struct cpu_accel_user_keep_range range = ranges[i];
		unsigned int j = i;

		while (j && ranges[j - 1].start > range.start) {
			ranges[j] = ranges[j - 1];
			j--;
		}
		ranges[j] = range;
	}
}

static int cpu_accel_get_rseq_keep_range(unsigned long page_size,
					 unsigned long *start,
					 unsigned long *end)
{
	*start = 0;
	*end = 0;
#if defined(__x86_64__)
	uintptr_t thread_pointer;
	uintptr_t rseq_start;
	uintptr_t rseq_end;
	intptr_t signed_start;

	if (!&__rseq_offset || !&__rseq_size || !__rseq_size)
		return 0;
	if (!page_size || (page_size & (page_size - 1)) ||
	    __rseq_size > page_size)
		return -E2BIG;
	thread_pointer = (uintptr_t)__builtin_thread_pointer();
	if (__builtin_add_overflow((intptr_t)thread_pointer, __rseq_offset,
				   &signed_start) || signed_start <= 0)
		return -EINVAL;
	rseq_start = (uintptr_t)signed_start;
	if (rseq_start > UINTPTR_MAX - __rseq_size)
		return -EINVAL;
	rseq_end = rseq_start + __rseq_size;
	if (rseq_end > UINTPTR_MAX - (page_size - 1))
		return -EINVAL;
	*start = rseq_start & ~((uintptr_t)page_size - 1);
	*end = (rseq_end + page_size - 1) & ~((uintptr_t)page_size - 1);
#else
	(void)page_size;
#endif
	return 0;
}

static int cpu_accel_collect_unmap_ranges(
	struct cpu_accel_handle *handle, struct cpu_accel_user_context *context,
	unsigned long image_start, unsigned long image_end,
	unsigned long stack_start, unsigned long stack_end,
	unsigned long rseq_start, unsigned long rseq_end,
	unsigned long page_size)
{
	struct cpu_accel_user_keep_range keep[10] = {
		{ .start = image_start, .end = image_end },
		{ .start = stack_start, .end = stack_end },
		{ .start = (uintptr_t)handle->shared,
		  .end = (uintptr_t)handle->shared + CPU_ACCEL_MAP_SIZE },
		{ .start = (uintptr_t)context->shared,
		  .end = (uintptr_t)context->shared + CPU_ACCEL_MAP_SIZE },
		{ .start = (uintptr_t)context->region,
		  .end = context->region ?
			(uintptr_t)context->region +
			context->region->region_size : 0 },
		{ .start = rseq_start, .end = rseq_end },
		{ .start = context->reclaim_page,
		  .end = context->reclaim_page ?
			context->reclaim_page + context->reclaim_bytes : 0 },
		{ .start = (uintptr_t)context->input_queue,
		  .end = context->input_queue ?
			(uintptr_t)context->input_queue +
			context->input_queue->region_size : 0 },
		{ .start = (uintptr_t)context->output_queue,
		  .end = context->output_queue ?
			(uintptr_t)context->output_queue +
			context->output_queue->region_size : 0 },
		{ .start = (uintptr_t)context->mmio_mapping,
		  .end = context->mmio_mapping ?
			(uintptr_t)context->mmio_mapping +
			context->mmio_size : 0 },
	};
	FILE *maps;
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length;
	int ret = 0;

	cpu_accel_sort_keep_ranges(keep, sizeof(keep) / sizeof(keep[0]));
	maps = fopen("/proc/self/maps", "r");
	if (!maps)
		return -errno;

	while ((length = getline(&line, &capacity, maps)) >= 0) {
		unsigned long start, end, cursor;

		if (sscanf(line, "%lx-%lx", &start, &end) != 2 || start >= end) {
			ret = -EINVAL;
			break;
		}
		/* x86 keeps this fixed legacy mapping; munmap rejects it. */
		if (start == CPU_ACCEL_VSYSCALL_ADDR &&
		    end - start == page_size)
			continue;
		cursor = start;
		for (unsigned int i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
			if (keep[i].end <= cursor || keep[i].start >= end)
				continue;
			if (keep[i].start > cursor) {
				unsigned long stop = keep[i].start < end ?
					keep[i].start : end;

				ret = cpu_accel_add_unmap_range(context, cursor, stop);
				if (ret)
					goto out;
			}
			if (keep[i].end > cursor)
				cursor = keep[i].end;
			if (cursor >= end)
				break;
		}
		ret = cpu_accel_add_unmap_range(context, cursor, end);
		if (ret)
			break;
	}
	if (!ret && ferror(maps))
		ret = -EIO;

out:
	free(line);
	fclose(maps);
	return ret;
}

static int parse_u64(const char *text, uint64_t *value)
{
	char *end;
	unsigned long long parsed;

	errno = 0;
	parsed = strtoull(text, &end, 0);
	if (errno || end == text || *end || parsed > UINT64_MAX)
		return -1;
	*value = parsed;
	return 0;
}

static uint64_t cpu_accel_hist_total(
		const struct cpu_accel_workload_region *region)
{
	uint64_t total = 0;

	if (!region)
		return 0;
	for (unsigned int i = 0; i < CPU_ACCEL_WORKLOAD_LATENESS_BINS; i++)
		total += ((const uint64_t *)
			  (region->payload + region->lateness_hist_offset))[i];
	return total;
}

/* Upper edge of the log2 bin containing the given permille rank. */
static uint64_t cpu_accel_hist_percentile(
		const struct cpu_accel_workload_region *region,
		uint64_t total, uint32_t permille)
{
	uint64_t target = (total * permille + 999) / 1000;
	uint64_t cum = 0;
	unsigned int i;

	if (!total || !target)
		return 0;
	for (i = 0; i < CPU_ACCEL_WORKLOAD_LATENESS_BINS; i++) {
		cum += ((const uint64_t *)
			(region->payload + region->lateness_hist_offset))[i];
		if (cum >= target)
			return i ? 1ULL << i : 0;
	}
	return 0;
}

static void print_status(const struct cpu_accel_shared *shared,
			 const struct cpu_accel_workload_region *region,
			 uint64_t work_bytes)
{
	bool telemetry_region = region &&
		region->region_role == CPU_ACCEL_WORKLOAD_ROLE_TELEMETRY;
	uint64_t user_active_ns =
		shared->user_active_end_ns > shared->user_active_start_ns ?
		shared->user_active_end_ns - shared->user_active_start_ns : 0;
	uint64_t hist_total = telemetry_region ?
		cpu_accel_hist_total(region) : 0;
	uint64_t avg_lateness_ns = hist_total ?
		(uint64_t)region->sum_lateness_ns / hist_total : 0;
	uint64_t samples = region ? region->samples_produced : 0;
	uint64_t max_lateness = region ? region->max_lateness_ns : 0;
	uint64_t min_lateness = region ? region->min_lateness_ns : 0;
	uint64_t last_lateness = region ? region->last_lateness_ns : 0;
	uint64_t work_iterations = region ? region->work_iterations : 0;

	printf("state=%u mode=%u sequence=%" PRIu64 " cpu=%u backend=%u backend_flags=%u"
	       " recovery_state=%u recovery_error=%d recovery_attempts=%u"
	       " recovery_requested_ns=%" PRIu64
	       " recovery_completed_ns=%" PRIu64 " samples=%" PRIu64
	       " max_lateness_ns=%" PRIu64 " min_lateness_ns=%" PRIu64
	       " last_lateness_ns=%" PRIu64 " duration_ns=%" PRIu64
	       " period_ns=%" PRIu64 " region_count=%u region_set_epoch=%"
	       PRIu64 " workload=%u work_bytes=%" PRIu64
	       " work_iterations=%" PRIu64
	       " lifecycle_entry_ns=%" PRIu64 " lifecycle_exit_ns=%" PRIu64
	       " user_active_start_ns=%" PRIu64
	       " user_active_end_ns=%" PRIu64 " user_active_ns=%" PRIu64
	       " user_escape_count=%" PRIu64
	       " irq_count=%" PRIu64
	       " irq_quarantined=%u irq_quarantine_blockers=%u"
	       " softirq_count=%" PRIu64 " timer_softirq_count=%" PRIu64
	       " hrtimer_softirq_count=%" PRIu64 " rcu_softirq_count=%" PRIu64
	       " sched_softirq_count=%" PRIu64 " workqueue_queued=%" PRIu64
	       " workqueue_executed=%" PRIu64 " context_switches=%" PRIu64
	       " need_resched_samples=%" PRIu64 " arch_irq_count=%" PRIu64
	       " arch_ipi_count=%" PRIu64 " arch_tlb_count=%" PRIu64
	       " arch_tlb_shootdown_targets=%" PRIu64
	       " arch_reschedule_deferred=%" PRIu64
	       " arch_call_function_deferred=%" PRIu64
	       " arch_nmi_count=%" PRIu64
	       " arch_mce_exception_count=%" PRIu64
	       " arch_mce_poll_count=%" PRIu64
	       " need_resched_entry=%u need_resched_exit=%u"
	       " softirq_pending_entry=%u softirq_pending_exit=%u"
	       " preempt_count_entry=%u preempt_count_exit=%u"
	       " arch_counters_valid=%u lifecycle_cpu_entry=%u"
	       " lifecycle_cpu_exit=%u migration_detected=%u"
	       " hist_total=%" PRIu64
	       " hist_p50_ns=%" PRIu64 " hist_p90_ns=%" PRIu64
	       " hist_p99_ns=%" PRIu64 " hist_p999_ns=%" PRIu64
	       " avg_lateness_ns=%" PRIu64 "\n",
	       shared->state, shared->mode, (uint64_t)shared->sequence,
	       shared->cpu,
	       shared->backend,
	       shared->backend_flags,
	       shared->recovery_state,
	       shared->recovery_error,
	       shared->recovery_attempts,
	       (uint64_t)shared->recovery_requested_ns,
	       (uint64_t)shared->recovery_completed_ns,
		       samples,
		       max_lateness,
		       min_lateness,
		       last_lateness,
	       (uint64_t)shared->duration_ns, (uint64_t)shared->period_ns,
		       shared->region_count,
		       (uint64_t)shared->region_set_epoch,
		       shared->workload, work_bytes,
		       work_iterations,
	       (uint64_t)shared->lifecycle_entry_ns,
	       (uint64_t)shared->lifecycle_exit_ns,
	       (uint64_t)shared->user_active_start_ns,
	       (uint64_t)shared->user_active_end_ns,
	       user_active_ns,
	       (uint64_t)shared->user_escape_count,
	       (uint64_t)shared->irq_count,
	       shared->irq_quarantined, shared->irq_quarantine_blockers,
	       (uint64_t)shared->softirq_count,
	       (uint64_t)shared->timer_softirq_count,
	       (uint64_t)shared->hrtimer_softirq_count,
	       (uint64_t)shared->rcu_softirq_count,
	       (uint64_t)shared->sched_softirq_count,
	       (uint64_t)shared->workqueue_queued,
	       (uint64_t)shared->workqueue_executed,
	       (uint64_t)shared->context_switches,
	       (uint64_t)shared->need_resched_samples,
	       (uint64_t)shared->arch_irq_count,
	       (uint64_t)shared->arch_ipi_count,
	       (uint64_t)shared->arch_tlb_count,
	       (uint64_t)shared->arch_tlb_shootdown_targets,
	       (uint64_t)shared->arch_reschedule_deferred,
	       (uint64_t)shared->arch_call_function_deferred,
	       (uint64_t)shared->arch_nmi_count,
	       (uint64_t)shared->arch_mce_exception_count,
	       (uint64_t)shared->arch_mce_poll_count,
	       shared->need_resched_entry, shared->need_resched_exit,
	       shared->softirq_pending_entry, shared->softirq_pending_exit,
	       shared->preempt_count_entry, shared->preempt_count_exit,
	       shared->arch_counters_valid,
	       shared->lifecycle_cpu_entry, shared->lifecycle_cpu_exit,
	       shared->migration_detected,
		       hist_total,
		       region ? cpu_accel_hist_percentile(region, hist_total,
							  500) : 0,
		       region ? cpu_accel_hist_percentile(region, hist_total,
							  900) : 0,
		       region ? cpu_accel_hist_percentile(region, hist_total,
							  990) : 0,
		       region ? cpu_accel_hist_percentile(region, hist_total,
							  999) : 0,
	       (uint64_t)avg_lateness_ns);

	if (!telemetry_region)
		return;
	for (unsigned int i = 0; i < CPU_ACCEL_WORKLOAD_LATENESS_BINS; i++) {
		uint64_t count = ((const uint64_t *)
			(region->payload + region->lateness_hist_offset))[i];

		if (!count)
			continue;
		printf("lateness_hist_bin=%u range_ns=[%" PRIu64 ",%" PRIu64
		       ") count=%" PRIu64 "\n", i,
		       (uint64_t)(i ? 1ULL << (i - 1) : 0),
		       (uint64_t)(1ULL << i),
		       count);
	}

	for (unsigned int i = 0; i <= CPU_ACCEL_WORKLOAD_LINEAR_BINS; i++) {
		uint64_t count = ((const uint64_t *)
			(region->payload + region->linear_hist_offset))[i];

		if (!count)
			continue;
		if (i < CPU_ACCEL_WORKLOAD_LINEAR_BINS)
			printf("linear_ns_hist_ns=%u count=%" PRIu64 "\n", i,
			       count);
		else
			printf("linear_ns_hist_ns>=%u count=%" PRIu64 "\n",
			       (unsigned int)CPU_ACCEL_WORKLOAD_LINEAR_BINS,
			       count);
	}
}

static void print_worker_status(unsigned int index, unsigned int cpu,
				unsigned int state, int result,
				const struct cpu_accel_shared *shared,
				const struct cpu_accel_workload_region *region,
				uint64_t work_bytes)
{
	bool telemetry_region = region &&
		region->region_role == CPU_ACCEL_WORKLOAD_ROLE_TELEMETRY;
	uint64_t user_active_ns =
		shared->user_active_end_ns > shared->user_active_start_ns ?
		shared->user_active_end_ns - shared->user_active_start_ns : 0;
	uint64_t hist_total = telemetry_region ?
		cpu_accel_hist_total(region) : 0;
	uint64_t avg_lateness_ns = hist_total ?
		(uint64_t)region->sum_lateness_ns / hist_total : 0;
	uint64_t samples = region ? region->samples_produced : 0;
	uint64_t max_lateness = region ? region->max_lateness_ns : 0;
	uint64_t min_lateness = region ? region->min_lateness_ns : 0;
	uint64_t last_lateness = region ? region->last_lateness_ns : 0;
	uint64_t work_iterations = region ? region->work_iterations : 0;

	printf("worker=%u cpu=%u state=%u result=%d"
	       " mode=%u sequence=%" PRIu64
	       " backend=%u backend_flags=%u"
	       " recovery_state=%u recovery_error=%d recovery_attempts=%u"
	       " recovery_requested_ns=%" PRIu64
	       " recovery_completed_ns=%" PRIu64 " samples=%" PRIu64
	       " max_lateness_ns=%" PRIu64 " min_lateness_ns=%" PRIu64
	       " last_lateness_ns=%" PRIu64 " duration_ns=%" PRIu64
	       " period_ns=%" PRIu64 " region_count=%u region_set_epoch=%"
	       PRIu64 " workload=%u work_bytes=%" PRIu64
	       " work_iterations=%" PRIu64
	       " lifecycle_entry_ns=%" PRIu64 " lifecycle_exit_ns=%" PRIu64
	       " user_active_start_ns=%" PRIu64
	       " user_active_end_ns=%" PRIu64 " user_active_ns=%" PRIu64
	       " user_escape_count=%" PRIu64
	       " irq_count=%" PRIu64
	       " irq_quarantined=%u irq_quarantine_blockers=%u"
	       " softirq_count=%" PRIu64 " timer_softirq_count=%" PRIu64
	       " hrtimer_softirq_count=%" PRIu64 " rcu_softirq_count=%" PRIu64
	       " sched_softirq_count=%" PRIu64 " workqueue_queued=%" PRIu64
	       " workqueue_executed=%" PRIu64 " context_switches=%" PRIu64
	       " need_resched_samples=%" PRIu64 " arch_irq_count=%" PRIu64
	       " arch_ipi_count=%" PRIu64 " arch_tlb_count=%" PRIu64
	       " arch_tlb_shootdown_targets=%" PRIu64
	       " arch_reschedule_deferred=%" PRIu64
	       " arch_call_function_deferred=%" PRIu64
	       " arch_nmi_count=%" PRIu64
	       " arch_mce_exception_count=%" PRIu64
	       " arch_mce_poll_count=%" PRIu64
	       " need_resched_entry=%u need_resched_exit=%u"
	       " softirq_pending_entry=%u softirq_pending_exit=%u"
	       " preempt_count_entry=%u preempt_count_exit=%u"
	       " arch_counters_valid=%u lifecycle_cpu_entry=%u"
	       " lifecycle_cpu_exit=%u migration_detected=%u"
	       " hist_total=%" PRIu64
	       " hist_p50_ns=%" PRIu64 " hist_p90_ns=%" PRIu64
	       " hist_p99_ns=%" PRIu64 " hist_p999_ns=%" PRIu64
	       " avg_lateness_ns=%" PRIu64 "\n",
	       index, cpu, state, result,
	       shared->mode, (uint64_t)shared->sequence,
	       shared->backend, shared->backend_flags,
	       shared->recovery_state, shared->recovery_error,
	       shared->recovery_attempts,
	       (uint64_t)shared->recovery_requested_ns,
	       (uint64_t)shared->recovery_completed_ns,
	       samples, max_lateness, min_lateness, last_lateness,
	       (uint64_t)shared->duration_ns, (uint64_t)shared->period_ns,
	       shared->region_count, (uint64_t)shared->region_set_epoch,
	       shared->workload, work_bytes, work_iterations,
	       (uint64_t)shared->lifecycle_entry_ns,
	       (uint64_t)shared->lifecycle_exit_ns,
	       (uint64_t)shared->user_active_start_ns,
	       (uint64_t)shared->user_active_end_ns,
	       user_active_ns,
	       (uint64_t)shared->user_escape_count,
	       (uint64_t)shared->irq_count,
	       shared->irq_quarantined, shared->irq_quarantine_blockers,
	       (uint64_t)shared->softirq_count,
	       (uint64_t)shared->timer_softirq_count,
	       (uint64_t)shared->hrtimer_softirq_count,
	       (uint64_t)shared->rcu_softirq_count,
	       (uint64_t)shared->sched_softirq_count,
	       (uint64_t)shared->workqueue_queued,
	       (uint64_t)shared->workqueue_executed,
	       (uint64_t)shared->context_switches,
	       (uint64_t)shared->need_resched_samples,
	       (uint64_t)shared->arch_irq_count,
	       (uint64_t)shared->arch_ipi_count,
	       (uint64_t)shared->arch_tlb_count,
	       (uint64_t)shared->arch_tlb_shootdown_targets,
	       (uint64_t)shared->arch_reschedule_deferred,
	       (uint64_t)shared->arch_call_function_deferred,
	       (uint64_t)shared->arch_nmi_count,
	       (uint64_t)shared->arch_mce_exception_count,
	       (uint64_t)shared->arch_mce_poll_count,
	       shared->need_resched_entry, shared->need_resched_exit,
	       shared->softirq_pending_entry, shared->softirq_pending_exit,
	       shared->preempt_count_entry, shared->preempt_count_exit,
	       shared->arch_counters_valid,
	       shared->lifecycle_cpu_entry, shared->lifecycle_cpu_exit,
	       shared->migration_detected,
	       hist_total,
	       telemetry_region ?
	       cpu_accel_hist_percentile(region, hist_total, 500) : 0,
	       telemetry_region ?
	       cpu_accel_hist_percentile(region, hist_total, 900) : 0,
	       telemetry_region ?
	       cpu_accel_hist_percentile(region, hist_total, 990) : 0,
	       telemetry_region ?
	       cpu_accel_hist_percentile(region, hist_total, 999) : 0,
	       avg_lateness_ns);

	if (!telemetry_region)
		return;
	for (unsigned int i = 0; i < CPU_ACCEL_WORKLOAD_LATENESS_BINS; i++) {
		uint64_t count = ((const uint64_t *)
			(region->payload + region->lateness_hist_offset))[i];

		if (!count)
			continue;
		printf("worker=%u lateness_hist_bin=%u"
		       " range_ns=[%" PRIu64 ",%" PRIu64 ")"
		       " count=%" PRIu64 "\n",
		       index, i,
		       (uint64_t)(i ? 1ULL << (i - 1) : 0),
		       (uint64_t)(1ULL << i),
		       count);
	}

	for (unsigned int i = 0; i <= CPU_ACCEL_WORKLOAD_LINEAR_BINS; i++) {
		uint64_t count = ((const uint64_t *)
			(region->payload + region->linear_hist_offset))[i];

		if (!count)
			continue;
		printf("worker=%u ", index);
		if (i < CPU_ACCEL_WORKLOAD_LINEAR_BINS)
			printf("linear_ns_hist_ns=%u count=%" PRIu64 "\n",
			       i, count);
		else
			printf("linear_ns_hist_ns>=%u count=%" PRIu64 "\n",
			       (unsigned int)CPU_ACCEL_WORKLOAD_LINEAR_BINS,
			       count);
	}
}

static void usage(FILE *stream, const char *program)
{
	fprintf(stream,
		"Usage:\n"
		"  %s run [--cpu N] [--duration-ms N] [--period-us N]\n"
		"      [--cpus CPU[,CPU...]] (multi-CPU user-oslat)\n"
		"      [--mock-device] (attach mock device to SMP domain)\n"
			"      [--mock-device-perf] (four-CPU user-oslat perf mode; no device ioctl while active)\n"
		"      [--mock-device-fail-unmap] (inject DMA unmap failure)\n"
		"      [--mock-device-fail-reset] (inject provider reset failure)\n"
		"      [--mock-device-dma-busy-delay-ms N] (test synthetic DMA quiesce ordering)\n"
		"      [--mock-device-quiesce-timeout-ms N] (test never-quiet timeout)\n"
		"      [--queue-capacity N] (power-of-two SPSC slots)\n"
		"      [--smp-fail-worker N] (expect one worker to fail)\n"
		"      [--smp-mmio-fault-worker N] (expect one out-of-range MMIO fault)\n"
		"      [--smp-admission-fail-worker N] (expect one worker admission to fail)\n"
		"      [--smp-join-delay-ms N] (test final-worker startup delay)\n"
		"      [--workload timestamp|memmove|user-region|user-cyclictest|\n"
		"                   user-hang|user-reclaim|user-death|user-oslat]\n"
		"      [--work-bytes N]\n"
		"      [--test-reclaim-file PATH]\n"
		"      [--escape-after-ms N] [--escape-retries N]\n"
		"      [--worker-cgroup PATH]\n"
		"      [--persistent] [--require-quiescent] [--quarantine-irqs]\n"
		"  %s exit\n"
		"  %s stop\n"
		"  %s status\n"
		"  %s reset\n",
		program, program, program, program, program);
}

static int cpu_accel_expect_ioctl_error(const char *message, int fd,
					unsigned long request, void *argument,
					int expected_errno)
{
	int result = ioctl(fd, request, argument);

	if (result == -1 && errno == expected_errno)
		return 0;
	if (result != -1)
		errno = EINVAL;
	perror(message);
	return -1;
}

static int set_mock_provider_fail_op(const char *operation)
{
	const char *path =
		"/sys/module/cpu_accel/parameters/mock_provider_fail_op";
	FILE *parameter = fopen(path, "w");
	int write_result;

	if (!parameter)
		return -1;
	write_result = fprintf(parameter, "%s\n", operation ? operation : "");
	if (write_result < 0 || fclose(parameter)) {
		if (!errno)
			errno = EIO;
		return -1;
	}
	return 0;
}

static int read_mock_provider_u64(const char *name, uint64_t *value)
{
	char path[PATH_MAX];
	unsigned long long read_value;
	FILE *parameter;
	int path_len;

	path_len = snprintf(path, sizeof(path),
			    "/sys/module/cpu_accel/parameters/%s", name);
	if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	parameter = fopen(path, "r");
	if (!parameter)
		return -1;
	if (fscanf(parameter, "%llu", &read_value) != 1) {
		if (!errno)
			errno = EIO;
		fclose(parameter);
		return -1;
	}
	*value = read_value;
	if (fclose(parameter)) {
		if (!errno)
			errno = EIO;
		return -1;
	}
	return 0;
}

static int write_mock_provider_u64(const char *name, uint64_t value)
{
	char path[PATH_MAX];
	int path_len;
	FILE *parameter;
	int write_result;

	path_len = snprintf(path, sizeof(path),
			    "/sys/module/cpu_accel/parameters/%s", name);
	if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	parameter = fopen(path, "w");

	if (!parameter)
		return -1;
	write_result = fprintf(parameter, "%llu\n",
			       (unsigned long long)value);
	if (write_result < 0 || fclose(parameter)) {
		if (!errno)
			errno = EIO;
		return -1;
	}
	return 0;
}

static int pin_control_cpu(void)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(0, &set);
	return sched_setaffinity(0, sizeof(set), &set);
}

static int pin_cpu(unsigned int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return sched_setaffinity(0, sizeof(set), &set);
}

static int wait_for_cpu(unsigned int cpu)
{
	for (unsigned int attempts = 0; attempts < 1000; attempts++) {
		if ((unsigned int)sched_getcpu() == cpu)
			return 0;
		if (sched_yield() < 0)
			return -1;
	}
	errno = EAGAIN;
	return -1;
}

static int move_self_to_cgroup(const char *cgroup)
{
	char procs_path[PATH_MAX];
	char pid[32];
	size_t written = 0;
	int fd, path_len, pid_len;

	if (!cgroup)
		return 0;

	path_len = snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs",
			    cgroup);
	if (path_len < 0 || path_len >= (int)sizeof(procs_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	pid_len = snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
	if (pid_len < 0 || pid_len >= (int)sizeof(pid)) {
		errno = EOVERFLOW;
		return -1;
	}

	fd = open(procs_path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	while (written < (size_t)pid_len) {
		ssize_t ret = write(fd, pid + written, pid_len - written);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0) {
			if (!ret)
				errno = EIO;
			close(fd);
			return -1;
		}
		written += ret;
	}
	return close(fd);
}

static int close_worker_fds(int keep_fd)
{
	if (keep_fd <= STDERR_FILENO)
		return syscall(SYS_close_range, 3U, UINT_MAX, 0U);
	if (keep_fd > STDERR_FILENO + 1 &&
	    syscall(SYS_close_range, 3U, (unsigned int)keep_fd - 1, 0U) < 0)
		return -1;
	return syscall(SYS_close_range, (unsigned int)keep_fd + 1, UINT_MAX, 0U);
}

static bool cpu_accel_user_workload_needs_region(uint32_t workload)
{
	return workload == CPU_ACCEL_WORKLOAD_USER_REGION ||
		workload == CPU_ACCEL_WORKLOAD_USER_CYCLICTEST ||
		workload == CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		workload == CPU_ACCEL_WORKLOAD_USER_PIPELINE;
}

static uint64_t cpu_accel_align_up_page(uint64_t value, uint64_t page_size)
{
	return (value + page_size - 1) & ~(page_size - 1);
}

static int cpu_accel_workload_region_size(uint32_t workload,
					  uint64_t work_bytes,
					  uint64_t page_size,
					  uint64_t max_region_bytes,
					  uint64_t *size_bytes)
{
	uint64_t payload_bytes;
	uint64_t raw_size;

	if (!page_size || (page_size & (page_size - 1)))
		return -EINVAL;
	if (workload == CPU_ACCEL_WORKLOAD_USER_REGION) {
		if (!work_bytes || work_bytes > CPU_ACCEL_MAX_WORK_BYTES)
			return -EINVAL;
		payload_bytes = work_bytes * 2;
	} else {
		payload_bytes = (uint64_t)CPU_ACCEL_WORKLOAD_MAX_SAMPLES *
			sizeof(struct cpu_accel_workload_sample) +
			CPU_ACCEL_WORKLOAD_LATENESS_BINS * sizeof(uint64_t) +
			(CPU_ACCEL_WORKLOAD_LINEAR_BINS + 1) *
			sizeof(uint64_t);
	}
	if (payload_bytes > UINT64_MAX - CPU_ACCEL_WORKLOAD_HEADER_BYTES)
		return -EINVAL;
	raw_size = CPU_ACCEL_WORKLOAD_HEADER_BYTES + payload_bytes;
	*size_bytes = cpu_accel_align_up_page(raw_size, page_size);
	if (*size_bytes > max_region_bytes)
		return -EINVAL;
	return 0;
}

static bool cpu_accel_spsc_capacity_valid(uint64_t capacity)
{
	return capacity && capacity <= CPU_ACCEL_SPSC_MAX_CAPACITY &&
		!(capacity & (capacity - 1));
}

static int cpu_accel_spsc_queue_region_size(uint64_t capacity,
					    uint64_t page_size,
					    uint64_t max_region_bytes,
					    uint64_t *size_bytes)
{
	uint64_t raw_size;

	if (!cpu_accel_spsc_capacity_valid(capacity))
		return -EINVAL;
	raw_size = CPU_ACCEL_SPSC_SLOTS_OFFSET +
		capacity * sizeof(struct cpu_accel_spsc_slot);
	*size_bytes = cpu_accel_align_up_page(raw_size, page_size);
	return *size_bytes > max_region_bytes ? -EINVAL : 0;
}

static void
cpu_accel_spsc_queue_init(struct cpu_accel_spsc_queue *queue,
			  uint64_t size_bytes, uint64_t epoch,
			  uint64_t token, uint32_t capacity,
			  uint32_t producer_worker,
			  uint32_t consumer_worker)
{
	memset(queue, 0, size_bytes);
	queue->magic = CPU_ACCEL_SPSC_MAGIC;
	queue->abi_version = CPU_ACCEL_SPSC_ABI_VERSION;
	queue->header_size = sizeof(*queue);
	queue->capacity = capacity;
	queue->slot_mask = capacity - 1;
	queue->producer_worker = producer_worker;
	queue->consumer_worker = consumer_worker;
	queue->region_size = size_bytes;
	queue->epoch = epoch;
	queue->mmap_token = token;
}

static bool cpu_accel_spsc_queue_valid(
	const struct cpu_accel_spsc_queue *queue,
	const struct cpu_accel_user_queue_spec *spec,
	uint32_t producer_worker, uint32_t consumer_worker)
{
	return spec->present && queue &&
		queue->magic == CPU_ACCEL_SPSC_MAGIC &&
		queue->abi_version == CPU_ACCEL_SPSC_ABI_VERSION &&
		queue->header_size == sizeof(*queue) &&
		queue->capacity == spec->capacity &&
		queue->slot_mask == spec->capacity - 1 &&
		queue->producer_worker == producer_worker &&
		queue->consumer_worker == consumer_worker &&
		queue->region_size == spec->size &&
		queue->epoch == spec->epoch &&
		queue->mmap_token == spec->token;
}

static struct cpu_accel_spsc_queue *cpu_accel_user_queue_map(
	struct cpu_accel_handle *handle,
	const struct cpu_accel_user_queue_spec *spec,
	uint32_t producer_worker, uint32_t consumer_worker)
{
	struct cpu_accel_region_create create = {
		.size_bytes = spec->size,
		.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
		.region_type = CPU_ACCEL_REGION_TYPE_SPSC_QUEUE,
		.mmap_token = spec->token,
	};
	struct cpu_accel_spsc_queue *queue;

	queue = cpu_accel_region_mmap(handle, &create, false);
	if (queue == MAP_FAILED)
		return NULL;
	if (!cpu_accel_spsc_queue_valid(queue, spec, producer_worker,
					 consumer_worker)) {
		errno = EINVAL;
		munmap(queue, spec->size);
		return NULL;
	}
	return queue;
}

static void
cpu_accel_workload_region_init(struct cpu_accel_workload_region *region,
			       uint64_t size_bytes, uint64_t epoch,
			       uint64_t token, uint32_t workload,
			       uint64_t work_bytes)
{
	memset(region, 0, size_bytes);
	region->magic = CPU_ACCEL_WORKLOAD_MAGIC;
	region->abi_version = CPU_ACCEL_WORKLOAD_ABI_VERSION;
	region->header_size = CPU_ACCEL_WORKLOAD_HEADER_BYTES;
	region->region_role = workload == CPU_ACCEL_WORKLOAD_USER_REGION ?
		CPU_ACCEL_WORKLOAD_ROLE_BUFFER :
		CPU_ACCEL_WORKLOAD_ROLE_TELEMETRY;
	region->region_size = size_bytes;
	region->region_epoch = epoch;
	region->mmap_token = token;
	region->work_bytes = work_bytes;
	if (workload == CPU_ACCEL_WORKLOAD_USER_REGION) {
		uint64_t entries = work_bytes <
			CPU_ACCEL_WORKLOAD_RING_MAX_ENTRIES ? work_bytes :
			CPU_ACCEL_WORKLOAD_RING_MAX_ENTRIES;

		region->payload_offset = 0;
		region->ring_entries = entries;
		region->ring_block_bytes = (work_bytes + entries - 1) / entries;
		for (uint64_t index = 0; index < work_bytes; index++)
			region->payload[index] = (uint8_t)index;
	} else {
		region->samples_offset = 0;
		region->lateness_hist_offset =
			(uint64_t)CPU_ACCEL_WORKLOAD_MAX_SAMPLES *
			sizeof(struct cpu_accel_workload_sample);
		region->linear_hist_offset =
			region->lateness_hist_offset +
			CPU_ACCEL_WORKLOAD_LATENESS_BINS * sizeof(uint64_t);
		region->payload_offset =
			region->linear_hist_offset +
			(CPU_ACCEL_WORKLOAD_LINEAR_BINS + 1) *
			sizeof(uint64_t);
	}
}

static int run_user_worker_image(struct cpu_accel_handle *handle,
				 struct cpu_accel_config *config,
				 const char *reclaim_file,
				 uint64_t region_token, uint64_t region_size,
				 uint64_t region_epoch,
				 uint64_t worker_token,
				 uint64_t mmio_token,
				 bool mmio_fault,
					bool admission_failure,
				 const struct cpu_accel_user_pipeline_spec *pipeline)
{
	struct cpu_accel_user_context *context;
	struct cpu_accel_region_create region_create = {};
	struct cpu_accel_workload_region *owner_region = MAP_FAILED;
	void *mmio_mapping = MAP_FAILED;
	struct cpu_accel_spsc_queue *input_queue = NULL;
	struct cpu_accel_spsc_queue *output_queue = NULL;
	uintptr_t entry_ip;
	uintptr_t image_end;
	uintptr_t image_start;
	uintptr_t stack_start;
	uintptr_t stack_end;
	unsigned long rseq_start;
	unsigned long rseq_end;
	size_t reclaim_bytes = 0;
	size_t unmap_offset;
	void *stack;
	void *reclaim_mapping = MAP_FAILED;
	struct cpu_accel_shared *worker_shared = NULL;
	long page_size;
	int reclaim_fd = -1;
	int user_hang = config->workload == CPU_ACCEL_WORKLOAD_USER_HANG;
	int user_reclaim = config->workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM;
	int user_death = config->workload == CPU_ACCEL_WORKLOAD_USER_DEATH;
	int user_oslat = config->workload == CPU_ACCEL_WORKLOAD_USER_OSLAT;
	int user_pipeline = config->workload ==
		CPU_ACCEL_WORKLOAD_USER_PIPELINE;
	int user_region = config->workload == CPU_ACCEL_WORKLOAD_USER_REGION;
	int ret = 1;

	if (prctl(PR_SET_DUMPABLE, 0) < 0) {
		perror("disable protected worker core dumps");
		return 1;
	}
	if (worker_token) {
		worker_shared = (struct cpu_accel_shared *)
			cpu_accel_worker_mmap(handle, worker_token);
		if (!worker_shared) {
			perror("map worker telemetry");
			return 1;
		}
	}

	if (region_token) {
		region_create.size_bytes = region_size;
		region_create.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL;
		region_create.mmap_token = region_token;
		owner_region = cpu_accel_region_mmap(handle, &region_create,
						     false);
		if (owner_region == MAP_FAILED) {
			perror("map owner workload region");
			goto out;
		}

		if (!cpu_accel_workload_header_valid(owner_region, region_size,
						     region_epoch,
						     region_token)) {
			fprintf(stderr, "invalid inherited workload region\n");
			goto out;
		}
		if (config->workload == CPU_ACCEL_WORKLOAD_USER_REGION) {
			config->work_bytes = owner_region->work_bytes;
			if (!config->work_bytes ||
			    config->work_bytes > CPU_ACCEL_MAX_WORK_BYTES) {
				fprintf(stderr,
					"invalid inherited workload size\n");
				goto out;
			}
		}
	} else if (cpu_accel_user_workload_needs_region(config->workload)) {
		fprintf(stderr, "missing workload region mapping\n");
		goto out;
	}
	if (user_pipeline && !pipeline) {
		fprintf(stderr, "missing pipeline queue mapping\n");
		goto out;
	}
	if (!user_pipeline && pipeline) {
		fprintf(stderr, "queue mappings require user-pipeline\n");
		goto out;
	}
	if (mmio_token && !user_oslat) {
		fprintf(stderr, "MMIO mapping requires user-oslat\n");
		goto out;
	}
	if (pipeline && pipeline->input.present) {
		input_queue = cpu_accel_user_queue_map(
			handle, &pipeline->input, pipeline->worker_index - 1,
			pipeline->worker_index);
		if (!input_queue) {
			if (!errno)
				errno = EINVAL;
			perror("map input SPSC queue");
			goto out;
		}
	}
	if (pipeline && pipeline->output.present) {
		output_queue = cpu_accel_user_queue_map(
			handle, &pipeline->output, pipeline->worker_index,
			pipeline->worker_index + 1);
		if (!output_queue) {
			if (!errno)
				errno = EINVAL;
			perror("map output SPSC queue");
			goto out;
		}
	}
	if (input_queue &&
	    !cpu_accel_spsc_wait_owners(
		    input_queue, false,
		    worker_shared ? worker_shared :
		    (const struct cpu_accel_shared *)handle->shared))
		goto out;
	if (output_queue &&
	    !cpu_accel_spsc_wait_owners(
		    output_queue, true,
		    worker_shared ? worker_shared :
		    (const struct cpu_accel_shared *)handle->shared))
		goto out;

	page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0 || (size_t)page_size > SIZE_MAX / 16 ||
	    (size_t)page_size > SIZE_MAX / CPU_ACCEL_USER_PTE_TABLE_PAGES) {
		fprintf(stderr, "invalid page size\n");
		goto out;
	}
	if (mmio_token) {
		mmio_mapping = mmap(NULL, (size_t)page_size,
				    PROT_READ | PROT_WRITE, MAP_SHARED,
				    handle->fd, mmio_token);
		if (mmio_mapping == MAP_FAILED) {
			perror("map mock device MMIO region");
			goto out;
		}
		errno = 0;
		if (mprotect(mmio_mapping, (size_t)page_size,
			     PROT_READ | PROT_WRITE | PROT_EXEC) == 0 ||
		    errno != EACCES) {
			fprintf(stderr,
				"mock device MMIO region permits execution\n");
			goto out;
		}
	}
	image_start = (uintptr_t)__start_cpu_accel_user_image;
	image_end = (uintptr_t)__stop_cpu_accel_user_image;
	if (image_end <= image_start ||
	    image_end > UINTPTR_MAX - ((uintptr_t)page_size - 1) ||
	    (image_start & ((uintptr_t)page_size - 1))) {
		fprintf(stderr, "invalid accelerator image section bounds\n");
		goto out;
	}
	image_end = (image_end + (uintptr_t)page_size - 1) &
		~((uintptr_t)page_size - 1);
	if (user_reclaim) {
		struct stat st;
		int private_pte_tables;

		if (!reclaim_file || !strcmp(reclaim_file, "-")) {
			fprintf(stderr, "user-reclaim requires a test file\n");
			goto out;
		}
		reclaim_fd = open(reclaim_file, O_RDONLY | O_CLOEXEC);
		if (reclaim_fd < 0) {
			perror("open test reclaim file");
			goto out;
		}
		if (fstat(reclaim_fd, &st) < 0) {
			perror("stat test reclaim file");
			goto out;
		}
		if (!S_ISREG(st.st_mode) || st.st_size < page_size ||
		    st.st_size > (off_t)CPU_ACCEL_MAX_USER_RECLAIM_BYTES ||
		    st.st_size % page_size) {
			fprintf(stderr,
				"reclaim file must be page-aligned and 1 page to 64 MiB\n");
			goto out;
		}
		reclaim_bytes = st.st_size;
		private_pte_tables = reclaim_bytes >
			(size_t)page_size * CPU_ACCEL_USER_PTE_TABLE_PAGES;
		reclaim_mapping = mmap(NULL, reclaim_bytes,
				       private_pte_tables ?
				       PROT_READ | PROT_WRITE : PROT_READ,
				       private_pte_tables ? MAP_PRIVATE : MAP_SHARED,
				       reclaim_fd, 0);
		if (reclaim_mapping == MAP_FAILED) {
			perror("mmap test reclaim page");
			goto out;
		}
		if (private_pte_tables &&
		    (madvise(reclaim_mapping, reclaim_bytes, MADV_NOHUGEPAGE) ||
		     madvise(reclaim_mapping, reclaim_bytes, MADV_RANDOM))) {
			perror("madvise test reclaim mapping");
			goto out;
		}
		close(reclaim_fd);
		reclaim_fd = -1;
		/* Populate file-backed PTEs before the active epoch. */
		if (cpu_accel_populate_file_mapping(reclaim_mapping, reclaim_bytes,
						    page_size,
						    private_pte_tables)) {
			perror("populate test reclaim mapping");
			goto out;
		}
	} else if (reclaim_file && strcmp(reclaim_file, "-")) {
		fprintf(stderr, "test reclaim file requires user-reclaim workload\n");
		goto out;
	}
	stack = mmap(NULL, (size_t)page_size * 16,
		     PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	if (stack == MAP_FAILED) {
		perror("mmap user accelerator stack");
		goto out;
	}

	context = stack;
	context->region = owner_region == MAP_FAILED ? NULL : owner_region;
	context->mmio_mapping = mmio_mapping == MAP_FAILED ? NULL :
		mmio_mapping;
	context->mmio_size = context->mmio_mapping ?
		(uint64_t)page_size : 0;
	context->mmio_fault = mmio_fault;
	context->input_queue = input_queue;
	context->output_queue = output_queue;
	context->shared = worker_shared ? worker_shared :
		(struct cpu_accel_shared *)(uintptr_t)handle->shared;
	context->reclaim_page = user_reclaim ?
		(uintptr_t)reclaim_mapping : 0;
	context->reclaim_bytes = reclaim_bytes;
	context->fd = handle->fd;
	context->cycles_per_ns = cpu_accel_calibrate_cycles_per_ns();
	if (pipeline) {
		context->worker_index = pipeline->worker_index;
		context->worker_count = pipeline->worker_count;
	}
	if (user_hang)
		entry_ip = (uintptr_t)cpu_accel_user_hang;
	else if (user_death)
		entry_ip = (uintptr_t)cpu_accel_user_death;
	else if (user_oslat)
		entry_ip = (uintptr_t)cpu_accel_user_oslat;
	else if (user_pipeline)
		entry_ip = (uintptr_t)cpu_accel_user_pipeline;
	else if (user_region)
		entry_ip = (uintptr_t)cpu_accel_user_region_workload;
	else
		entry_ip = (uintptr_t)cpu_accel_user_cyclictest;
	config->flags |= CPU_ACCEL_FLAG_PERSISTENT;
	config->user_entry_ip = entry_ip;
	config->user_escape_ip = (uintptr_t)cpu_accel_user_escape_image;
	config->user_stack_top = (uintptr_t)stack + (size_t)page_size * 16;
	config->user_stack_bytes = (size_t)page_size * 16;
	config->user_reclaim_page = user_reclaim ?
		(uintptr_t)reclaim_mapping : 0;
	context->stack_top = config->user_stack_top;
	if (entry_ip < image_start || entry_ip >= image_end ||
	    (uintptr_t)cpu_accel_user_escape_image < image_start ||
	    (uintptr_t)cpu_accel_user_escape_image >= image_end) {
		fprintf(stderr, "invalid accelerator image section bounds\n");
		goto out_stack;
	}
	config->user_image_start = image_start;
	config->user_image_bytes = image_end - image_start;
	config->user_arg = (uintptr_t)context;
	stack_start = (uintptr_t)stack;
	stack_end = (uintptr_t)stack + (size_t)page_size * 16;
	ret = cpu_accel_get_rseq_keep_range((unsigned long)page_size,
					    &rseq_start, &rseq_end);
	if (ret) {
		errno = -ret;
		perror("locate registered rseq area");
		goto out_stack;
	}
	unmap_offset = (sizeof(*context) +
			_Alignof(struct cpu_accel_user_unmap_range) - 1) &
		~((size_t)_Alignof(struct cpu_accel_user_unmap_range) - 1);
	context->unmap_ranges = (void *)((uintptr_t)stack + unmap_offset);
	context->nr_unmap_ranges = 0;
	ret = cpu_accel_collect_unmap_ranges(handle, context, image_start,
					     image_end, stack_start, stack_end,
					     rseq_start, rseq_end,
					     (unsigned long)page_size);
	if (ret) {
		errno = -ret;
		perror("collect mappings to seal user worker");
		goto out_stack;
	}

	if (worker_token) {
		context->domain_join = (struct cpu_accel_domain_worker_join){
			.cpu = config->cpu,
			.user_entry_ip = config->user_entry_ip,
			.user_stack_top = config->user_stack_top,
			.user_stack_bytes = admission_failure ? 0 :
				config->user_stack_bytes,
			.user_image_start = config->user_image_start,
			.user_image_bytes = config->user_image_bytes,
			.user_arg = config->user_arg,
			.user_escape_ip = config->user_escape_ip,
			.user_reclaim_page = config->user_reclaim_page,
		};
		context->use_domain_join = true;
	} else if (cpu_accel_configure(handle, config) < 0) {
		perror("configure user accelerator");
		goto out_stack;
	}
	/* The image trampoline unmaps these VMAs, starts the workload, then exits. */
	cpu_accel_user_launch(context);

out_stack:
	munmap(stack, (size_t)page_size * 16);
out:
	if (reclaim_fd >= 0)
		close(reclaim_fd);
	if (reclaim_mapping != MAP_FAILED)
		munmap(reclaim_mapping, reclaim_bytes);
	if (owner_region != MAP_FAILED)
		munmap(owner_region, region_size);
	if (mmio_mapping != MAP_FAILED)
		munmap(mmio_mapping, page_size);
	if (input_queue)
		munmap(input_queue, input_queue->region_size);
	if (output_queue)
		munmap(output_queue, output_queue->region_size);
	cpu_accel_close(handle);
	return ret;
}

static int run_user_worker(int argc, char **argv)
{
	enum { USER_WORKER_ARG_COUNT = 9 };
	struct cpu_accel_config config = {};
	struct cpu_accel_handle handle;
	uint64_t values[USER_WORKER_ARG_COUNT];
	const char *reclaim_file = argv[USER_WORKER_ARG_COUNT + 2];
	int fd;

	if (argc != USER_WORKER_ARG_COUNT + 3) {
		fprintf(stderr, "invalid internal user-worker arguments\n");
		return 2;
	}
	for (int i = 0; i < USER_WORKER_ARG_COUNT; i++) {
		if (parse_u64(argv[i + 2], &values[i])) {
			fprintf(stderr, "invalid internal user-worker argument\n");
			return 2;
		}
	}
	if (values[0] > INT_MAX || values[1] > UINT_MAX ||
	    values[2] > CPU_ACCEL_WORKLOAD_USER_OSLAT ||
	    values[3] > UINT_MAX ||
	    (values[6] && values[7] > SIZE_MAX) ||
	    (values[2] != CPU_ACCEL_WORKLOAD_USER_CYCLICTEST &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_REGION &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_HANG &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_RECLAIM &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_DEATH &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_OSLAT)) {
		fprintf(stderr, "out-of-range internal user-worker argument\n");
		return 2;
	}
	if ((!!values[6] || !!values[7] || !!values[8]) !=
	    cpu_accel_user_workload_needs_region(values[2])) {
		fprintf(stderr, "invalid internal user-worker region\n");
		return 2;
	}
	if ((values[2] == CPU_ACCEL_WORKLOAD_USER_RECLAIM &&
	     (!*reclaim_file || !strcmp(reclaim_file, "-"))) ||
	    (values[2] != CPU_ACCEL_WORKLOAD_USER_RECLAIM &&
	     strcmp(reclaim_file, "-"))) {
		fprintf(stderr, "invalid internal user-worker reclaim file\n");
		return 2;
	}

	fd = values[0];
	config.cpu = values[1];
	config.workload = values[2];
	config.flags = values[3];
	config.duration_ns = values[4];
	config.period_ns = values[5];
	if (pin_cpu(config.cpu) < 0) {
		perror("pin user accelerator");
		close(fd);
		return 1;
	}
	if (cpu_accel_attach_fd(&handle, fd) < 0) {
		perror("map inherited accelerator device");
		close(fd);
		return 1;
	}
	return run_user_worker_image(&handle, &config, reclaim_file,
				     values[6], values[7], values[8], 0,
				     0, false, false, NULL);
}

static int run_smp_user_worker(int argc, char **argv)
{
	enum { SMP_WORKER_VALUE_COUNT = 26 };
	struct cpu_accel_config config = {};
	struct cpu_accel_handle handle;
	struct cpu_accel_user_pipeline_spec pipeline = {};
	uint64_t values[SMP_WORKER_VALUE_COUNT];
	const char *reclaim_file = argv[SMP_WORKER_VALUE_COUNT + 2];
	int fd;

	if (argc != SMP_WORKER_VALUE_COUNT + 3) {
		fprintf(stderr, "invalid internal SMP user-worker arguments\n");
		return 2;
	}
	for (unsigned int index = 0; index < SMP_WORKER_VALUE_COUNT; index++) {
		if (parse_u64(argv[index + 2], &values[index])) {
			fprintf(stderr, "invalid internal SMP user-worker argument\n");
			return 2;
		}
	}
	if (values[0] > INT_MAX || values[1] > UINT_MAX ||
	    (values[2] != CPU_ACCEL_WORKLOAD_USER_OSLAT &&
	     values[2] != CPU_ACCEL_WORKLOAD_USER_PIPELINE) ||
	    values[3] > UINT_MAX ||
	    (values[8] && values[9] > SIZE_MAX) || !values[6] ||
	    (values[7] && (!values[8] || !values[9])) ||
	    (!values[7] && (values[8] || values[9])) ||
		    values[10] >= values[11] || values[11] < 2 ||
		    values[11] > CPU_ACCEL_MAX_WORKERS || values[12] > 1 ||
		    values[17] > 1 ||
		    (values[14] > SIZE_MAX || values[19] > SIZE_MAX) ||
		    values[22] > CPU_ACCEL_MAX_DURATION_NS / 1000000ULL ||
		    values[24] > 1 ||
		    values[25] > 1 ||
	    strcmp(reclaim_file, "-")) {
		fprintf(stderr, "out-of-range internal SMP user-worker argument\n");
		return 2;
	}
	if (values[2] == CPU_ACCEL_WORKLOAD_USER_OSLAT &&
	    (values[12] || values[13] || values[14] || values[15] ||
	     values[16] || values[17] || values[18] || values[19] ||
	     values[20] || values[21])) {
		fprintf(stderr, "user-oslat does not accept queue mappings\n");
		return 2;
	}
	if (values[2] == CPU_ACCEL_WORKLOAD_USER_PIPELINE) {
		bool input_present = values[10] > 0;
		bool output_present = values[10] + 1 < values[11];

		if (input_present != !!values[12] ||
		    output_present != !!values[17] ||
		    (input_present &&
		     (!values[13] || !values[14] || !values[15] ||
		      !cpu_accel_spsc_capacity_valid(values[16]))) ||
		    (output_present &&
		     (!values[18] || !values[19] || !values[20] ||
		      !cpu_accel_spsc_capacity_valid(values[21])))) {
			fprintf(stderr, "invalid internal pipeline queue mapping\n");
			return 2;
		}
		pipeline.worker_index = values[10];
		pipeline.worker_count = values[11];
		pipeline.input = (struct cpu_accel_user_queue_spec){
			.token = values[13],
			.size = values[14],
			.epoch = values[15],
			.capacity = values[16],
			.present = input_present,
		};
		pipeline.output = (struct cpu_accel_user_queue_spec){
			.token = values[18],
			.size = values[19],
			.epoch = values[20],
			.capacity = values[21],
			.present = output_present,
		};
	}
	if ((values[23] || values[24] || values[25]) &&
	    values[2] != CPU_ACCEL_WORKLOAD_USER_OSLAT) {
		fprintf(stderr, "MMIO access requires user-oslat\n");
		return 2;
	}
	if ((values[24] || values[25]) && !values[23]) {
		fprintf(stderr, "MMIO fault or admission failure requires an MMIO mapping\n");
		return 2;
	}

	fd = values[0];
	config.cpu = values[1];
	config.workload = values[2];
	config.flags = values[3];
	config.duration_ns = values[4];
	config.period_ns = values[5];
	if (pin_cpu(config.cpu) < 0) {
		perror("pin SMP user accelerator");
		close(fd);
		return 1;
	}
	if (wait_for_cpu(config.cpu) < 0) {
		perror("wait for SMP user accelerator CPU");
		close(fd);
		return 1;
	}
	if (values[22]) {
		struct timespec delay = {
			.tv_sec = values[22] / 1000,
			.tv_nsec = (values[22] % 1000) * 1000000,
		};

		while (nanosleep(&delay, &delay) && errno == EINTR)
			;
	}
	if (cpu_accel_attach_worker_fd(&handle, fd) < 0) {
		perror("map inherited SMP accelerator device");
		close(fd);
		return 1;
	}
	return run_user_worker_image(&handle, &config, reclaim_file,
				     values[7], values[8], values[9], values[6],
				     values[23],
				     values[24] != 0,
				     values[25] != 0,
				     values[2] == CPU_ACCEL_WORKLOAD_USER_PIPELINE ?
				     &pipeline : NULL);
}

static bool user_escape_completed(
		const volatile struct cpu_accel_shared *shared)
{
	return __atomic_load_n(&shared->state, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_STATE_ESCAPED &&
	       __atomic_load_n(&shared->recovery_state, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_RECOVERY_SUCCEEDED &&
	       __atomic_load_n(&shared->user_escape_count, __ATOMIC_ACQUIRE) == 1;
}

static bool user_reclaim_owner_stop_completed(
		const volatile struct cpu_accel_shared *shared)
{
	return __atomic_load_n(&shared->state, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_STATE_COMPLETE &&
	       __atomic_load_n(&shared->mode, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_MODE_LINUX &&
	       __atomic_load_n(&shared->backend, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_BACKEND_X86_RING3 &&
	       __atomic_load_n(&shared->recovery_state, __ATOMIC_ACQUIRE) ==
		CPU_ACCEL_RECOVERY_FAILED &&
	       __atomic_load_n(&shared->recovery_error, __ATOMIC_ACQUIRE) ==
		-EALREADY &&
	       __atomic_load_n(&shared->user_escape_count, __ATOMIC_ACQUIRE) == 0;
}

static int maybe_write_active_marker(
		const volatile struct cpu_accel_shared *shared,
		bool *marker_written);

static int wait_for_user_worker(pid_t child, int *status,
				const volatile struct cpu_accel_shared *shared,
				uint64_t timeout_ms)
{
	/* Test harnesses may wait for the ring-3 owner before injecting activity. */
	const char *active_marker = getenv("CPU_ACCEL_ACTIVE_MARKER");
	const struct timespec poll_delay = {
		.tv_sec = 0,
		.tv_nsec = 1000000,
	};
	bool marker_written = false;
	uint64_t waited_ms = 0;

	if ((!active_marker || !*active_marker) && !timeout_ms)
		return waitpid(child, status, 0) < 0 ? -1 : 0;

	for (;;) {
		pid_t waited;

		if (maybe_write_active_marker(shared, &marker_written) < 0)
			return -1;

		waited = waitpid(child, status, WNOHANG);
		if (waited == child)
			return 0;
		if (waited < 0)
			return -1;
		if (timeout_ms && waited_ms >= timeout_ms)
			return 1;
		nanosleep(&poll_delay, NULL);
		if (timeout_ms)
			waited_ms++;
	}
}

/* Publish CPU_ACCEL_ACTIVE_MARKER once the owner is verifiably active so test
 * harnesses can inject activity (e.g. RCU callbacks) without a fixed delay.
 * Returns 0 when no write was needed or it succeeded, -1 on write error.
 */
static int maybe_write_active_marker(
		const volatile struct cpu_accel_shared *shared,
		bool *marker_written)
{
	const char *active_marker = getenv("CPU_ACCEL_ACTIVE_MARKER");
	static const char ready[] = "active\n";
	int fd;

	if (*marker_written || !active_marker || !*active_marker)
		return 0;
	if (__atomic_load_n(&shared->state, __ATOMIC_ACQUIRE) !=
	    CPU_ACCEL_STATE_RUNNING ||
	    __atomic_load_n(&shared->mode, __ATOMIC_ACQUIRE) !=
	    CPU_ACCEL_MODE_ACCELERATOR ||
	    !__atomic_load_n(&shared->user_active_start_ns, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&shared->user_active_end_ns, __ATOMIC_ACQUIRE))
		return 0;
	fd = open(active_marker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		perror("create active marker");
		return -1;
	}
	if (write(fd, ready, sizeof(ready) - 1) != sizeof(ready) - 1) {
		perror("write active marker");
		close(fd);
		return -1;
	}
	close(fd);
	*marker_written = true;
	return 0;
}

/* A2: the manager owns the wall-clock duration. Wait for the owner to reach
 * RUNNING, sleep the requested duration against CLOCK_MONOTONIC (this process
 * is pinned to a ticked CPU, so the absolute sleep is accurate), then send an
 * orderly STOP. Sets *status to the owner's wait status on return. */
static int cpu_accel_run_until_stop(struct cpu_accel_handle *handle,
					  pid_t child, int *status,
					  uint64_t duration_ns)
{
	const struct timespec poll = { 0, 1000000 };
	struct timespec now;
	struct timespec abs;
	bool marker_written = false;
	bool need_marker = getenv("CPU_ACCEL_ACTIVE_MARKER") != NULL;

	for (;;) {
		pid_t waited = waitpid(child, status, WNOHANG);

		if (waited == child)
			return 0;	/* owner already exited (early) */
		if (waited < 0)
			return -1;
		if (maybe_write_active_marker(handle->shared, &marker_written) < 0)
			return -1;
		if (__atomic_load_n(&handle->shared->state, __ATOMIC_ACQUIRE) ==
		    CPU_ACCEL_STATE_RUNNING &&
		    (!need_marker || marker_written))
			break;
		nanosleep(&poll, NULL);
	}

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		return -1;
	abs.tv_sec = now.tv_sec + (time_t)(duration_ns / 1000000000ULL);
	abs.tv_nsec = (long)(now.tv_nsec + (long)(duration_ns % 1000000000ULL));
	if (abs.tv_nsec >= 1000000000L) {
		abs.tv_sec++;
		abs.tv_nsec -= 1000000000L;
	}
	if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &abs, NULL) < 0 &&
	    errno != EINTR)
		return -1;

	if (cpu_accel_stop(handle) < 0) {
		if (errno != EALREADY)
			return -1;
		if (waitpid(child, status, WNOHANG) != child)
			return -1;
		return 0;
	}

	if (waitpid(child, status, 0) < 0)
		return -1;
	return 0;
}

struct cpu_accel_region_consumer {
	struct cpu_accel_workload_region *region;
	uint64_t work_bytes;
	int status;
	int stop;
};

static void *cpu_accel_consume_user_region(void *argument)
{
	struct cpu_accel_region_consumer *consumer = argument;
	struct cpu_accel_workload_region *region = consumer->region;
	const struct timespec poll = { 0, 100000 };
	uint64_t entries;
	uint64_t block_bytes;

	entries = __atomic_load_n(&region->ring_entries, __ATOMIC_RELAXED);
	block_bytes = __atomic_load_n(&region->ring_block_bytes,
				      __ATOMIC_RELAXED);
	if (!consumer->work_bytes || !entries || !block_bytes ||
	    entries > CPU_ACCEL_WORKLOAD_RING_MAX_ENTRIES ||
	    block_bytes !=
		    (consumer->work_bytes + entries - 1) / entries) {
		__atomic_store_n(&region->manager_ready, 2, __ATOMIC_RELEASE);
		consumer->status = 1;
		return NULL;
	}
	__atomic_store_n(&region->manager_ready, 1, __ATOMIC_RELEASE);

	for (uint64_t entry = 0; entry < entries; entry++) {
		uint64_t base = entry * block_bytes;
		uint64_t count = block_bytes;
		uint64_t sequence;

		if (count > consumer->work_bytes - base)
			count = consumer->work_bytes - base;
		sequence = __atomic_load_n(&region->command_sequence,
					   __ATOMIC_RELAXED);
		if (sequence != entry) {
			__atomic_store_n(&region->command_overflow, 1,
					 __ATOMIC_RELAXED);
			consumer->status = 1;
			return NULL;
		}
		for (uint64_t index = 0; index < count; index++)
			region->payload[base + index] = (uint8_t)(base + index);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		__atomic_store_n(&region->command_sequence, entry + 1,
				 __ATOMIC_RELEASE);

		for (;;) {
			sequence = __atomic_load_n(&region->result_sequence,
						   __ATOMIC_ACQUIRE);
			if (sequence > entry)
				break;
			if (consumer->stop ||
			    __atomic_load_n(&region->completion_sequence,
					    __ATOMIC_ACQUIRE)) {
				consumer->status = 1;
				return NULL;
			}
			nanosleep(&poll, NULL);
		}
		if (sequence != entry + 1) {
			__atomic_store_n(&region->result_overflow, 1,
					 __ATOMIC_RELAXED);
			consumer->status = 1;
			return NULL;
		}
		for (uint64_t index = 0; index < count; index++) {
			uint8_t expected = (uint8_t)(base + index) ^ 0x5a;

			if (region->payload[region->payload_offset +
					    consumer->work_bytes + base +
					    index] !=
			    expected) {
				consumer->status = 1;
				return NULL;
			}
		}
		__atomic_store_n(&region->result_consumed, entry + 1,
				 __ATOMIC_RELEASE);
	}
	consumer->status = 0;
	return NULL;
}

static int run_user_workload(const struct cpu_accel_config *requested,
			     uint64_t escape_after_ms,
			     uint64_t escape_attempts,
			     const char *reclaim_file,
			     const char *worker_cgroup)
{
	struct cpu_accel_config config = *requested;
	struct cpu_accel_handle handle;
	struct cpu_accel_capabilities capabilities = {};
	struct cpu_accel_region_create region_create = {};
	struct cpu_accel_workload_region *workload_region = MAP_FAILED;
	uint64_t region_epoch = 0;
	char fd_arg[24], cpu_arg[24], workload_arg[24];
	char flags_arg[24], duration_arg[24], period_arg[24];
	char region_token_arg[24], region_size_arg[24], region_epoch_arg[24];
	const char *reclaim_file_arg = reclaim_file ? reclaim_file : "-";
	char *const worker_argv[] = {
		"/proc/self/exe", "--cpu-accel-user-worker", fd_arg,
		cpu_arg, workload_arg, flags_arg, duration_arg, period_arg,
		region_token_arg, region_size_arg, region_epoch_arg,
		(char *)reclaim_file_arg, NULL,
	};
	char *const worker_env[] = { NULL };
	pid_t child;
	pthread_t consumer_thread;
	struct cpu_accel_region_consumer consumer = {};
	int status;
	int user_hang = requested->workload == CPU_ACCEL_WORKLOAD_USER_HANG;
	int user_reclaim = requested->workload ==
		CPU_ACCEL_WORKLOAD_USER_RECLAIM;
	bool needs_region =
		cpu_accel_user_workload_needs_region(requested->workload);
	bool region_created = false;
	bool region_mapped = false;
	bool consumer_started = false;
	bool reclaim_owner_stopped;
	uint64_t completion_sequence = 0;
	int escape_ret = 0;
	int ret;

	if (cpu_accel_open(&handle) < 0) {
		perror("open /dev/cpu_accel");
		return 1;
	}
	if (cpu_accel_get_capabilities(&handle, &capabilities) < 0) {
		perror("get workload region capabilities");
		cpu_accel_close(&handle);
		return 1;
	}

	if (user_hang && !escape_after_ms) {
		fprintf(stderr, "user-hang requires --escape-after-ms\n");
		cpu_accel_close(&handle);
		return 2;
	}
	/* Keep timeout and escape control runnable while the target is owned. */
	if (pin_control_cpu() < 0) {
		perror("pin user control process to CPU 0");
		cpu_accel_close(&handle);
		return 1;
	}

	/* The device opener is the companion, not a valid accelerator worker. */
	errno = 0;
	ret = cpu_accel_configure(&handle, &config);
	if (ret != -1 || errno != EXDEV) {
		int configure_errno = errno;

		fprintf(stderr,
			"same-mm user admission returned %d/errno %d, expected EXDEV\n",
			ret, configure_errno);
		cpu_accel_close(&handle);
		return 1;
	}
	config = *requested;
	/* A2: no CPU_ACCEL_FLAG_PERSISTENT -- no kernel watchdog. The cyclictest
	 * image is open-ended (run-forever); the manager owns the wall-clock
	 * duration and sends the orderly STOP. */
	if (needs_region) {
		struct cpu_accel_region_ref region_ref = {};
		uint64_t region_size;
		long page_size = sysconf(_SC_PAGESIZE);

		if (cpu_accel_workload_region_size(config.workload,
						   config.work_bytes,
						   page_size,
						   capabilities.max_region_bytes,
						   &region_size)) {
			errno = EINVAL;
			perror("size workload region");
			cpu_accel_close(&handle);
			return 1;
		}
		region_create.size_bytes = region_size;
		region_create.permissions =
			CPU_ACCEL_REGION_PERM_BIDIRECTIONAL;
		region_create.numa_node = -1;
		if (cpu_accel_region_create(&handle, &region_create) < 0) {
			perror("create workload region");
			cpu_accel_close(&handle);
			return 1;
		}
		region_created = true;
		workload_region = cpu_accel_region_mmap(&handle,
							&region_create, true);
		if (workload_region == MAP_FAILED) {
			perror("map manager workload region");
			goto out_close;
		}
		region_mapped = true;
		cpu_accel_workload_region_init(workload_region, region_size,
					       region_create.epoch,
					       region_create.mmap_token,
					       config.workload,
					       config.work_bytes);
		region_ref.region_id = region_create.region_id;
		region_ref.epoch = region_create.epoch;
		if (cpu_accel_region_attach(&handle, &region_ref) < 0) {
			perror("attach workload region");
			goto out_close;
		}
		region_epoch = region_ref.epoch;
		workload_region->region_epoch = region_epoch;
	} else {
		region_create.mmap_token = 0;
		region_create.size_bytes = 0;
		region_create.epoch = 0;
	}
	snprintf(fd_arg, sizeof(fd_arg), "%d", handle.fd);
	snprintf(cpu_arg, sizeof(cpu_arg), "%u", config.cpu);
	snprintf(workload_arg, sizeof(workload_arg), "%u", config.workload);
	snprintf(flags_arg, sizeof(flags_arg), "%u", config.flags);
	snprintf(duration_arg, sizeof(duration_arg), "%llu",
		 (unsigned long long)config.duration_ns);
	snprintf(period_arg, sizeof(period_arg), "%llu",
		 (unsigned long long)config.period_ns);
	snprintf(region_token_arg, sizeof(region_token_arg), "%llu",
		 (unsigned long long)region_create.mmap_token);
	snprintf(region_size_arg, sizeof(region_size_arg), "%llu",
		 (unsigned long long)region_create.size_bytes);
	snprintf(region_epoch_arg, sizeof(region_epoch_arg), "%llu",
		 (unsigned long long)region_epoch);

	child = fork();
	if (child < 0) {
		perror("fork user accelerator");
		goto out_close;
	}
	if (!child) {
		int fd_flags = fcntl(handle.fd, F_GETFD);

		if (close_worker_fds(handle.fd) < 0) {
			perror("close unrelated descriptors before exec");
			_exit(1);
		}
		if (fd_flags < 0 ||
		    fcntl(handle.fd, F_SETFD, fd_flags & ~FD_CLOEXEC) < 0) {
			perror("prepare accelerator fd for exec");
			_exit(1);
		}
		if (pin_cpu(config.cpu) < 0) {
			perror("pin user accelerator");
			_exit(1);
		}
		if (move_self_to_cgroup(worker_cgroup) < 0) {
			perror("move user accelerator to cgroup");
			_exit(1);
		}
		execve("/proc/self/exe", worker_argv, worker_env);
		perror("exec isolated accelerator worker");
		_exit(127);
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION) {
		consumer.region = workload_region;
		consumer.work_bytes = config.work_bytes;
		if (pthread_create(&consumer_thread, NULL,
				   cpu_accel_consume_user_region,
				   &consumer)) {
			__atomic_store_n(&workload_region->manager_ready, 2,
					 __ATOMIC_RELEASE);
		} else {
			consumer_started = true;
		}
	}

	/* No escape: A2 -- this manager (pinned to CPU 0, a ticked CPU) owns the
	 * wall-clock duration. The owner's cyclictest image is open-ended (no
	 * PERSISTENT, no kernel watchdog), so it runs forever until this manager
	 * sends an orderly STOP. The STOP sets stop_requested; the image breaks,
	 * exits via USER_EXIT, and the driver records state=COMPLETE.
	 *
	 * With --escape-after-ms: wait that long for the owner to stop on its own
	 * (e.g. kernel maintenance draining it); if it is still active, fire the
	 * timed NMI escape and wait for recovery.
	 */
	if (escape_after_ms) {
		int wait_ret = wait_for_user_worker(child, &status,
						    handle.shared,
						    escape_after_ms);

		if (wait_ret == 1) {
			for (uint64_t attempt = 0; attempt < escape_attempts;
			     attempt++) {
				escape_ret = cpu_accel_user_escape(&handle);
				if (!escape_ret)
					break;
				if (errno == EINVAL &&
				    user_escape_completed(handle.shared)) {
					escape_ret = 0;
					break;
				}
				if (errno == EALREADY && user_reclaim &&
				    user_reclaim_owner_stop_completed(handle.shared)) {
					/* Reclaim's subscribed stop beat the timed NMI. */
					escape_ret = 0;
					break;
				}
			}
			if (escape_ret)
				perror("user escape");
			wait_ret = wait_for_user_worker(child, &status,
							handle.shared, 0);
		}
		if (wait_ret < 0) {
			ret = -1;
		} else if (escape_ret) {
			ret = -1;
		} else if (WIFEXITED(status) && WEXITSTATUS(status)) {
			fprintf(stderr,
				"user accelerator child failed with status %d\n",
				WEXITSTATUS(status));
			ret = -1;
		} else if (WIFSIGNALED(status)) {
			fprintf(stderr, "user accelerator child killed by signal %d\n",
				WTERMSIG(status));
			ret = -1;
		} else {
			ret = 0;
		}
	} else if (cpu_accel_run_until_stop(&handle, child, &status,
						       config.duration_ns) < 0) {
		perror("manager duration/stop");
		ret = -1;
	} else if (WIFEXITED(status) && WEXITSTATUS(status)) {
		fprintf(stderr, "user accelerator child failed with status %d\n",
			WEXITSTATUS(status));
		ret = -1;
	} else if (WIFSIGNALED(status)) {
		fprintf(stderr, "user accelerator child killed by signal %d\n",
			WTERMSIG(status));
		ret = -1;
	} else {
		ret = 0;
	}
	if (consumer_started) {
		__atomic_store_n(&consumer.stop, 1, __ATOMIC_RELEASE);
		if (pthread_join(consumer_thread, NULL) ||
		    consumer.status)
			ret = -1;
	}
	if (needs_region)
		completion_sequence =
			__atomic_load_n(&workload_region->completion_sequence,
					__ATOMIC_ACQUIRE);
	print_status((struct cpu_accel_shared *)handle.shared,
		     region_mapped ? workload_region : NULL,
		     config.work_bytes);
	reclaim_owner_stopped = user_reclaim &&
		user_reclaim_owner_stop_completed(handle.shared);
	if ((escape_after_ms && handle.shared->state != CPU_ACCEL_STATE_ESCAPED &&
	     !reclaim_owner_stopped) ||
	    (user_reclaim && handle.shared->state != CPU_ACCEL_STATE_ESCAPED &&
	     !reclaim_owner_stopped) ||
	    (!escape_after_ms && !user_reclaim &&
	     handle.shared->state != CPU_ACCEL_STATE_COMPLETE) ||
	    handle.shared->mode != CPU_ACCEL_MODE_LINUX ||
	    handle.shared->backend != CPU_ACCEL_BACKEND_X86_RING3 ||
	    ((escape_after_ms || user_reclaim) &&
	     !reclaim_owner_stopped &&
	     handle.shared->recovery_state !=
	     CPU_ACCEL_RECOVERY_SUCCEEDED) ||
	    (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION &&
	     completion_sequence != 1) ||
	    ((escape_after_ms || user_reclaim) &&
	     !reclaim_owner_stopped &&
	     handle.shared->user_escape_count != 1)) {
		fprintf(stderr, "user accelerator did not complete its ring-3 contract\n");
		ret = -1;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION &&
	    (workload_region->command_sequence !=
		     workload_region->ring_entries ||
	     workload_region->result_sequence !=
		     workload_region->ring_entries ||
	     workload_region->result_consumed !=
		     workload_region->ring_entries ||
	     workload_region->command_overflow ||
	     workload_region->result_overflow)) {
		fprintf(stderr, "user region ring validation failed\n");
		ret = -1;
	}
	if (cpu_accel_exit(&handle) < 0) {
		perror("exit user accelerator");
		ret = -1;
	} else if (cpu_accel_reset(&handle) < 0) {
		perror("reset user accelerator");
		ret = -1;
	}
	if (needs_region && config.workload == CPU_ACCEL_WORKLOAD_USER_REGION &&
	    __atomic_load_n(&workload_region->completion_sequence,
			    __ATOMIC_ACQUIRE) == 1) {
		const uint8_t *input = workload_region->payload;
		const uint8_t *output = workload_region->payload +
			workload_region->work_bytes;

		for (uint64_t index = 0; index < workload_region->work_bytes;
		     index++) {
			if (output[index] !=
			    (uint8_t)(input[index] ^ 0x5a)) {
				fprintf(stderr,
					"user region output validation failed\n");
				ret = -1;
				break;
			}
		}
	}
out_close:
	if (region_mapped) {
		if (munmap(workload_region, region_create.size_bytes) < 0) {
			perror("unmap manager workload region");
			ret = -1;
		}
		region_mapped = false;
	}
	if (region_created) {
		struct cpu_accel_region_info region_info = {
			.region_id = region_create.region_id,
		};
		struct cpu_accel_region_ref region_ref = {
			.region_id = region_create.region_id,
		};

		if (cpu_accel_region_get_info(&handle, &region_info) == 0)
			region_ref.epoch = region_info.epoch;
		if (cpu_accel_region_destroy(&handle, &region_ref) < 0) {
			perror("destroy workload region");
			ret = -1;
		}
	}
	cpu_accel_close(&handle);
	return ret < 0 ? 1 : 0;
}

static int parse_cpu_list(const char *text, unsigned int *cpus,
			  unsigned int *cpu_count)
{
	const char *cursor = text;
	unsigned int count = 0;

	if (!text || !*text)
		return -1;
	for (;;) {
		char *end;
		unsigned long value;

		errno = 0;
		value = strtoul(cursor, &end, 10);
		if (errno || end == cursor || value > UINT_MAX || !value)
			return -1;
		if (count >= CPU_ACCEL_MAX_WORKERS)
			return -1;
		for (unsigned int index = 0; index < count; index++) {
			if (cpus[index] == value)
				return -1;
		}
		cpus[count++] = value;
		cursor = end;
		if (!*cursor)
			break;
		if (*cursor++ != ',')
			return -1;
		if (!*cursor)
			return -1;
	}
	*cpu_count = count;
	return 0;
}

static int run_smp_user_workload(const struct cpu_accel_config *requested,
				 const unsigned int *cpus,
				 unsigned int cpu_count,
				 unsigned int fail_worker,
				 unsigned int mmio_fault_worker,
				 unsigned int admission_fail_worker,
				 uint64_t queue_capacity,
				 uint64_t join_delay_ms,
				 bool mock_device,
				 bool mock_device_perf,
				 bool mock_device_fail_unmap,
				 bool mock_device_fail_reset,
				 unsigned int mock_device_dma_busy_delay_ms,
				 unsigned int mock_device_quiesce_timeout_ms)
{
	struct cpu_accel_handle handle;
	struct cpu_accel_capabilities capabilities = {};
	struct cpu_accel_domain_config domain_config = {};
	struct cpu_accel_domain_queue_config queue_config = {};
	struct cpu_accel_domain_status domain_status = {};
	struct cpu_accel_domain_worker_escape worker_escape = {};
	struct cpu_accel_device_attach device_attach = {
		.iommufd = -1,
		.device_fd = -1,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
	};
	struct cpu_accel_device_dma_map dma_map = {};
	struct cpu_accel_device_dma_map active_dma_map = {};
	struct cpu_accel_device_mmio_map mmio_map = {};
	struct cpu_accel_device_mmio_map active_mmio_map = {};
	struct cpu_accel_device_mapping_ref dma_map_ref = {};
	struct cpu_accel_device_mapping_ref mmio_map_ref = {};
	struct cpu_accel_device_status device_status = {};
	struct cpu_accel_region_create region_create = {};
	struct cpu_accel_region_ref region_ref = {};
	struct {
		struct cpu_accel_region_create create;
		struct cpu_accel_region_ref ref;
		struct cpu_accel_workload_region *mapping;
	} regions[CPU_ACCEL_MAX_WORKERS] = {};
	struct {
		struct cpu_accel_region_create create;
		struct cpu_accel_region_ref ref;
		struct cpu_accel_spsc_queue *mapping;
	} queues[CPU_ACCEL_MAX_SPSC_QUEUES] = {};
	struct cpu_accel_shared *worker_shared[CPU_ACCEL_MAX_WORKERS] = {};
	uint64_t mmio_tokens[CPU_ACCEL_MAX_WORKERS] = {};
	pid_t children[CPU_ACCEL_MAX_WORKERS] = {};
	const struct timespec poll_delay = { .tv_nsec = 1000000 };
	struct timespec run_delay;
	uint64_t region_size;
	uint64_t deadline;
	long page_size;
	unsigned int queue_count = requested->workload ==
		CPU_ACCEL_WORKLOAD_USER_PIPELINE ? cpu_count - 1 : 0;
	bool domain_configured = false;
	bool domain_started = false;
	bool mock_mmio_device = mock_device &&
		requested->workload == CPU_ACCEL_WORKLOAD_USER_OSLAT;
	bool expected_failure = fail_worker != UINT_MAX;
	bool mmio_fault = mmio_fault_worker != UINT_MAX;
	bool admission_failure = admission_fail_worker != UINT_MAX;
	bool mock_reset_failure = mock_device_fail_reset;
	bool mock_dma_unmap_failure = mock_device_fail_unmap;
	bool mock_concurrent_failure =
		mock_dma_unmap_failure && expected_failure;
	bool mock_dma_quiesce = mock_device_dma_busy_delay_ms != 0 &&
		!expected_failure;
	bool mock_dma_recovery = mock_device_dma_busy_delay_ms != 0 &&
		expected_failure;
	bool mock_quiesce_timeout = mock_device_quiesce_timeout_ms != 0;
	uint64_t mock_dma_busy_count = 0;
	uint64_t mock_quiesce_sequence = 0;
	uint64_t mock_quiesce_timeout_count = 0;
	uint64_t final_mock_dma_busy_count = 0;
	uint64_t final_mock_quiesce_sequence = 0;
	uint64_t final_mock_quiesce_timeout_count = 0;
	uint64_t mock_reset_count = 0;
	uint64_t mock_unmap_dma_count = 0;
	uint64_t final_mock_reset_count = 0;
	uint64_t final_mock_unmap_dma_count = 0;
	uint64_t mock_recovery_order = 0;
	uint64_t final_mock_recovery_order = 0;
	int ret = 1;

	if (cpu_accel_open(&handle) < 0) {
		perror("open /dev/cpu_accel");
		return 1;
	}
	if (cpu_accel_get_capabilities(&handle, &capabilities) < 0) {
		perror("get SMP workload region capabilities");
		goto out_close;
	}
	if (mock_dma_quiesce || mock_dma_recovery || mock_reset_failure ||
	    mock_dma_unmap_failure) {
		if (read_mock_provider_u64("mock_provider_dma_busy_count",
					   &mock_dma_busy_count) ||
		    read_mock_provider_u64("mock_provider_quiesce_sequence",
					   &mock_quiesce_sequence)) {
			perror("read SMP mock provider counters");
			goto out_close;
		}
	}
	if (mock_dma_unmap_failure &&
	    (read_mock_provider_u64("mock_provider_reset_count",
				    &mock_reset_count) ||
	     read_mock_provider_u64("mock_provider_unmap_dma_count",
				    &mock_unmap_dma_count))) {
		perror("read SMP mock provider attempt counters");
		goto out_close;
	}
	if (mock_dma_quiesce || mock_dma_recovery) {
		if (write_mock_provider_u64("mock_provider_dma_busy_delay_ms",
					    mock_device_dma_busy_delay_ms)) {
			perror("arm SMP mock synthetic DMA busy state");
			goto out_close;
		}
	}
	if (mock_dma_recovery &&
	    (read_mock_provider_u64("mock_provider_recovery_order",
				    &mock_recovery_order) ||
	     mock_recovery_order)) {
		if (!errno)
			errno = EBUSY;
		perror("read clean SMP mock recovery-order state");
		goto out_close;
	}
	if (mock_quiesce_timeout) {
		if (read_mock_provider_u64("mock_provider_dma_busy_count",
					   &mock_dma_busy_count) ||
		    read_mock_provider_u64("mock_provider_quiesce_sequence",
					   &mock_quiesce_sequence) ||
		    read_mock_provider_u64
			    ("mock_provider_quiesce_timeout_count",
			     &mock_quiesce_timeout_count)) {
			perror("read SMP mock quiesce timeout counters");
			goto out_close;
		}
		if (read_mock_provider_u64("mock_provider_recovery_order",
					   &mock_recovery_order)) {
			if (!errno)
				errno = EIO;
			perror("read SMP mock recovery-order state");
			goto out_close;
		}
		if (mock_recovery_order) {
			errno = EBUSY;
			perror("read clean SMP mock recovery-order state");
			goto out_close;
		}
		if (write_mock_provider_u64("mock_provider_never_quiesce", 1) ||
		    write_mock_provider_u64
			    ("mock_provider_quiesce_timeout_ms",
			     mock_device_quiesce_timeout_ms)) {
			perror("arm SMP mock provider quiesce timeout");
			goto out_close;
		}
	}
	if (pin_control_cpu() < 0) {
		perror("pin SMP control process to CPU 0");
		goto out_close;
	}
	page_size = sysconf(_SC_PAGESIZE);
	if (page_size <= 0) {
		errno = EINVAL;
		perror("get page size");
		goto out_close;
	}
	for (unsigned int index = 0; index < cpu_count; index++) {
		if (cpu_accel_workload_region_size(requested->workload,
						   requested->work_bytes,
						   page_size,
						   capabilities.max_region_bytes,
						   &region_size)) {
			errno = EINVAL;
			perror("size SMP workload region");
			goto out_close;
		}
		region_create = (struct cpu_accel_region_create){
			.size_bytes = region_size,
			.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
			.region_type = CPU_ACCEL_REGION_TYPE_WORKLOAD,
			.numa_node = -1,
		};
		if (cpu_accel_region_create(&handle, &region_create) < 0) {
			perror("create SMP workload region");
			goto out_close;
		}
		regions[index].create = region_create;
		regions[index].mapping = cpu_accel_region_mmap(
			&handle, &region_create, true);
		if (regions[index].mapping == MAP_FAILED) {
			perror("map SMP workload region");
			goto out_close;
		}
		cpu_accel_workload_region_init(regions[index].mapping,
					       region_size,
					       region_create.epoch,
					       region_create.mmap_token,
					       requested->workload,
					       requested->work_bytes);
		region_ref = (struct cpu_accel_region_ref){
			.region_id = region_create.region_id,
			.epoch = region_create.epoch,
		};
		if (cpu_accel_region_attach(&handle, &region_ref) < 0) {
			perror("attach SMP workload region");
			goto out_close;
		}
		regions[index].ref = region_ref;
		regions[index].mapping->region_epoch = region_ref.epoch;
	}
	for (unsigned int index = 0; index < queue_count; index++) {
		if (cpu_accel_spsc_queue_region_size(queue_capacity,
						      page_size,
						      capabilities.max_region_bytes,
						      &region_size)) {
			errno = EINVAL;
			perror("size SMP SPSC queue region");
			goto out_close;
		}
		region_create = (struct cpu_accel_region_create){
			.size_bytes = region_size,
			.permissions = CPU_ACCEL_REGION_PERM_BIDIRECTIONAL,
			.region_type = CPU_ACCEL_REGION_TYPE_SPSC_QUEUE,
			.numa_node = -1,
		};
		if (cpu_accel_region_create(&handle, &region_create) < 0) {
			perror("create SMP SPSC queue region");
			goto out_close;
		}
		queues[index].create = region_create;
		queues[index].mapping = cpu_accel_region_mmap(
			&handle, &region_create, true);
		if (queues[index].mapping == MAP_FAILED) {
			perror("map SMP SPSC queue region");
			goto out_close;
		}
		cpu_accel_spsc_queue_init(queues[index].mapping, region_size,
					  region_create.epoch,
					  region_create.mmap_token,
					  queue_capacity, index, index + 1);
		region_ref = (struct cpu_accel_region_ref){
			.region_id = region_create.region_id,
			.epoch = region_create.epoch,
		};
		if (cpu_accel_region_attach(&handle, &region_ref) < 0) {
			perror("attach SMP SPSC queue region");
			goto out_close;
		}
		queues[index].ref = region_ref;
		queues[index].mapping->epoch = region_ref.epoch;
	}

	if (mock_device) {
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_ATTACH,
			  &device_attach) < 0) {
			perror("attach SMP mock device");
			goto out_regions;
		}
		dma_map = (struct cpu_accel_device_dma_map){
			.device_epoch = device_attach.device_epoch,
			.region_id = regions[0].create.region_id,
			.direction = CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL,
			.iova = 1ULL << 30,
		};
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
			  &dma_map) < 0) {
			perror("map SMP mock DMA region");
			goto out_regions;
		}
		if (mock_mmio_device) {
			for (unsigned int index = 0; index < cpu_count;
			     index++) {
				mmio_map = (struct cpu_accel_device_mmio_map){
					.device_epoch = device_attach.device_epoch,
					.size_bytes = page_size,
					.bar_index = 0,
					.worker_index = index,
				};
				if (ioctl(handle.fd,
					  CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
					  &mmio_map) < 0) {
					perror("map SMP mock MMIO region");
					goto out_regions;
				}
				mmio_tokens[index] = mmio_map.mmap_token;
			}
		}
		if (mock_device_fail_unmap &&
		    set_mock_provider_fail_op("unmap_dma")) {
			perror("set SMP mock DMA unmap failure");
			goto out_regions;
		}
		if (mock_device_fail_reset &&
		    set_mock_provider_fail_op("reset")) {
			perror("set SMP mock provider reset failure");
			goto out_regions;
		}
			if (mock_device_perf) {
				device_status.device_epoch = device_attach.device_epoch;
				if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
					  &device_status) < 0) {
					perror("get prepared SMP mock device status");
					goto out_regions;
				}
				if (device_status.state !=
					    CPU_ACCEL_DEVICE_STATE_PREPARED ||
				    device_status.dma_mapping_count != 1 ||
				    device_status.mmio_mapping_count != cpu_count) {
					fprintf(stderr,
						"SMP mock device was not prepared for the run\n");
					goto out_regions;
				}
				printf("prepared_mock_device state=%u dma_count=%u mmio_count=%u\n",
				       device_status.state,
				       device_status.dma_mapping_count,
				       device_status.mmio_mapping_count);
			}
	}

	domain_config = (struct cpu_accel_domain_config){
		.cpu_count = cpu_count,
		.flags = requested->flags | CPU_ACCEL_FLAG_PERSISTENT,
		.workload = requested->workload,
		.work_bytes = requested->work_bytes,
		.duration_ns = requested->duration_ns,
		.period_ns = requested->period_ns,
	};
	memcpy(domain_config.cpus, cpus, sizeof(*cpus) * cpu_count);
	if (cpu_accel_domain_config(&handle, &domain_config) < 0) {
		perror("configure SMP accelerator domain");
		goto out_regions;
	}
	domain_configured = true;
	if (queue_count) {
		queue_config = (struct cpu_accel_domain_queue_config){
			.queue_count = queue_count,
		};
		for (unsigned int index = 0; index < queue_count; index++) {
			queue_config.region_ids[index] =
				queues[index].create.region_id;
			queue_config.capacities[index] = queue_capacity;
		}
		if (cpu_accel_domain_queue_config(&handle, &queue_config) < 0) {
			perror("configure SMP SPSC queues");
			goto out_domain;
		}
	}
	for (unsigned int index = 0; index < cpu_count; index++) {
		worker_shared[index] = mmap(NULL, CPU_ACCEL_MAP_SIZE,
					    PROT_READ, MAP_SHARED, handle.fd,
					    domain_config.mmap_tokens[index]);
		if (worker_shared[index] == MAP_FAILED) {
			perror("map SMP worker telemetry");
			goto out_domain;
		}
	}
	if (cpu_accel_domain_start(&handle) < 0) {
		perror("start SMP accelerator domain");
		goto out_domain;
	}
	domain_started = true;

	for (unsigned int index = 0; index < cpu_count; index++) {
		char arguments[26][24];
		char *const worker_argv[] = {
			"/proc/self/exe", "--cpu-accel-smp-user-worker",
			arguments[0], arguments[1], arguments[2], arguments[3],
			arguments[4], arguments[5], arguments[6], arguments[7],
			arguments[8], arguments[9], arguments[10], arguments[11],
			arguments[12], arguments[13], arguments[14], arguments[15],
			arguments[16], arguments[17], arguments[18], arguments[19],
			arguments[20], arguments[21], arguments[22],
			arguments[23], arguments[24], arguments[25],
			"-", NULL,
		};
		int fd_flags = fcntl(handle.fd, F_GETFD);
		bool pipeline = requested->workload ==
			CPU_ACCEL_WORKLOAD_USER_PIPELINE;
		bool input_present = pipeline && index > 0;
		bool output_present = pipeline && index + 1 < cpu_count;

		snprintf(arguments[0], sizeof(arguments[0]), "%d", handle.fd);
		snprintf(arguments[1], sizeof(arguments[1]), "%u", cpus[index]);
		snprintf(arguments[2], sizeof(arguments[2]), "%u",
			 requested->workload);
		snprintf(arguments[3], sizeof(arguments[3]), "%u",
			 domain_config.flags);
		snprintf(arguments[4], sizeof(arguments[4]), "%llu",
			 (unsigned long long)requested->duration_ns);
		snprintf(arguments[5], sizeof(arguments[5]), "%llu",
			 (unsigned long long)requested->period_ns);
		snprintf(arguments[6], sizeof(arguments[6]), "%llu",
			 (unsigned long long)domain_config.mmap_tokens[index]);
		snprintf(arguments[7], sizeof(arguments[7]), "%llu",
			 (unsigned long long)regions[index].create.mmap_token);
		snprintf(arguments[8], sizeof(arguments[8]), "%llu",
			 (unsigned long long)regions[index].create.size_bytes);
		snprintf(arguments[9], sizeof(arguments[9]), "%llu",
			 (unsigned long long)regions[index].ref.epoch);
		snprintf(arguments[10], sizeof(arguments[10]), "%u", index);
		snprintf(arguments[11], sizeof(arguments[11]), "%u", cpu_count);
		snprintf(arguments[12], sizeof(arguments[12]), "%u", input_present);
		snprintf(arguments[13], sizeof(arguments[13]), "%llu",
			 input_present ?
			 (unsigned long long)queues[index - 1].create.mmap_token : 0ULL);
		snprintf(arguments[14], sizeof(arguments[14]), "%llu",
			 input_present ?
			 (unsigned long long)queues[index - 1].create.size_bytes : 0ULL);
		snprintf(arguments[15], sizeof(arguments[15]), "%llu",
			 input_present ?
			 (unsigned long long)queues[index - 1].ref.epoch : 0ULL);
		snprintf(arguments[16], sizeof(arguments[16]), "%llu",
			 input_present ? (unsigned long long)queue_capacity : 0ULL);
		snprintf(arguments[17], sizeof(arguments[17]), "%u", output_present);
		snprintf(arguments[18], sizeof(arguments[18]), "%llu",
			 output_present ?
			 (unsigned long long)queues[index].create.mmap_token : 0ULL);
		snprintf(arguments[19], sizeof(arguments[19]), "%llu",
			 output_present ?
			 (unsigned long long)queues[index].create.size_bytes : 0ULL);
		snprintf(arguments[20], sizeof(arguments[20]), "%llu",
			 output_present ?
			 (unsigned long long)queues[index].ref.epoch : 0ULL);
		snprintf(arguments[21], sizeof(arguments[21]), "%llu",
			 output_present ? (unsigned long long)queue_capacity : 0ULL);
		snprintf(arguments[22], sizeof(arguments[22]), "%llu",
			 index + 1 == cpu_count ?
			 (unsigned long long)join_delay_ms : 0ULL);
		snprintf(arguments[23], sizeof(arguments[23]), "%llu",
			 (unsigned long long)mmio_tokens[index]);
		snprintf(arguments[24], sizeof(arguments[24]), "%u",
			 mmio_fault && index == mmio_fault_worker ? 1U : 0U);
		snprintf(arguments[25], sizeof(arguments[25]), "%u",
			 admission_failure && index == admission_fail_worker ?
			 1U : 0U);

		children[index] = fork();
		if (children[index] < 0) {
			perror("fork SMP user accelerator");
			goto out_stop;
		}
		if (!children[index]) {
			if (close_worker_fds(handle.fd) < 0 ||
			    fd_flags < 0 ||
			    fcntl(handle.fd, F_SETFD,
				  fd_flags & ~FD_CLOEXEC) < 0) {
				perror("prepare SMP accelerator worker");
				_exit(1);
			}
			if (pin_cpu(cpus[index]) < 0) {
				perror("pin SMP user accelerator");
				_exit(1);
			}
			execve("/proc/self/exe", worker_argv,
			       (char *const[]){ NULL });
			perror("exec isolated SMP accelerator worker");
			_exit(127);
		}
	}
	deadline = (uint64_t)time(NULL) + requested->duration_ns / 1000000000ULL + 5;
	for (;;) {
		if (cpu_accel_domain_status(&handle, &domain_status) < 0) {
			perror("get SMP accelerator status");
			goto out_stop;
		}
		if ((mmio_fault || admission_failure) &&
		    (domain_status.state == CPU_ACCEL_STATE_ERROR ||
		     domain_status.terminal_workers == cpu_count))
			break;
		if (!mmio_fault && !admission_failure &&
		    domain_status.state == CPU_ACCEL_STATE_RUNNING)
			break;
		if (!mmio_fault && !admission_failure &&
		    domain_status.state == CPU_ACCEL_STATE_ERROR) {
			errno = EIO;
			perror("SMP accelerator domain failed to start");
			goto out_stop;
		}
		if ((uint64_t)time(NULL) >= deadline) {
			errno = ETIMEDOUT;
			perror("wait for SMP accelerator domain");
			goto out_stop;
		}
		nanosleep(&poll_delay, NULL);
	}

		if (mock_device && !mmio_fault && !admission_failure && !mock_device_perf) {
			active_dma_map = dma_map;
		active_dma_map.mapping_id = 0;
		active_dma_map.iova += page_size;
		dma_map_ref = (struct cpu_accel_device_mapping_ref){
			.device_epoch = dma_map.device_epoch,
			.mapping_id = dma_map.mapping_id,
		};
		if (cpu_accel_expect_ioctl_error("map active SMP mock DMA",
						 handle.fd, CPU_ACCEL_IOC_DEVICE_DMA_MAP,
						 &active_dma_map, EBUSY))
			goto out_stop;
		if (cpu_accel_expect_ioctl_error("unmap active SMP mock DMA",
						 handle.fd, CPU_ACCEL_IOC_DEVICE_DMA_UNMAP,
						 &dma_map_ref, EBUSY))
			goto out_stop;
		if (mmio_tokens[0]) {
			active_mmio_map = mmio_map;
			active_mmio_map.mapping_id = 0;
			active_mmio_map.mmap_token = 0;
			mmio_map_ref = (struct cpu_accel_device_mapping_ref){
				.device_epoch = mmio_map.device_epoch,
				.mapping_id = mmio_map.mapping_id,
			};
			if (cpu_accel_expect_ioctl_error("map active SMP mock MMIO",
							 handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_MAP,
							 &active_mmio_map, EBUSY))
				goto out_stop;
			if (cpu_accel_expect_ioctl_error("unmap active SMP mock MMIO",
							 handle.fd, CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP,
							 &mmio_map_ref, EBUSY))
				goto out_stop;
		}

		device_status.device_epoch = dma_map.device_epoch;
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
			  &device_status) < 0) {
			perror("get active SMP mock device status");
			goto out_stop;
		}
		if (device_status.state != CPU_ACCEL_DEVICE_STATE_ACTIVE ||
		    device_status.dma_mapping_count != 1 ||
		    device_status.mmio_mapping_count !=
		    (mock_mmio_device ? cpu_count : 0)) {
			fprintf(stderr,
				"SMP mock device mapping state changed while active\n");
			goto out_stop;
		}
		printf("active_mock_device state=%u dma_mapping_count=%u mmio_mapping_count=%u\n",
		       device_status.state,
		       device_status.dma_mapping_count,
		       device_status.mmio_mapping_count);
	}

	if (!mmio_fault && !admission_failure) {
		if (expected_failure) {
			worker_escape =
				(struct cpu_accel_domain_worker_escape){
					.worker_index = fail_worker,
				};
			if (cpu_accel_domain_worker_escape(&handle,
							   &worker_escape) < 0) {
				perror("escape SMP user accelerator worker");
				goto out_stop;
			}
			if (cpu_accel_stop(&handle) < 0 && errno != EALREADY) {
				perror("stop SMP accelerator domain");
				goto out_stop;
			}
		} else if (requested->workload == CPU_ACCEL_WORKLOAD_USER_PIPELINE) {
			deadline = (uint64_t)time(NULL) +
				requested->duration_ns / 1000000000ULL + 10;
			for (;;) {
				if (cpu_accel_domain_status(&handle, &domain_status) < 0) {
					perror("wait for SMP pipeline workers");
					goto out_stop;
				}
				if (domain_status.terminal_workers == cpu_count ||
				    domain_status.state == CPU_ACCEL_STATE_ERROR)
					break;
				if ((uint64_t)time(NULL) >= deadline) {
					errno = ETIMEDOUT;
					perror("wait for SMP pipeline workers");
					goto out_stop;
				}
				nanosleep(&poll_delay, NULL);
		}
	} else {
		run_delay.tv_sec = requested->duration_ns / 1000000000ULL;
		run_delay.tv_nsec = requested->duration_ns % 1000000000ULL;
		while (nanosleep(&run_delay, &run_delay) && errno == EINTR) {
			if (interrupted)
				break;
		}
		if (cpu_accel_stop(&handle) < 0 && errno != EALREADY) {
			perror("stop SMP accelerator domain");
			goto out_stop;
		}
	}
	}

	deadline = (uint64_t)time(NULL) + 5;
	for (;;) {
		if (cpu_accel_domain_status(&handle, &domain_status) < 0) {
			perror("get SMP accelerator terminal status");
			goto out_stop;
		}
		if (domain_status.terminal_workers == cpu_count ||
		    domain_status.state == CPU_ACCEL_STATE_ERROR)
			break;
		if ((uint64_t)time(NULL) >= deadline) {
			errno = ETIMEDOUT;
			perror("wait for SMP accelerator terminal state");
			goto out_stop;
		}
		nanosleep(&poll_delay, NULL);
	}

	ret = 0;
	for (unsigned int index = 0; index < cpu_count; index++) {
		int status;
		bool child_failed;

		child_failed = waitpid(children[index], &status, 0) !=
			children[index];
		if (!child_failed && admission_failure &&
		    index == admission_fail_worker)
			child_failed = !WIFEXITED(status) ||
				WEXITSTATUS(status) != 126;
		else if (!child_failed && admission_failure)
			child_failed = !WIFEXITED(status) ||
				(WEXITSTATUS(status) != 0 &&
				 WEXITSTATUS(status) != 126);
		else if (!child_failed && mmio_fault &&
			 index == mmio_fault_worker)
			child_failed = !WIFSIGNALED(status) ||
				WTERMSIG(status) != SIGSEGV;
		else if (!child_failed)
			child_failed = WIFEXITED(status) ?
				WEXITSTATUS(status) : 1;
		if (child_failed) {
			fprintf(stderr, "SMP user accelerator %u failed\n",
				index);
			ret = 1;
		}
		children[index] = 0;
	}
	if (cpu_accel_domain_status(&handle, &domain_status) < 0) {
		perror("get final SMP accelerator status");
		ret = 1;
	}
	if ((mock_dma_quiesce || mock_dma_recovery || mock_quiesce_timeout ||
	     mock_reset_failure || mock_dma_unmap_failure) &&
	    (read_mock_provider_u64("mock_provider_dma_busy_count",
				    &final_mock_dma_busy_count) ||
	     read_mock_provider_u64("mock_provider_quiesce_sequence",
				    &final_mock_quiesce_sequence))) {
		perror("read final SMP mock DMA quiesce counters");
		ret = 1;
	}
	if (mock_dma_unmap_failure &&
	    (read_mock_provider_u64("mock_provider_reset_count",
				    &final_mock_reset_count) ||
	     read_mock_provider_u64("mock_provider_unmap_dma_count",
				    &final_mock_unmap_dma_count))) {
		perror("read final SMP mock provider attempt counters");
		ret = 1;
	}
	if ((mock_dma_recovery || mock_quiesce_timeout) &&
	    read_mock_provider_u64("mock_provider_recovery_order",
				   &final_mock_recovery_order)) {
		perror("read final SMP mock recovery order");
		ret = 1;
	}
	if (mock_quiesce_timeout &&
	    read_mock_provider_u64("mock_provider_quiesce_timeout_count",
				   &final_mock_quiesce_timeout_count)) {
		perror("read final SMP mock quiesce timeout count");
		ret = 1;
	}
	if (mock_device) {
		device_status.device_epoch = device_attach.device_epoch;
		if (ioctl(handle.fd, CPU_ACCEL_IOC_DEVICE_STATUS,
			  &device_status) < 0) {
			perror("get final SMP mock device status");
			ret = 1;
		} else if (mock_device_fail_unmap) {
			if (device_status.state !=
			    CPU_ACCEL_DEVICE_STATE_FAILED ||
			    device_status.result != -EIO ||
			    device_status.dma_mapping_count != 1)
				ret = 1;
		} else if (mock_quiesce_timeout) {
			if (device_status.state !=
			    CPU_ACCEL_DEVICE_STATE_FAILED ||
			    device_status.result != -ETIMEDOUT ||
			    device_status.dma_mapping_count ||
			    device_status.mmio_mapping_count)
				ret = 1;
		} else if (mock_device_fail_reset) {
			if (device_status.state !=
			    CPU_ACCEL_DEVICE_STATE_FAILED ||
			    device_status.result != -EIO ||
			    device_status.dma_mapping_count ||
			    device_status.mmio_mapping_count)
				ret = 1;
		} else if (device_status.state !=
			   CPU_ACCEL_DEVICE_STATE_ATTACHED ||
			   device_status.dma_mapping_count ||
			   device_status.mmio_mapping_count ||
			   device_status.result) {
			fprintf(stderr, "SMP mock device did not clean up\n");
			ret = 1;
		}
			if (mock_device_perf)
				printf("perf_final_device state=%u dma_count=%u mmio_count=%u\n",
				       device_status.state,
				       device_status.dma_mapping_count,
				       device_status.mmio_mapping_count);
		if (mmio_fault || admission_failure || mock_dma_recovery ||
		    mock_quiesce_timeout || mock_reset_failure ||
		    mock_dma_unmap_failure) {
			printf("final_mock_device state=%u dma_mapping_count=%u\n",
			       device_status.state,
			       device_status.dma_mapping_count);
			printf("final_mock_device mmio_mapping_count=%u result=%d\n",
			       device_status.mmio_mapping_count,
			       device_status.result);
		}
	}
	if (mock_dma_quiesce) {
		uint64_t busy_count_delta;
		uint64_t quiesce_sequence_delta;
		bool counter_valid = final_mock_dma_busy_count >=
			mock_dma_busy_count &&
			final_mock_quiesce_sequence >= mock_quiesce_sequence;

		if (counter_valid) {
			busy_count_delta = final_mock_dma_busy_count -
				mock_dma_busy_count;
			quiesce_sequence_delta = final_mock_quiesce_sequence -
				mock_quiesce_sequence;
		} else {
			busy_count_delta = 0;
			quiesce_sequence_delta = 0;
			ret = 1;
		}
		if (busy_count_delta != 1 ||
		    quiesce_sequence_delta != 5 ||
		    domain_status.state != CPU_ACCEL_STATE_COMPLETE ||
		    domain_status.result ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
			fprintf(stderr,
				"SMP mock synthetic DMA quiesce ordering failed\n");
			ret = 1;
		}
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (domain_status.worker_states[index] !=
			    CPU_ACCEL_STATE_COMPLETE ||
			    domain_status.worker_results[index] ||
			    worker_shared[index]->mode != CPU_ACCEL_MODE_LINUX)
				ret = 1;
		}
		printf("mock_dma_quiesce busy_count_delta=%llu sequence_delta=%llu\n",
		       (unsigned long long)busy_count_delta,
		       (unsigned long long)quiesce_sequence_delta);
	}
	if (mock_dma_recovery && mock_dma_unmap_failure) {
		uint64_t busy_count_delta;
		uint64_t quiesce_sequence_delta;
		uint64_t reset_count_delta;
		uint64_t unmap_dma_count_delta;
		bool counter_valid = final_mock_dma_busy_count >=
			mock_dma_busy_count &&
			final_mock_quiesce_sequence >=
			mock_quiesce_sequence &&
			final_mock_reset_count >= mock_reset_count &&
			final_mock_unmap_dma_count >= mock_unmap_dma_count;

		if (counter_valid) {
			busy_count_delta = final_mock_dma_busy_count -
				mock_dma_busy_count;
			quiesce_sequence_delta =
				final_mock_quiesce_sequence -
				mock_quiesce_sequence;
			reset_count_delta = final_mock_reset_count -
				mock_reset_count;
			unmap_dma_count_delta =
				final_mock_unmap_dma_count -
				mock_unmap_dma_count;
		} else {
			busy_count_delta = 0;
			quiesce_sequence_delta = 0;
			reset_count_delta = 0;
			unmap_dma_count_delta = 0;
			ret = 1;
		}
		if (busy_count_delta != 1 ||
		    quiesce_sequence_delta != 3 ||
		    reset_count_delta != 1 ||
		    unmap_dma_count_delta != 1 ||
		    final_mock_recovery_order !=
		    CPU_ACCEL_MOCK_RECOVERY_ORDER_DMA_UNMAP_FAILED ||
		    domain_status.state != CPU_ACCEL_STATE_ERROR ||
		    domain_status.result != -EIO ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
			fprintf(stderr,
				"SMP mock concurrent failure ordering failed\n");
			ret = 1;
		}
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (worker_shared[index]->mode != CPU_ACCEL_MODE_LINUX)
				ret = 1;
		}
		printf("mock_concurrent_failure domain_state=%u domain_result=%d\n",
		       domain_status.state, domain_status.result);
		printf("mock_concurrent_failure busy_count=%llu sequence=%llu order=%llu\n",
		       (unsigned long long)busy_count_delta,
		       (unsigned long long)quiesce_sequence_delta,
		       (unsigned long long)final_mock_recovery_order);
		printf("mock_concurrent_failure reset=%llu unmap_dma=%llu terminal=%u\n",
		       (unsigned long long)reset_count_delta,
		       (unsigned long long)unmap_dma_count_delta,
		       domain_status.terminal_workers);
	}
	if (mock_dma_recovery && !mock_dma_unmap_failure) {
		uint64_t busy_count_delta;
		uint64_t quiesce_sequence_delta;
		bool counter_valid = final_mock_dma_busy_count >=
			mock_dma_busy_count &&
			final_mock_quiesce_sequence >= mock_quiesce_sequence;

		if (counter_valid) {
			busy_count_delta = final_mock_dma_busy_count -
				mock_dma_busy_count;
			quiesce_sequence_delta = final_mock_quiesce_sequence -
				mock_quiesce_sequence;
		} else {
			busy_count_delta = 0;
			quiesce_sequence_delta = 0;
			ret = 1;
		}
		if (busy_count_delta != 1 ||
		    quiesce_sequence_delta != 4 ||
		    final_mock_recovery_order !=
		    CPU_ACCEL_MOCK_RECOVERY_ORDER_COMPLETE ||
		    domain_status.state != CPU_ACCEL_STATE_ESCAPED ||
		    domain_status.result ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
			fprintf(stderr,
				"SMP mock forced-recovery ordering failed\n");
			ret = 1;
		}
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (worker_shared[index]->mode != CPU_ACCEL_MODE_LINUX)
				ret = 1;
		}
		printf("mock_dma_recovery domain_state=%u domain_result=%d terminal_workers=%u\n",
		       domain_status.state, domain_status.result,
		       domain_status.terminal_workers);
		printf("mock_dma_recovery busy_count=%llu sequence=%llu order=%llu\n",
		       (unsigned long long)busy_count_delta,
		       (unsigned long long)quiesce_sequence_delta,
		       (unsigned long long)final_mock_recovery_order);
	}
	if (mock_quiesce_timeout) {
		uint64_t busy_count_delta;
		uint64_t quiesce_sequence_delta;
		uint64_t timeout_count_delta;
		bool counter_valid = final_mock_dma_busy_count >=
			mock_dma_busy_count &&
			final_mock_quiesce_sequence >=
			mock_quiesce_sequence &&
			final_mock_quiesce_timeout_count >=
			mock_quiesce_timeout_count;

		if (counter_valid) {
			busy_count_delta = final_mock_dma_busy_count -
				mock_dma_busy_count;
			quiesce_sequence_delta = final_mock_quiesce_sequence -
				mock_quiesce_sequence;
			timeout_count_delta =
				final_mock_quiesce_timeout_count -
				mock_quiesce_timeout_count;
		} else {
			busy_count_delta = 0;
			quiesce_sequence_delta = 0;
			timeout_count_delta = 0;
			ret = 1;
		}
		if (busy_count_delta != 1 ||
		    quiesce_sequence_delta != 4 ||
		    timeout_count_delta != 1 ||
		    final_mock_recovery_order !=
		    CPU_ACCEL_MOCK_RECOVERY_ORDER_COMPLETE ||
		    domain_status.state != CPU_ACCEL_STATE_ERROR ||
		    domain_status.result != -ETIMEDOUT ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
			fprintf(stderr,
				"SMP mock provider quiesce timeout failed\n");
			ret = 1;
		}
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (worker_shared[index]->mode != CPU_ACCEL_MODE_LINUX)
				ret = 1;
		}
		printf("mock_quiesce_timeout domain_state=%u domain_result=%d\n",
		       domain_status.state, domain_status.result);
		printf("mock_quiesce_timeout busy_count=%llu sequence=%llu\n",
		       (unsigned long long)busy_count_delta,
		       (unsigned long long)quiesce_sequence_delta);
		printf("mock_quiesce_timeout count=%llu order=%llu\n",
		       (unsigned long long)timeout_count_delta,
		       (unsigned long long)final_mock_recovery_order);
	}
	if (mock_reset_failure) {
		uint64_t quiesce_sequence_delta;
		bool counter_valid =
			final_mock_quiesce_sequence >= mock_quiesce_sequence;

		if (counter_valid) {
			quiesce_sequence_delta =
				final_mock_quiesce_sequence - mock_quiesce_sequence;
		} else {
			quiesce_sequence_delta = 0;
			ret = 1;
		}
		if (quiesce_sequence_delta != 4 ||
		    domain_status.state != CPU_ACCEL_STATE_ERROR ||
		    domain_status.result != -EIO ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX) {
			fprintf(stderr,
				"SMP mock provider reset failure failed\n");
			ret = 1;
		}
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (worker_shared[index]->mode != CPU_ACCEL_MODE_LINUX)
				ret = 1;
		}
		printf("mock_reset_failure domain_state=%u domain_result=%d\n",
		       domain_status.state, domain_status.result);
		printf("mock_reset_failure sequence=%llu terminal_workers=%u\n",
		       (unsigned long long)quiesce_sequence_delta,
		       domain_status.terminal_workers);
	}
	if (expected_failure && !mock_quiesce_timeout) {
		__u32 expected_state =
			mock_reset_failure || mock_concurrent_failure ?
			CPU_ACCEL_STATE_ERROR : CPU_ACCEL_STATE_ESCAPED;
		int expected_result =
			mock_reset_failure || mock_concurrent_failure ?
			-EIO : 0;

		if (domain_status.state != expected_state ||
		    domain_status.result != expected_result ||
		    domain_status.terminal_workers != cpu_count ||
		    handle.shared->mode != CPU_ACCEL_MODE_LINUX)
			ret = 1;
	}
	if (mmio_fault && (domain_status.state != CPU_ACCEL_STATE_ERROR ||
			   domain_status.result != -ESRCH ||
			   handle.shared->mode != CPU_ACCEL_MODE_LINUX))
		ret = 1;
	if (admission_failure &&
	    (domain_status.state != CPU_ACCEL_STATE_ERROR ||
	     domain_status.result != -EINVAL ||
	     domain_status.terminal_workers != cpu_count ||
	     handle.shared->mode != CPU_ACCEL_MODE_LINUX ||
	     domain_status.worker_states[admission_fail_worker] !=
	     CPU_ACCEL_STATE_ERROR ||
	     domain_status.worker_results[admission_fail_worker] != -EINVAL))
		ret = 1;
	if (admission_failure)
		printf("admission_worker=%u state=%u result=%d terminal=%u\n",
		       admission_fail_worker, domain_status.state,
		       domain_status.result, domain_status.terminal_workers);
	if (mmio_fault)
		printf("mmio_fault_worker=%u domain_state=%u domain_result=%d\n",
		       mmio_fault_worker, domain_status.state,
		       domain_status.result);

out_stop:
	if (domain_started) {
		(void)cpu_accel_stop(&handle);
		for (unsigned int index = 0; index < cpu_count; index++) {
			if (children[index] > 0) {
				int status;

				(void)waitpid(children[index], &status, 0);
				children[index] = 0;
			}
		}
	}
	if (mock_quiesce_timeout) {
		if (cpu_accel_domain_status(&handle, &domain_status) == 0 &&
		    domain_status.state == CPU_ACCEL_STATE_ERROR &&
		    domain_status.result == -ETIMEDOUT &&
		    domain_status.terminal_workers == cpu_count &&
		    handle.shared->mode == CPU_ACCEL_MODE_LINUX && !ret)
			ret = 0;
		else
			ret = 1;
	} else if (expected_failure) {
		__u32 expected_state =
			mock_reset_failure || mock_concurrent_failure ?
			CPU_ACCEL_STATE_ERROR : CPU_ACCEL_STATE_ESCAPED;
		int expected_result =
			mock_reset_failure || mock_concurrent_failure ?
			-EIO : 0;

		if (cpu_accel_domain_status(&handle, &domain_status) == 0 &&
		    domain_status.state == expected_state &&
		    domain_status.result == expected_result &&
		    domain_status.terminal_workers == cpu_count &&
		    handle.shared->mode == CPU_ACCEL_MODE_LINUX && !ret)
			ret = 0;
		else
			ret = 1;
	}
out_domain:
	if ((mock_device_fail_unmap || mock_device_fail_reset) &&
	    set_mock_provider_fail_op(NULL)) {
		perror("clear SMP mock provider failure");
		ret = 1;
	}
	if ((mock_dma_quiesce || mock_dma_recovery) &&
	    write_mock_provider_u64("mock_provider_dma_busy_delay_ms", 0)) {
		perror("clear SMP mock synthetic DMA busy state");
		ret = 1;
	}
	if (mock_quiesce_timeout &&
	    (write_mock_provider_u64("mock_provider_never_quiesce", 0) ||
	     write_mock_provider_u64("mock_provider_quiesce_timeout_ms", 0))) {
		perror("clear SMP mock provider quiesce timeout");
		ret = 1;
	}
	if (domain_configured && cpu_accel_exit(&handle) < 0) {
		perror("exit SMP accelerator domain");
		ret = 1;
	}
	if (domain_configured && cpu_accel_reset(&handle) < 0) {
		perror("reset SMP accelerator domain");
		ret = 1;
	}
	print_status((struct cpu_accel_shared *)handle.shared, NULL,
		     requested->work_bytes);
	for (unsigned int index = 0; index < queue_count; index++) {
		const struct cpu_accel_spsc_queue *queue =
			queues[index].mapping;
		uint64_t enqueued = __atomic_load_n(&queue->producer.enqueued,
						     __ATOMIC_ACQUIRE);
		uint64_t dequeued = __atomic_load_n(&queue->consumer.dequeued,
						    __ATOMIC_ACQUIRE);
		uint64_t head = __atomic_load_n(&queue->producer.head,
						__ATOMIC_ACQUIRE);
		uint64_t tail = __atomic_load_n(&queue->consumer.tail,
						__ATOMIC_ACQUIRE);

		printf("queue=%u producer=%u consumer=%u capacity=%u ",
		       index, index, index + 1, queue->capacity);
		printf("enqueued=%" PRIu64 " dequeued=%" PRIu64 " ",
		       enqueued, dequeued);
		printf("full_events=%" PRIu64 " empty_events=%" PRIu64 " ",
		       (uint64_t)__atomic_load_n(&queue->producer.full_events,
						 __ATOMIC_ACQUIRE),
		       (uint64_t)__atomic_load_n(&queue->consumer.empty_events,
						 __ATOMIC_ACQUIRE));
		printf("backlog=%" PRIu64 " producer_checksum=%" PRIu64 " ",
		       head - tail,
		       (uint64_t)__atomic_load_n(&queue->producer.checksum,
						 __ATOMIC_ACQUIRE));
		printf("consumer_checksum=%" PRIu64 "\n",
		       (uint64_t)__atomic_load_n(&queue->consumer.checksum,
						 __ATOMIC_ACQUIRE));
		if (!expected_failure &&
		    (enqueued != dequeued || head != tail ||
		     head - tail > queue->capacity ||
		     __atomic_load_n(&queue->producer.checksum,
				     __ATOMIC_ACQUIRE) !=
		     __atomic_load_n(&queue->consumer.checksum,
				     __ATOMIC_ACQUIRE)))
			ret = 1;
	}
	for (unsigned int index = 0; index < cpu_count; index++) {
		const struct cpu_accel_workload_region *region =
			regions[index].mapping;
		const struct cpu_accel_shared *shared =
			worker_shared[index];

		if (!shared)
			continue;

		print_worker_status(index, cpus[index],
				    domain_status.worker_states[index],
				    domain_status.worker_results[index],
				    shared, region, requested->work_bytes);
		if (admission_failure &&
		    index == admission_fail_worker) {
			if (domain_status.worker_states[index] !=
			    CPU_ACCEL_STATE_ERROR ||
			    domain_status.worker_results[index] != -EINVAL ||
			    shared->mode != CPU_ACCEL_MODE_LINUX ||
			    shared->user_escape_count)
				ret = 1;
		} else if (admission_failure &&
			   (shared->mode != CPU_ACCEL_MODE_LINUX ||
			    ((domain_status.worker_states[index] !=
			      CPU_ACCEL_STATE_COMPLETE ||
			      domain_status.worker_results[index]) &&
			     (domain_status.worker_states[index] !=
			      CPU_ACCEL_STATE_ERROR ||
			      domain_status.worker_results[index] !=
			      -ECANCELED)))) {
			ret = 1;
		}
		if (mmio_fault) {
			printf("worker=%u mmio_test_valid=%llu\n",
			       index,
			       (unsigned long long)region->mmio_test_valid);
			printf("worker=%u recovery_state=%u recovery_error=%d\n",
			       index, shared->recovery_state,
			       shared->recovery_error);
		}
		if (mock_device &&
		    requested->workload == CPU_ACCEL_WORKLOAD_USER_OSLAT &&
			    !expected_failure && !admission_failure &&
		    (region->mmio_test_valid != 1 ||
		     region->mmio_store_value != 0x1234567890abcdefULL ||
		     region->mmio_load_value !=
		     region->mmio_store_value)) {
			fprintf(stderr,
				"SMP mock device MMIO access failed for worker %u\n",
				index);
			ret = 1;
		}
		if (mmio_fault) {
			if (index == mmio_fault_worker) {
				if (domain_status.worker_states[index] !=
				    CPU_ACCEL_STATE_ERROR ||
				    domain_status.worker_results[index] != -ESRCH ||
				    shared->recovery_state !=
				    CPU_ACCEL_RECOVERY_FAILED ||
				    shared->recovery_error != -ESRCH ||
				    shared->context_switches ||
				    shared->migration_detected ||
				    shared->user_escape_count)
					ret = 1;
			} else if (domain_status.worker_states[index] !=
				   CPU_ACCEL_STATE_COMPLETE ||
				   domain_status.worker_results[index] ||
				   region->completion_sequence != 1 ||
				   shared->context_switches ||
				   shared->migration_detected ||
				   shared->user_escape_count) {
				ret = 1;
			}
		} else if (expected_failure) {
			if (index == fail_worker) {
				if (domain_status.worker_states[index] !=
				    CPU_ACCEL_STATE_ESCAPED ||
				    domain_status.worker_results[index] ||
				    shared->context_switches ||
				    shared->migration_detected ||
				    shared->user_escape_count != 1)
					ret = 1;
			} else if (domain_status.worker_states[index] !=
				   CPU_ACCEL_STATE_COMPLETE ||
				   domain_status.worker_results[index] ||
				   !region->samples_produced ||
				   region->completion_sequence != 1 ||
				   shared->context_switches ||
				   shared->migration_detected ||
				   shared->user_escape_count) {
				ret = 1;
			}
		} else if (!admission_failure &&
			   (domain_status.worker_states[index] !=
			    CPU_ACCEL_STATE_COMPLETE ||
			    domain_status.worker_results[index] ||
			    !region->samples_produced ||
			    region->completion_sequence != 1 ||
			    shared->context_switches ||
			    shared->migration_detected ||
			    shared->user_escape_count)) {
			ret = 1;
		}
	}
	if ((!expected_failure && !mmio_fault && !admission_failure &&
	     !mock_device_fail_unmap &&
	     domain_status.state != CPU_ACCEL_STATE_COMPLETE) ||
	    handle.shared->mode != CPU_ACCEL_MODE_LINUX)
		ret = 1;
out_regions:
	for (unsigned int index = 0; index < cpu_count; index++) {
		if (worker_shared[index] && worker_shared[index] != MAP_FAILED)
			munmap(worker_shared[index], CPU_ACCEL_MAP_SIZE);
		struct cpu_accel_region_info region_info = {
			.region_id = regions[index].create.region_id,
		};

		if (regions[index].mapping && regions[index].mapping != MAP_FAILED)
			munmap(regions[index].mapping,
			       regions[index].create.size_bytes);
		if (regions[index].create.region_id) {
			struct cpu_accel_region_ref destroy_ref = {
				.region_id = regions[index].create.region_id,
			};

			if (cpu_accel_region_get_info(&handle, &region_info) == 0 &&
			    region_info.state == CPU_ACCEL_REGION_ATTACHED) {
				struct cpu_accel_region_ref detach_ref = {
					.region_id = region_info.region_id,
					.epoch = region_info.epoch,
				};

				(void)cpu_accel_region_detach(&handle,
							      &detach_ref);
				(void)cpu_accel_region_get_info(&handle,
								&region_info);
			}
			destroy_ref.epoch = region_info.epoch;
			if (cpu_accel_region_destroy(&handle, &destroy_ref) < 0) {
				perror("destroy SMP workload region");
				ret = 1;
			}
		}
	}
	for (unsigned int index = 0; index < queue_count; index++) {
		struct cpu_accel_region_info region_info = {
			.region_id = queues[index].create.region_id,
		};

		if (queues[index].mapping && queues[index].mapping != MAP_FAILED)
			munmap(queues[index].mapping,
			       queues[index].create.size_bytes);
		if (!queues[index].create.region_id)
			continue;
		if (cpu_accel_region_get_info(&handle, &region_info) == 0 &&
		    region_info.state == CPU_ACCEL_REGION_ATTACHED) {
			struct cpu_accel_region_ref detach_ref = {
				.region_id = region_info.region_id,
				.epoch = region_info.epoch,
			};

			(void)cpu_accel_region_detach(&handle, &detach_ref);
			(void)cpu_accel_region_get_info(&handle, &region_info);
		}
		if (queues[index].create.region_id) {
			struct cpu_accel_region_ref destroy_ref = {
				.region_id = queues[index].create.region_id,
				.epoch = region_info.epoch,
			};

			if (cpu_accel_region_destroy(&handle, &destroy_ref) < 0) {
				perror("destroy SMP SPSC queue region");
				ret = 1;
			}
		}
	}
out_close:
	cpu_accel_close(&handle);
	return ret;
}

static int run_workload(const char *program, int argc, char **argv)
{
	struct cpu_accel_config config = {
		.cpu = 1,
		.flags = CPU_ACCEL_FLAG_IRQS_OFF,
		.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP,
		.duration_ns = CPU_ACCEL_DEFAULT_DURATION_NS,
		.period_ns = CPU_ACCEL_DEFAULT_PERIOD_NS,
	};
	struct sigaction action = {
		.sa_handler = handle_signal,
	};
	struct cpu_accel_handle handle;
	uint64_t value;
	uint64_t escape_after_ms = 0;
	uint64_t escape_attempts = 1;
		uint64_t queue_capacity = 64;
	const char *reclaim_file = NULL;
	const char *worker_cgroup = NULL;
	unsigned int smp_cpus[CPU_ACCEL_MAX_WORKERS];
	unsigned int smp_cpu_count = 0;
	unsigned int smp_fail_worker = UINT_MAX;
	unsigned int smp_mmio_fault_worker = UINT_MAX;
	unsigned int smp_admission_fail_worker = UINT_MAX;
	uint64_t smp_join_delay_ms = 0;
	unsigned int timeout_ms;
	bool cpu_selected = false;
	bool mock_device = false;
	bool mock_device_perf = false;
	bool mock_device_fail_unmap = false;
	bool mock_device_fail_reset = false;
	unsigned int mock_device_dma_busy_delay_ms = 0;
	unsigned int mock_device_quiesce_timeout_ms = 0;
	int persistent = 0;
	int require_quiescent = 0;
	int quarantine_irqs = 0;
	int ret;

	sigemptyset(&action.sa_mask);
	if (sigaction(SIGINT, &action, NULL) < 0 ||
	    sigaction(SIGTERM, &action, NULL) < 0) {
		perror("sigaction");
		return 1;
	}

	for (int index = 0; index < argc; index++) {
		if (!strcmp(argv[index], "--cpu") && index + 1 < argc) {
			if (parse_u64(argv[++index], &value) || value > UINT_MAX) {
				fprintf(stderr, "%s: invalid CPU\n", program);
				return 2;
			}
			config.cpu = value;
			cpu_selected = true;
		} else if (!strcmp(argv[index], "--cpus") &&
			   index + 1 < argc) {
			if (parse_cpu_list(argv[++index], smp_cpus,
					   &smp_cpu_count)) {
				fprintf(stderr, "%s: invalid CPU list\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--smp-fail-worker") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value >= CPU_ACCEL_MAX_WORKERS) {
				fprintf(stderr, "%s: invalid SMP failure worker\n",
					program);
				return 2;
			}
			smp_fail_worker = value;
		} else if (!strcmp(argv[index], "--smp-mmio-fault-worker") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value >= CPU_ACCEL_MAX_WORKERS) {
				fprintf(stderr,
					"%s: invalid SMP MMIO fault worker\n",
					program);
				return 2;
			}
			smp_mmio_fault_worker = value;
		} else if (!strcmp(argv[index], "--smp-admission-fail-worker") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value >= CPU_ACCEL_MAX_WORKERS) {
				fprintf(stderr,
					"%s: invalid SMP admission failure worker\n",
					program);
				return 2;
			}
			smp_admission_fail_worker = value;
		} else if (!strcmp(argv[index], "--smp-join-delay-ms") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value > CPU_ACCEL_MAX_DURATION_NS / 1000000ULL) {
				fprintf(stderr, "%s: invalid SMP join delay\n",
					program);
				return 2;
			}
			smp_join_delay_ms = value;
		} else if (!strcmp(argv[index], "--queue-capacity") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    !cpu_accel_spsc_capacity_valid(value)) {
				fprintf(stderr, "%s: invalid queue capacity\n",
					program);
				return 2;
			}
			queue_capacity = value;
		} else if (!strcmp(argv[index], "--mock-device")) {
			mock_device = true;
			} else if (!strcmp(argv[index], "--mock-device-perf")) {
				mock_device = true;
				mock_device_perf = true;
		} else if (!strcmp(argv[index], "--mock-device-fail-unmap")) {
			mock_device = true;
			mock_device_fail_unmap = true;
		} else if (!strcmp(argv[index],
				   "--mock-device-fail-reset")) {
			mock_device = true;
			mock_device_fail_reset = true;
		} else if (!strcmp(argv[index],
				   "--mock-device-dma-busy-delay-ms") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) || !value ||
			    value > CPU_ACCEL_MAX_MOCK_DMA_BUSY_DELAY_MS) {
				fprintf(stderr,
					"%s: invalid mock device DMA busy delay\n",
					program);
				return 2;
			}
			mock_device = true;
			mock_device_dma_busy_delay_ms = value;
		} else if (!strcmp(argv[index],
				   "--mock-device-quiesce-timeout-ms") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) || !value ||
			    value > CPU_ACCEL_MAX_MOCK_QUIESCE_TIMEOUT_MS) {
				fprintf(stderr,
					"%s: invalid mock device quiesce timeout\n",
					program);
				return 2;
			}
			mock_device = true;
			mock_device_quiesce_timeout_ms = value;
		} else if (!strcmp(argv[index], "--duration-ms") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value > CPU_ACCEL_MAX_DURATION_NS / 1000000ULL) {
				fprintf(stderr, "%s: invalid duration\n", program);
				return 2;
			}
			config.duration_ns = value * 1000000ULL;
		} else if (!strcmp(argv[index], "--period-us") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) || !value ||
			    value > UINT64_MAX / 1000ULL) {
				fprintf(stderr, "%s: invalid period\n", program);
				return 2;
			}
			config.period_ns = value * 1000ULL;
		} else if (!strcmp(argv[index], "--workload") &&
			   index + 1 < argc) {
			const char *workload = argv[++index];

			if (!strcmp(workload, "timestamp"))
				config.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP;
			else if (!strcmp(workload, "memmove"))
				config.workload = CPU_ACCEL_WORKLOAD_MEMMOVE;
			else if (!strcmp(workload, "user-region"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_REGION;
			else if (!strcmp(workload, "user-cyclictest"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_CYCLICTEST;
			else if (!strcmp(workload, "user-hang"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_HANG;
			else if (!strcmp(workload, "user-reclaim"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_RECLAIM;
			else if (!strcmp(workload, "user-death"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_DEATH;
			else if (!strcmp(workload, "user-oslat"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_OSLAT;
			else if (!strcmp(workload, "user-pipeline"))
				config.workload = CPU_ACCEL_WORKLOAD_USER_PIPELINE;
			else {
				fprintf(stderr, "%s: invalid workload\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--work-bytes") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &value) ||
			    value > CPU_ACCEL_MAX_WORK_BYTES) {
				fprintf(stderr, "%s: invalid work size\n", program);
				return 2;
			}
			config.work_bytes = value;
		} else if (!strcmp(argv[index], "--test-reclaim-file") &&
			   index + 1 < argc) {
			reclaim_file = argv[++index];
			if (!*reclaim_file || !strcmp(reclaim_file, "-")) {
				fprintf(stderr, "%s: invalid reclaim file path\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--worker-cgroup") &&
			   index + 1 < argc) {
			worker_cgroup = argv[++index];
			if (!*worker_cgroup) {
				fprintf(stderr, "%s: invalid worker cgroup path\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--escape-after-ms") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &escape_after_ms) ||
			    escape_after_ms > CPU_ACCEL_MAX_DURATION_NS / 1000000ULL) {
				fprintf(stderr, "%s: invalid escape delay\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--escape-retries") &&
			   index + 1 < argc) {
			if (parse_u64(argv[++index], &escape_attempts) ||
			    !escape_attempts || escape_attempts > 16) {
				fprintf(stderr, "%s: invalid escape retry count\n", program);
				return 2;
			}
		} else if (!strcmp(argv[index], "--persistent")) {
			persistent = 1;
		} else if (!strcmp(argv[index], "--require-quiescent")) {
			require_quiescent = 1;
		} else if (!strcmp(argv[index], "--quarantine-irqs")) {
			quarantine_irqs = 1;
		} else {
			usage(stderr, program);
			return 2;
		}
	}
	if (persistent)
		config.flags |= CPU_ACCEL_FLAG_PERSISTENT;
	if (require_quiescent)
		config.flags |= CPU_ACCEL_FLAG_REQUIRE_QUIESCENT;
	if (quarantine_irqs)
		config.flags |= CPU_ACCEL_FLAG_IRQ_QUARANTINE;
	if (smp_cpu_count) {
		if (cpu_selected ||
		    (config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT &&
		     config.workload != CPU_ACCEL_WORKLOAD_USER_PIPELINE) ||
		    worker_cgroup || escape_after_ms) {
			fprintf(stderr,
				"%s: --cpus requires user-oslat or user-pipeline without the single-CPU or escape options\n",
				program);
			return 2;
		}
		if (smp_fail_worker != UINT_MAX &&
		    (smp_cpu_count < 2 || smp_fail_worker >= smp_cpu_count)) {
			fprintf(stderr,
				"%s: --smp-fail-worker requires a multi-CPU domain containing that worker\n",
				program);
			return 2;
		}
		if (smp_mmio_fault_worker != UINT_MAX &&
		    (!mock_device || mock_device_fail_unmap ||
		     mock_device_fail_reset || smp_fail_worker != UINT_MAX ||
		     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		     smp_cpu_count < 2 ||
		     smp_mmio_fault_worker >= smp_cpu_count)) {
			fprintf(stderr,
				"%s: --smp-mmio-fault-worker requires a multi-CPU user-oslat mock-MMIO domain\n",
				program);
			return 2;
		}
		if (smp_admission_fail_worker != UINT_MAX &&
		    (!mock_device || mock_device_fail_unmap ||
		     mock_device_fail_reset ||
		     smp_fail_worker != UINT_MAX || smp_mmio_fault_worker != UINT_MAX ||
		     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		     smp_cpu_count < 2 ||
		     smp_admission_fail_worker >= smp_cpu_count)) {
			fprintf(stderr,
				"%s: --smp-admission-fail-worker requires a multi-CPU user-oslat mock-MMIO domain\n",
				program);
			return 2;
		}
		if (mock_device_fail_reset &&
		    (!mock_device || mock_device_fail_unmap ||
		     mock_device_dma_busy_delay_ms ||
		     mock_device_quiesce_timeout_ms ||
		     smp_fail_worker == UINT_MAX ||
		     smp_mmio_fault_worker != UINT_MAX ||
		     smp_admission_fail_worker != UINT_MAX ||
		     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		     smp_cpu_count != 2)) {
			fprintf(stderr,
				"%s: --mock-device-fail-reset requires a failed two-CPU user-oslat mock-MMIO domain\n",
				program);
			return 2;
		}
		if (mock_device_fail_unmap && smp_fail_worker != UINT_MAX &&
		    !mock_device_dma_busy_delay_ms) {
			fprintf(stderr,
				"%s: concurrent DMA-unmap failure requires --mock-device-dma-busy-delay-ms\n",
				program);
			return 2;
		}
		if (mock_device_dma_busy_delay_ms &&
		    (!mock_device ||
		     (mock_device_fail_unmap && smp_fail_worker == UINT_MAX) ||
		     mock_device_fail_reset ||
		     smp_mmio_fault_worker != UINT_MAX ||
		     smp_admission_fail_worker != UINT_MAX ||
		     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		     smp_cpu_count != 2)) {
			fprintf(stderr,
				"%s: --mock-device-dma-busy-delay-ms requires a two-CPU user-oslat mock-MMIO domain\n",
				program);
			return 2;
		}
		if (mock_device_quiesce_timeout_ms &&
		    (!mock_device || mock_device_fail_unmap ||
		     mock_device_fail_reset ||
		     mock_device_dma_busy_delay_ms ||
		     smp_fail_worker == UINT_MAX ||
		     smp_mmio_fault_worker != UINT_MAX ||
		     smp_admission_fail_worker != UINT_MAX ||
		     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		     smp_cpu_count != 2)) {
			fprintf(stderr,
				"%s: --mock-device-quiesce-timeout-ms requires a failed two-CPU user-oslat mock-MMIO domain\n",
				program);
			return 2;
		}
			if (mock_device_perf &&
			    (!mock_device || mock_device_fail_unmap ||
			     mock_device_fail_reset ||
			     mock_device_dma_busy_delay_ms ||
			     mock_device_quiesce_timeout_ms ||
			     smp_fail_worker != UINT_MAX ||
			     smp_mmio_fault_worker != UINT_MAX ||
			     smp_admission_fail_worker != UINT_MAX ||
			     config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT ||
			     smp_cpu_count != 4)) {
				fprintf(stderr,
					"%s: --mock-device-perf requires a healthy four-CPU user-oslat domain\n",
					program);
				return 2;
			}
		return run_smp_user_workload(&config, smp_cpus,
					     smp_cpu_count,
					     smp_fail_worker,
					     smp_mmio_fault_worker,
					     smp_admission_fail_worker,
					     queue_capacity,
					     smp_join_delay_ms,
					     mock_device,
						     mock_device_perf,
					     mock_device_fail_unmap,
					     mock_device_fail_reset,
					     mock_device_dma_busy_delay_ms,
					     mock_device_quiesce_timeout_ms);
	}
	if (mock_device) {
		fprintf(stderr,
			"%s: --mock-device requires --cpus with a user workload\n",
			program);
		return 2;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_PIPELINE) {
		fprintf(stderr,
			"%s: user-pipeline requires --cpus with at least two CPUs\n",
			program);
		return 2;
	}
		if (queue_capacity != 64) {
			fprintf(stderr,
				"%s: --queue-capacity requires user-pipeline with --cpus\n",
				program);
			return 2;
		}
		if (smp_join_delay_ms) {
			fprintf(stderr,
				"%s: --smp-join-delay-ms requires --cpus\n",
				program);
			return 2;
		}
	if (escape_after_ms && config.workload != CPU_ACCEL_WORKLOAD_USER_CYCLICTEST &&
	    config.workload != CPU_ACCEL_WORKLOAD_USER_HANG &&
	    config.workload != CPU_ACCEL_WORKLOAD_USER_RECLAIM &&
	    config.workload != CPU_ACCEL_WORKLOAD_USER_DEATH &&
	    config.workload != CPU_ACCEL_WORKLOAD_USER_OSLAT) {
		fprintf(stderr,
			"%s: --escape-after-ms requires a user workload\n",
			program);
		return 2;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM && !reclaim_file) {
		fprintf(stderr,
			"%s: user-reclaim requires --test-reclaim-file\n",
			program);
		return 2;
	}
	if (config.workload != CPU_ACCEL_WORKLOAD_USER_RECLAIM && reclaim_file) {
		fprintf(stderr,
			"%s: --test-reclaim-file requires user-reclaim\n", program);
		return 2;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION &&
	    !config.work_bytes) {
		fprintf(stderr, "%s: user-region requires --work-bytes\n", program);
		return 2;
	}
	if (config.workload != CPU_ACCEL_WORKLOAD_USER_REGION && config.work_bytes &&
	    config.workload != CPU_ACCEL_WORKLOAD_MEMMOVE) {
		fprintf(stderr, "%s: --work-bytes requires memmove or user-region\n",
			program);
		return 2;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_MEMMOVE &&
	    config.work_bytes > CPU_ACCEL_MAX_MEMMOVE_WORK_BYTES) {
		fprintf(stderr, "%s: memmove work size exceeds %llu bytes\n",
			program,
			(unsigned long long)CPU_ACCEL_MAX_MEMMOVE_WORK_BYTES);
		return 2;
	}
	if (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION ||
	    config.workload == CPU_ACCEL_WORKLOAD_USER_CYCLICTEST ||
	    config.workload == CPU_ACCEL_WORKLOAD_USER_HANG ||
	    config.workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM ||
	    config.workload == CPU_ACCEL_WORKLOAD_USER_DEATH ||
	    config.workload == CPU_ACCEL_WORKLOAD_USER_OSLAT)
		return run_user_workload(&config, escape_after_ms, escape_attempts,
					 reclaim_file, worker_cgroup);
	if (worker_cgroup) {
		fprintf(stderr, "%s: --worker-cgroup requires a user workload\n",
			program);
		return 2;
	}

	timeout_ms = (unsigned int)(config.duration_ns / 1000000ULL) + 1000;
	if (pin_control_cpu() < 0) {
		perror("pin control process to CPU 0");
		return 1;
	}
	if (cpu_accel_open(&handle) < 0) {
		perror("open /dev/cpu_accel");
		return 1;
	}
	ret = cpu_accel_configure(&handle, &config);
	if (ret < 0) {
		perror("configure");
		cpu_accel_close(&handle);
		return 1;
	}
	ret = cpu_accel_start(&handle);
	if (ret < 0) {
		perror("start");
		cpu_accel_close(&handle);
		return 1;
	}

	ret = cpu_accel_wait(&handle, timeout_ms);
	if (ret < 0 && (errno == ETIMEDOUT ||
			(errno == EINTR && interrupted))) {
		(void)cpu_accel_stop(&handle);
		ret = cpu_accel_wait(&handle, 1000);
	}
	if (cpu_accel_exit(&handle) < 0) {
		if (!ret)
			ret = -1;
		perror("exit");
	}
	if (ret < 0 && !interrupted)
		perror("wait");
	print_status((struct cpu_accel_shared *)handle.shared, NULL,
		     config.work_bytes);
	cpu_accel_close(&handle);
	return ret < 0 && !interrupted ? 1 : 0;
}

int main(int argc, char **argv)
{
	struct cpu_accel_handle handle;
	int ret = 0;

	if (argc < 2) {
		usage(stderr, argv[0]);
		return 2;
	}
	if (!strcmp(argv[1], "--cpu-accel-user-worker"))
		return run_user_worker(argc, argv);
	if (!strcmp(argv[1], "--cpu-accel-smp-user-worker"))
		return run_smp_user_worker(argc, argv);
	if (!strcmp(argv[1], "run"))
		return run_workload(argv[0], argc - 2, argv + 2);
	if (strcmp(argv[1], "exit") && strcmp(argv[1], "stop") &&
	    strcmp(argv[1], "status") &&
	    strcmp(argv[1], "reset")) {
		usage(stderr, argv[0]);
		return 2;
	}

	if (!strcmp(argv[1], "status")) {
		if (cpu_accel_open(&handle) < 0) {
			perror("open /dev/cpu_accel");
			return 1;
		}
	} else {
		if (cpu_accel_open_control(&handle) < 0) {
			perror("open /dev/cpu_accel");
			return 1;
		}
	}
	if (!strcmp(argv[1], "exit")) {
		ret = cpu_accel_exit(&handle);
		if (ret < 0)
			perror("exit");
	} else if (!strcmp(argv[1], "stop")) {
		ret = cpu_accel_stop(&handle);
		if (ret < 0)
			perror("stop");
	} else if (!strcmp(argv[1], "reset")) {
		ret = cpu_accel_reset(&handle);
		if (ret < 0)
			perror("reset");
	} else {
		print_status((struct cpu_accel_shared *)handle.shared, NULL, 0);
	}
	cpu_accel_close(&handle);
	return ret < 0 ? 1 : 0;
}
