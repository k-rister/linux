// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/iommufd.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irq_accel.h>
#include <linux/kernel_stat.h>
#include <linux/kprobes.h>
#include <linux/kthread.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/preempt.h>
#include <linux/processor.h>
#include <linux/ptrace.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/topology.h>
#include <linux/vfio.h>
#include <linux/xarray.h>
#include <trace/events/cpu_accel.h>
#include <trace/events/sched.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include <uapi/linux/cpu_accel.h>

#ifdef CONFIG_X86
#include <asm/apic.h>
#include <asm/cpu_accel.h>
#include <asm/hardirq.h>
#include <asm/irq_vectors.h>
#include <asm/nmi.h>
#include <asm/processor-flags.h>
#include <asm/ptrace.h>
#include <asm/segment.h>
#include <asm/vsyscall.h>
#include <xen/xen.h>
#endif

#include <trace/events/workqueue.h>

struct cpu_accel_observation {
	u64 lifecycle_entry_ns;
	u64 irq_entry;
	u64 softirq_entry;
	u64 timer_softirq_entry;
	u64 hrtimer_softirq_entry;
	u64 rcu_softirq_entry;
	u64 sched_softirq_entry;
	u64 context_switches_entry;
	u64 arch_irq_entry;
	u64 arch_ipi_entry;
	u64 arch_tlb_entry;
	u64 arch_tlb_shootdown_targets_entry;
	u64 arch_reschedule_deferred_entry;
	u64 arch_call_function_deferred_entry;
	u64 arch_nmi_entry;
	u64 arch_mce_exception_entry;
	u64 arch_mce_poll_entry;
	u64 need_resched_samples;
	u32 need_resched_entry;
	u32 softirq_pending_entry;
	u32 preempt_count_entry;
	u32 cpu;
};

typedef void (*cpu_accel_entry_fn)(void *data);

#ifdef CONFIG_X86_LOCAL_APIC
static void cpu_accel_arch_stop_direct(void *data, unsigned int stop_flags);
#endif
#ifdef CONFIG_X86
static void cpu_accel_owner_death(void *data, struct task_struct *task,
				  bool group_dead);
static void cpu_accel_owner_exit_early(void *data, struct task_struct *task);
#endif

static bool cpu_accel_state_terminal(u32 state);

static bool cpu_accel_user_workload(u32 workload)
{
	return workload == CPU_ACCEL_WORKLOAD_USER_REGION ||
		workload == CPU_ACCEL_WORKLOAD_USER_CYCLICTEST ||
		workload == CPU_ACCEL_WORKLOAD_USER_HANG ||
		workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM ||
		workload == CPU_ACCEL_WORKLOAD_USER_DEATH ||
		workload == CPU_ACCEL_WORKLOAD_USER_OSLAT ||
		workload == CPU_ACCEL_WORKLOAD_USER_PIPELINE;
}

/*
 * The user-death workload is a test-only stand-in for a fatal #MC killing the
 * owner.  It runs in a normal, interruptible and preemptible context (rather
 * than the low-latency preempt/irq-disabled one) so that a SIGKILL can reach
 * it and its syscall/exit paths stay legal; only driver ownership is set up.
 */
static bool cpu_accel_user_death_safe(u32 workload)
{
	return workload == CPU_ACCEL_WORKLOAD_USER_DEATH;
}

#ifdef CONFIG_X86
static int cpu_accel_arch_enter(unsigned int cpu, cpu_accel_entry_fn entry,
				void *data)
{
#ifdef CONFIG_X86_LOCAL_APIC
	return x86_cpu_accel_direct_enter(cpu, entry,
					  cpu_accel_arch_stop_direct, data);
#else
	return smp_call_function_single(cpu, entry, data, 1);
#endif
}

static u32 cpu_accel_backend_id(void)
{
#ifdef CONFIG_X86_LOCAL_APIC
	return CPU_ACCEL_BACKEND_X86_DIRECT_APIC;
#else
	return CPU_ACCEL_BACKEND_X86_STAGED_IPI;
#endif
}

static u32 cpu_accel_backend_id_for_workload(u32 workload)
{
	if (cpu_accel_user_workload(workload))
		return CPU_ACCEL_BACKEND_X86_RING3;

#ifdef CONFIG_X86_LOCAL_APIC
	return CPU_ACCEL_BACKEND_X86_DIRECT_APIC;
#else
	return CPU_ACCEL_BACKEND_X86_STAGED_IPI;
#endif
}

static u32 cpu_accel_backend_flags_for_workload(u32 workload)
{
#ifdef CONFIG_X86_LOCAL_APIC
	u32 flags = CPU_ACCEL_BACKEND_FLAG_RESCHEDULE_DEFER |
		CPU_ACCEL_BACKEND_FLAG_CALL_FUNCTION_DEFER;

	if (cpu_accel_user_workload(workload))
		flags |= CPU_ACCEL_BACKEND_FLAG_USER_ESCAPE;
	return flags;
#else
	(void)workload;
#endif
	return 0;
}
#else
static int cpu_accel_arch_enter(unsigned int cpu, cpu_accel_entry_fn entry,
				void *data)
{
	return smp_call_function_single(cpu, entry, data, 1);
}

static u32 cpu_accel_backend_id(void)
{
	return CPU_ACCEL_BACKEND_GENERIC_SMP;
}

static u32 cpu_accel_backend_id_for_workload(u32 workload)
{
	(void)workload;
	return CPU_ACCEL_BACKEND_GENERIC_SMP;
}

static u32 cpu_accel_backend_flags_for_workload(u32 workload)
{
	(void)workload;
	return 0;
}
#endif

#ifdef CONFIG_X86
static u64 cpu_accel_arch_irq_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);
	u64 count = 0;

	for (unsigned int index = 0; index < IRQ_COUNT_MAX; index++)
		count += READ_ONCE(stats->counts[index]);

	return count;
}

static u64 cpu_accel_arch_ipi_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);

	return READ_ONCE(stats->counts[IRQ_COUNT_RESCHEDULE]) +
		READ_ONCE(stats->counts[IRQ_COUNT_CALL_FUNCTION]);
}

static u64 cpu_accel_arch_tlb_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);

	return READ_ONCE(stats->counts[IRQ_COUNT_TLB]);
}

static u64 cpu_accel_arch_nmi_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);

	return READ_ONCE(stats->counts[IRQ_COUNT_NMI]);
}

#ifdef CONFIG_X86_MCE
static u64 cpu_accel_arch_mce_exception_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);

	return READ_ONCE(stats->counts[IRQ_COUNT_MCE_EXCEPTION]);
}

static u64 cpu_accel_arch_mce_poll_count(unsigned int cpu)
{
	const irq_cpustat_t *stats = per_cpu_ptr(&irq_stat, cpu);

	return READ_ONCE(stats->counts[IRQ_COUNT_MCE_POLL]);
}
#else
static u64 cpu_accel_arch_mce_exception_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_mce_poll_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}
#endif

static u64 cpu_accel_arch_tlb_shootdown_targets(unsigned int cpu)
{
	return x86_cpu_accel_tlb_shootdown_targets(cpu);
}

static u64 cpu_accel_arch_reschedule_deferred(unsigned int cpu)
{
	return x86_cpu_accel_reschedule_deferred(cpu);
}

static u64 cpu_accel_arch_call_function_deferred(unsigned int cpu)
{
	return x86_cpu_accel_call_function_deferred(cpu);
}

static bool cpu_accel_arch_counters_valid(void)
{
#ifdef CONFIG_X86_MCE
	return true;
#else
	return false;
#endif
}
#else
static u64 cpu_accel_arch_irq_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_ipi_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_tlb_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_nmi_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_mce_exception_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_mce_poll_count(unsigned int cpu)
{
	(void)cpu;
	return U64_MAX;
}

static u64 cpu_accel_arch_tlb_shootdown_targets(unsigned int cpu)
{
	(void)cpu;
	return 0;
}

static u64 cpu_accel_arch_reschedule_deferred(unsigned int cpu)
{
	(void)cpu;
	return 0;
}

static u64 cpu_accel_arch_call_function_deferred(unsigned int cpu)
{
	(void)cpu;
	return 0;
}

static bool cpu_accel_arch_counters_valid(void)
{
	return false;
}
#endif

static u64 cpu_accel_counter_delta(u64 end, u64 start)
{
	return end >= start ? end - start : 0;
}

#define CPU_ACCEL_MAX_REGIONS		64U
#define CPU_ACCEL_DEVICE_MOCK_IOVA_START	(1ULL << 30)
#define CPU_ACCEL_DEVICE_MOCK_IOVA_END	((1ULL << 40) - 1)
#define CPU_ACCEL_DEVICE_MOCK_MMIO_SIZE	PAGE_SIZE
#define CPU_ACCEL_DEVICE_MOCK_MMIO_TOKEN_BASE	BIT_ULL(62)
#define CPU_ACCEL_VFIO_PIN_CHUNK		64U

struct cpu_accel_region_vma {
	struct cpu_accel_region *region;
	bool manager;
};

struct cpu_accel_region {
	void *address;
	size_t bytes;
	u64 epoch;
	u64 token;
	struct cpu_accel_region_vma manager_vma;
	struct cpu_accel_region_vma owner_vma;
	u32 permissions;
	u32 type;
	atomic_t manager_mappings;
	atomic_t owner_mappings;
	int numa_node;
	u8 state;
	bool attached;
};

struct cpu_accel_device_mapping {
	u64 iova;
	u64 size_bytes;
	u64 mmap_token;
	u32 mapping_id;
	u32 mapping_type;
	u32 mapping_state;
	u32 direction;
	u32 region_id;
	u32 bar_index;
	u32 worker_index;
	bool present;
	bool live;
	void *provider_private;
};

struct cpu_accel_device;
struct vm_area_struct;

struct cpu_accel_provider_ops {
	int (*validate_attach)(struct cpu_accel_device *dev,
			       const struct cpu_accel_device_attach *attach);
	int (*fill_capabilities)(struct cpu_accel_device *dev,
				 struct cpu_accel_device_capabilities *capabilities);
	u32 (*dma_supported_directions)(struct cpu_accel_device *dev);
	int (*map_dma)(struct cpu_accel_device *dev,
		       const struct cpu_accel_region *region,
		       const struct cpu_accel_device_dma_map *map,
		       struct cpu_accel_device_mapping *mapping);
	int (*unmap_dma)(struct cpu_accel_device *dev,
			 const struct cpu_accel_device_mapping *mapping);
	int (*map_mmio)(struct cpu_accel_device *dev,
			const struct cpu_accel_device_mmio_map *map,
			struct cpu_accel_device_mapping *mapping);
	int (*unmap_mmio)(struct cpu_accel_device *dev,
			  struct cpu_accel_device_mapping *mapping);
	int (*mmap_mmio)(struct cpu_accel_device *dev,
			 const struct cpu_accel_device_mapping *mapping,
			 struct vm_area_struct *vma);
	int (*validate_interrupt_affinity)(struct cpu_accel_device *dev);
	int (*signal_event)(struct cpu_accel_device *dev);
	int (*mask_interrupts)(struct cpu_accel_device *dev);
	int (*unmask_interrupts)(struct cpu_accel_device *dev);
	int (*begin_quiesce)(struct cpu_accel_device *dev);
	int (*end_quiesce)(struct cpu_accel_device *dev);
	int (*reset)(struct cpu_accel_device *dev);
	int (*release)(struct cpu_accel_device *dev);
};

struct cpu_accel_device_attachment {
	struct cpu_accel_device_mapping mappings[
		CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS +
		CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS];
	u64 epoch;
	u64 attach_ns;
	u64 prepare_ns;
	u64 active_ns;
	u64 terminal_ns;
	u32 provider;
	u32 state;
	int result;
	const struct cpu_accel_provider_ops *ops;
	void *provider_private;
	bool attached;
};

struct cpu_accel_vfio_iommufd_state {
	struct file *device_file;
	struct vfio_device *vdev;
	struct iommufd_ctx *ictx;
	bool admission_only;
};

struct cpu_accel_mock_provider_state {
	struct file *iommufd_file;
	struct file *device_file;
};

static DEFINE_XARRAY(cpu_accel_vfio_iommufd_devices);
static DEFINE_MUTEX(cpu_accel_vfio_iommufd_lock);

#define CPU_ACCEL_VFIO_ADMISSION_ONLY_AMD_DEVICE	0x148a

struct cpu_accel_user_image {
	struct task_struct *task;
	struct mm_struct *mm;
	struct page **pages;
	unsigned int nr_pages;
	unsigned int pinned_pages;
	unsigned long entry_ip;
	unsigned long stack_top;
	unsigned long stack_bytes;
	unsigned long image_start;
	unsigned long image_bytes;
	unsigned long arg;
	unsigned long escape_ip;
#ifdef CONFIG_X86
	struct pt_regs return_regs;
#endif
	bool mm_locked;
	bool active;
	bool owner_active;
};

struct cpu_accel_worker {
	struct cpu_accel_device *dev;
	struct completion lifecycle_done;
	struct completion activation_done;
	struct task_struct *lifecycle_thread;
	struct timer_list watchdog_timer;
	struct timer_list stop_escalation_timer;
	struct work_struct owner_death_work;
	struct irq_accel_quarantine *irq_quarantine;
	struct cpu_accel_shared *shared;
	wait_queue_head_t *poll_wait;
	struct cpu_accel_config config;
	atomic_t enter_requested;
	atomic_t stop_requested;
	atomic_t watchdog_fired;
	atomic_t user_escape_requested;
	atomic_t user_escape_seen;
	atomic_t running;
	atomic64_t workqueue_queued;
	atomic64_t workqueue_executed;
	atomic64_t user_escape_count;
	atomic64_t user_stop_exit_tlb_targets;
	atomic_t user_stop_exit_done;
	struct cpu_accel_region work_region;
	struct cpu_accel_region *workload_region;
	struct cpu_accel_region *input_queue_region;
	struct cpu_accel_region *output_queue_region;
	unsigned int index;
	unsigned int irq_quarantined;
	unsigned int irq_quarantine_blockers;
	u64 mmap_token;
	int lifecycle_ret;
	u32 lifecycle_final_state;
	bool workqueue_reserved;
	bool work_region_allocated;
	bool joined;
	bool terminal;
	struct cpu_accel_user_image user_image;
	struct cpu_accel_observation user_observation;
};

struct cpu_accel_device {
	struct miscdevice misc;
	/* Serializes control-plane state transitions. */
	struct mutex lock;
	/* Protects the region table independently of VMA mmap locks. */
	struct mutex region_lock;
	struct cpu_accel_worker *workers[CPU_ACCEL_MAX_WORKERS];
	struct cpu_accel_shared *worker_shared;
	struct cpu_accel_shared *shared;
	wait_queue_head_t poll_wait;
	u32 selected_abi;
	/* mm of the process that opened the device as the control companion. */
	struct mm_struct *companion_mm;
	struct cpu_accel_domain_config domain_config;
	struct cpu_accel_domain_queue_config queue_config;
	struct cpu_accel_region *queue_regions[CPU_ACCEL_MAX_SPSC_QUEUES];
	struct cpu_accel_region *regions[CPU_ACCEL_MAX_REGIONS];
	struct cpu_accel_region *attached_regions[CPU_ACCEL_MAX_REGIONS];
	struct cpu_accel_device_attachment device;
	atomic_t opened;
	atomic_t domain_joined;
	atomic_t domain_active;
	atomic_t domain_terminal;
	unsigned int sequence;
	unsigned int controller_cpu;
	u64 region_total_bytes;
	u64 region_set_epoch;
	int domain_result;
	bool configured;
	bool queue_configured;
	bool domain_running;
};

static struct cpu_accel_device cpu_accel;
static struct cpu_accel_worker cpu_accel_workers[CPU_ACCEL_MAX_WORKERS];
static atomic64_t cpu_accel_region_token_sequence = ATOMIC64_INIT(0);
static atomic64_t cpu_accel_worker_token_sequence = ATOMIC64_INIT(0);
static atomic64_t cpu_accel_device_epoch_sequence = ATOMIC64_INIT(0);

static bool cpu_accel_device_region_mapped(struct cpu_accel_device *dev,
					   u32 region_id);
static u64 cpu_accel_max_region_bytes = 1ULL << 30;
static u64 cpu_accel_max_total_region_bytes = 1ULL << 32;
static unsigned int cpu_accel_max_region_count = CPU_ACCEL_MAX_REGIONS;
static unsigned int cpu_accel_domain_activation_fail_worker = UINT_MAX;
static char *cpu_accel_mock_provider_fail_op;
static int cpu_accel_mock_provider_route_irq_cpu = -1;
static int cpu_accel_mock_provider_signal_active_event;
static u64 cpu_accel_mock_provider_event_count;
static int cpu_accel_mock_provider_event_cpu = -1;
static unsigned int cpu_accel_mock_provider_dma_busy_delay_ms;
static bool cpu_accel_mock_provider_dma_busy;
static u64 cpu_accel_mock_provider_dma_busy_count;
static u64 cpu_accel_mock_provider_quiesce_sequence;
static bool cpu_accel_mock_provider_never_quiesce;
static unsigned int cpu_accel_mock_provider_quiesce_timeout_ms = 100;
static u64 cpu_accel_mock_provider_quiesce_timeout_count;
static u64 cpu_accel_mock_provider_reset_count;
static u64 cpu_accel_mock_provider_unmap_dma_count;
static bool cpu_accel_mock_provider_recovery;
static u32 cpu_accel_mock_provider_recovery_order;

#define CPU_ACCEL_MOCK_RECOVERY_ORDER_MASK_IRQ		0x1U
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_BEGIN		0x2U
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_RESET		0x4U
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_UNMAP_DMA		0x8U
#define CPU_ACCEL_MOCK_RECOVERY_ORDER_UNMAP_MMIO_BASE	0x10U

module_param_named(max_region_bytes, cpu_accel_max_region_bytes, ullong, 0644);
MODULE_PARM_DESC(max_region_bytes, "Maximum bytes per cpu-accel region");
module_param_named(max_total_region_bytes, cpu_accel_max_total_region_bytes,
		   ullong, 0644);
MODULE_PARM_DESC(max_total_region_bytes,
		 "Maximum total cpu-accel region bytes");
module_param_named(max_region_count, cpu_accel_max_region_count, uint, 0644);
MODULE_PARM_DESC(max_region_count, "Maximum cpu-accel regions");
module_param_named(domain_activation_fail_worker,
		   cpu_accel_domain_activation_fail_worker, uint, 0644);
MODULE_PARM_DESC(domain_activation_fail_worker,
		 "fail activation of this worker index for rollback testing");
module_param_named(mock_provider_fail_op, cpu_accel_mock_provider_fail_op,
		   charp, 0644);
MODULE_PARM_DESC(mock_provider_fail_op,
		 "mock provider operation to fail for fault-injection testing");
module_param_named(mock_provider_route_irq_cpu,
		   cpu_accel_mock_provider_route_irq_cpu, int, 0644);
MODULE_PARM_DESC(mock_provider_route_irq_cpu,
		 "test-only synthetic vector CPU");
module_param_named(mock_provider_signal_active_event,
		   cpu_accel_mock_provider_signal_active_event, int, 0644);
MODULE_PARM_DESC(mock_provider_signal_active_event,
		 "request one test-only active device event");
module_param_named(mock_provider_event_count,
		   cpu_accel_mock_provider_event_count, ullong, 0444);
MODULE_PARM_DESC(mock_provider_event_count,
		 "test-only active device event count");
module_param_named(mock_provider_event_cpu,
		   cpu_accel_mock_provider_event_cpu, int, 0444);
MODULE_PARM_DESC(mock_provider_event_cpu,
		 "CPU that handled the last test-only device event");
module_param_named(mock_provider_dma_busy_delay_ms,
		   cpu_accel_mock_provider_dma_busy_delay_ms, uint, 0644);
MODULE_PARM_DESC(mock_provider_dma_busy_delay_ms,
		 "test-only synthetic DMA busy interval before quiesce");
module_param_named(mock_provider_dma_busy_count,
		   cpu_accel_mock_provider_dma_busy_count, ullong, 0444);
MODULE_PARM_DESC(mock_provider_dma_busy_count,
		 "test-only synthetic DMA busy interval count");
module_param_named(mock_provider_quiesce_sequence,
		   cpu_accel_mock_provider_quiesce_sequence, ullong, 0444);
MODULE_PARM_DESC(mock_provider_quiesce_sequence,
		 "test-only mock-provider quiesce and unmap sequence count");
module_param_named(mock_provider_never_quiesce,
		   cpu_accel_mock_provider_never_quiesce, bool, 0644);
MODULE_PARM_DESC(mock_provider_never_quiesce,
		 "test-only provider model that never reaches quiet state");
module_param_named(mock_provider_quiesce_timeout_ms,
		   cpu_accel_mock_provider_quiesce_timeout_ms, uint, 0644);
MODULE_PARM_DESC(mock_provider_quiesce_timeout_ms,
		 "test-only bounded never-quiet provider timeout");
module_param_named(mock_provider_quiesce_timeout_count,
		   cpu_accel_mock_provider_quiesce_timeout_count, ullong, 0444);
MODULE_PARM_DESC(mock_provider_quiesce_timeout_count,
		 "test-only never-quiet provider timeout count");
module_param_named(mock_provider_reset_count,
		   cpu_accel_mock_provider_reset_count, ullong, 0444);
MODULE_PARM_DESC(mock_provider_reset_count,
		 "test-only mock-provider reset attempt count");
module_param_named(mock_provider_unmap_dma_count,
		   cpu_accel_mock_provider_unmap_dma_count, ullong, 0444);
MODULE_PARM_DESC(mock_provider_unmap_dma_count,
		 "test-only mock-provider DMA-unmap attempt count");
module_param_named(mock_provider_recovery_order,
		   cpu_accel_mock_provider_recovery_order, uint, 0444);
MODULE_PARM_DESC(mock_provider_recovery_order,
		 "test-only mock-provider forced-recovery operation mask");

static void cpu_accel_worker_state_write(struct cpu_accel_worker *worker,
					 u32 state);
static void cpu_accel_domain_stop_all(struct cpu_accel_device *dev);
static void cpu_accel_domain_release_resources(struct cpu_accel_device *dev);
static void cpu_accel_domain_try_finish(struct cpu_accel_device *dev);
static int cpu_accel_domain_abort_user_locked(
	struct cpu_accel_device *dev, struct cpu_accel_worker *failed,
	int result);
static void cpu_accel_domain_queue_clear(struct cpu_accel_device *dev);

static struct cpu_accel_worker *
cpu_accel_worker_for_cpu(struct cpu_accel_device *dev, unsigned int cpu)
{
	unsigned int index;

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (worker && READ_ONCE(worker->config.cpu) == cpu)
			return worker;
	}
	return NULL;
}

static void cpu_accel_worker_state_write(struct cpu_accel_worker *worker,
					 u32 state)
{
	WRITE_ONCE(worker->shared->state, state);
	if (cpu_accel_state_terminal(state))
		wake_up_poll(worker->poll_wait, EPOLLIN | EPOLLRDNORM);
}

#ifdef CONFIG_X86_LOCAL_APIC
static void cpu_accel_arch_stop_direct(void *data, unsigned int stop_flags)
{
	struct cpu_accel_worker *worker = data;

	/*
	 * Draining callers let the bounded kernel run complete on its own;
	 * only terminating requests publish the stop flag.
	 */
	if (stop_flags & X86_CPU_ACCEL_STOP_DRAIN)
		return;

	atomic_set(&worker->stop_requested, 1);
	WRITE_ONCE(worker->shared->stop_requested, 1);
}
#endif

#ifdef CONFIG_X86
static unsigned int cpu_accel_user_escape_drop_count;
module_param_named(user_escape_drop_count, cpu_accel_user_escape_drop_count,
			   uint, 0644);
MODULE_PARM_DESC(user_escape_drop_count,
		 "suppress the NMI of this many upcoming x86 user escape "
		 "attempts for fault-injection testing");
#endif

#ifdef CONFIG_X86
static int cpu_accel_arch_send_user_escape(unsigned int cpu)
{
#ifdef CONFIG_X86_LOCAL_APIC
	cpumask_t mask;

	cpumask_clear(&mask);
	cpumask_set_cpu(cpu, &mask);
	__apic_send_IPI_mask(&mask, NMI_VECTOR);
	return 0;
#else
	(void)cpu;
	return -EOPNOTSUPP;
#endif
}

/*
 * Consume a fault-injection drop on the sending side so that unrelated
 * NMIs reaching the target cannot eat a drop slot; the attempt then fails
 * its deadline like a genuinely lost NMI.
 */
static int cpu_accel_user_escape_send(unsigned int cpu)
{
	if (READ_ONCE(cpu_accel_user_escape_drop_count)) {
		unsigned int drops = READ_ONCE(cpu_accel_user_escape_drop_count);

		if (cmpxchg(&cpu_accel_user_escape_drop_count, drops,
			     drops - 1) == drops)
			return 0;
	}
	return cpu_accel_arch_send_user_escape(cpu);
}

#ifdef CONFIG_X86_LOCAL_APIC
/* Grace past the owner's own deadline before a drain escalates. */
#define CPU_ACCEL_STOP_ESCALATION_GRACE_NS	(100 * NSEC_PER_MSEC)
/* Owners without a bounded duration escalate after this window. */
#define CPU_ACCEL_STOP_MIN_DURATION_NS		(100 * NSEC_PER_MSEC)

static unsigned long cpu_accel_stop_escalation_when(struct cpu_accel_worker *worker)
{
	u64 now = ktime_get_mono_fast_ns();
	u64 duration = max_t(u64, worker->config.duration_ns,
			     CPU_ACCEL_STOP_MIN_DURATION_NS);
	u64 deadline_ns = now + duration + CPU_ACCEL_STOP_ESCALATION_GRACE_NS;

	if (READ_ONCE(worker->shared->start_ns))
		deadline_ns = READ_ONCE(worker->shared->start_ns) +
			duration + CPU_ACCEL_STOP_ESCALATION_GRACE_NS;
	if (deadline_ns <= now)
		return jiffies;
	return jiffies + nsecs_to_jiffies(deadline_ns - now);
}

static void cpu_accel_stop_escalation(struct timer_list *timer)
{
	struct cpu_accel_worker *worker =
		container_of(timer, struct cpu_accel_worker,
			     stop_escalation_timer);
	unsigned int cpu;

	if (!READ_ONCE(worker->user_image.active))
		return;

	cpu = READ_ONCE(worker->config.cpu);
	/*
	 * The owner did not exit on its own within the drain window;
	 * escalate to the owner-terminating escape NMI.
	 */
	atomic_set(&worker->user_escape_requested, 1);
	smp_wmb();
	cpu_accel_arch_send_user_escape(cpu);
}

static void cpu_accel_arch_stop_user(void *data, unsigned int stop_flags)
{
	struct cpu_accel_worker *worker = data;

	if (!READ_ONCE(worker->user_image.active))
		return;

	if (stop_flags & X86_CPU_ACCEL_STOP_DRAIN) {
		/*
		 * Hotplug maintenance: let the bounded owner complete and
		 * exit on its own; escalate only if it is still active past
		 * its own deadline. The callback itself must not wait.
		 */
			mod_timer(&worker->stop_escalation_timer,
				  cpu_accel_stop_escalation_when(worker));
		return;
	}

	atomic_set(&worker->stop_requested, 1);
	WRITE_ONCE(worker->shared->stop_requested, 1);
	atomic_set(&worker->user_escape_requested, 1);
	smp_wmb();
	cpu_accel_arch_send_user_escape(READ_ONCE(worker->config.cpu));
}
#endif

static int cpu_accel_user_nmi(unsigned int type, struct pt_regs *regs)
{
	struct cpu_accel_device *dev = &cpu_accel;
	unsigned int cpu = raw_smp_processor_id();
	struct cpu_accel_worker *worker = cpu_accel_worker_for_cpu(dev, cpu);
	struct cpu_accel_user_image *image =
		worker ? &worker->user_image : NULL;
	u64 targets;

	(void)type;

	/*
	 * Only the admitted owner task may be redirected to the escape
	 * code; a stale active flag (owner died without its exit path)
	 * must not retarget an unrelated user-mode task on the CPU.
	 * Compare the task, not the mm: sibling threads share an mm,
	 * and while active holds, image->task is a held reference.
	 */
	if (!image ||
	    !atomic_read(&worker->user_escape_requested) ||
	    !READ_ONCE(worker->user_image.active) ||
	    !user_mode(regs) ||
	    current != image->task)
		return NMI_DONE;
	image = &worker->user_image;

	/*
	 * Complete the owner exit before the escape tail re-enables
	 * interrupts; queued call-function work must observe a fully exited
	 * owner.
	 */
	targets = x86_cpu_accel_user_stop_exit(cpu);
	atomic64_set(&worker->user_stop_exit_tlb_targets, targets);
	atomic_set(&worker->user_stop_exit_done, 1);

	/* The image and stack were admitted and pinned before this NMI. */
	regs->ip = image->escape_ip;
	regs->sp = image->stack_top;
	regs->di = image->arg;
	regs->flags = (regs->flags & ~X86_EFLAGS_TF) | X86_EFLAGS_FIXED;
	atomic64_inc(&worker->user_escape_count);
	atomic_set(&worker->user_escape_seen, 1);
	WRITE_ONCE(worker->shared->recovery_state,
		   CPU_ACCEL_RECOVERY_SUCCEEDED);
	WRITE_ONCE(worker->shared->stop_requested, 1);
	return NMI_HANDLED;
}
NOKPROBE_SYMBOL(cpu_accel_user_nmi);
#endif

static bool cpu_accel_state_terminal(u32 state)
{
	return state == CPU_ACCEL_STATE_COMPLETE ||
		state == CPU_ACCEL_STATE_STOPPED ||
		state == CPU_ACCEL_STATE_ERROR ||
		state == CPU_ACCEL_STATE_WATCHDOG ||
		state == CPU_ACCEL_STATE_ESCAPED;
}

static bool cpu_accel_worker_terminal(struct cpu_accel_worker *worker)
{
	return worker && worker->shared &&
		cpu_accel_state_terminal(READ_ONCE(worker->shared->state));
}

static void cpu_accel_state_write(struct cpu_accel_device *dev, u32 state)
{
	WRITE_ONCE(dev->shared->state, state);
	if (cpu_accel_state_terminal(state))
		wake_up_poll(&dev->poll_wait, EPOLLIN | EPOLLRDNORM);
}

static int cpu_accel_user_escape_worker(struct cpu_accel_device *dev,
					struct cpu_accel_worker *worker)
{
#ifdef CONFIG_X86
	unsigned long deadline;
	unsigned int cpu;
	int ret;

	mutex_lock(&dev->lock);
	if (!worker || !worker->user_image.active ||
	    !cpu_accel_user_workload(worker->config.workload) ||
	    !cpu_online(worker->config.cpu)) {
		mutex_unlock(&dev->lock);
		return -EINVAL;
	}
	if (!(READ_ONCE(worker->shared->backend_flags) &
	      CPU_ACCEL_BACKEND_FLAG_USER_ESCAPE)) {
		WRITE_ONCE(worker->shared->recovery_state,
			   CPU_ACCEL_RECOVERY_UNSUPPORTED);
		WRITE_ONCE(worker->shared->recovery_error, -EOPNOTSUPP);
		WRITE_ONCE(worker->shared->recovery_completed_ns,
			   ktime_get_mono_fast_ns());
		mutex_unlock(&dev->lock);
		return -EOPNOTSUPP;
	}
	cpu = worker->config.cpu;
	atomic_set(&worker->user_escape_requested, 1);
	atomic_set(&worker->user_escape_seen, 0);
	WRITE_ONCE(worker->shared->recovery_state,
		   CPU_ACCEL_RECOVERY_REQUESTED);
	WRITE_ONCE(worker->shared->recovery_error, 0);
	WRITE_ONCE(worker->shared->recovery_requested_ns,
		   ktime_get_mono_fast_ns());
	WRITE_ONCE(worker->shared->recovery_completed_ns, 0);
	WRITE_ONCE(worker->shared->recovery_attempts,
		   READ_ONCE(worker->shared->recovery_attempts) + 1);
	mutex_unlock(&dev->lock);

	/* Publish the escape request before raising the target CPU's NMI. */
	smp_wmb();
	ret = cpu_accel_user_escape_send(cpu);
	if (ret) {
		mutex_lock(&dev->lock);
		atomic_set(&worker->user_escape_requested, 0);
			WRITE_ONCE(worker->shared->stop_requested, 1);
		WRITE_ONCE(worker->shared->recovery_state,
			   ret == -EOPNOTSUPP ? CPU_ACCEL_RECOVERY_UNSUPPORTED :
			   CPU_ACCEL_RECOVERY_FAILED);
		WRITE_ONCE(worker->shared->recovery_error, ret);
		WRITE_ONCE(worker->shared->recovery_completed_ns,
			   ktime_get_mono_fast_ns());
		mutex_unlock(&dev->lock);
		return ret;
	}

	deadline = jiffies + HZ;
	while (time_before(jiffies, deadline)) {
		if (cpu_accel_worker_terminal(worker))
			break;
		cpu_relax();
	}

	mutex_lock(&dev->lock);
	if (cpu_accel_worker_terminal(worker)) {
		ret = atomic_read(&worker->user_escape_seen) ? 0 : -EALREADY;
		if (ret) {
			WRITE_ONCE(worker->shared->recovery_state,
				   CPU_ACCEL_RECOVERY_FAILED);
			WRITE_ONCE(worker->shared->recovery_error, ret);
			WRITE_ONCE(worker->shared->recovery_completed_ns,
				   ktime_get_mono_fast_ns());
		}
	} else {
		ret = -ETIMEDOUT;
		WRITE_ONCE(worker->shared->recovery_state,
			   CPU_ACCEL_RECOVERY_TIMEOUT);
		WRITE_ONCE(worker->shared->recovery_error, ret);
		WRITE_ONCE(worker->shared->recovery_completed_ns,
			   ktime_get_mono_fast_ns());
	}
	atomic_set(&worker->user_escape_requested, 0);
	mutex_unlock(&dev->lock);
	return ret;
#else
	(void)dev;
	(void)worker;
	return -EOPNOTSUPP;
#endif
}

static int cpu_accel_user_escape(struct cpu_accel_device *dev)
{
	return cpu_accel_user_escape_worker(dev, dev->workers[0]);
}

static int cpu_accel_restore_irq_quarantine(struct cpu_accel_worker *worker)
{
	int ret;

	if (!worker->irq_quarantine)
		return 0;
	ret = irq_accel_restore_cpu(worker->irq_quarantine);
	if (!ret)
		worker->irq_quarantine = NULL;
	return ret;
}

static void cpu_accel_release_workqueue(struct cpu_accel_worker *worker)
{
	if (!worker->workqueue_reserved)
		return;
	workqueue_accel_cpu_release(worker->config.cpu);
	worker->workqueue_reserved = false;
}

static bool cpu_accel_region_permissions_valid(u32 permissions)
{
	return permissions == CPU_ACCEL_REGION_PERM_BIDIRECTIONAL ||
		permissions == CPU_ACCEL_REGION_PERM_MANAGER_TO_OWNER ||
		permissions == CPU_ACCEL_REGION_PERM_OWNER_TO_MANAGER;
}

static struct cpu_accel_region *
cpu_accel_region_find(struct cpu_accel_device *dev, u32 region_id)
{
	if (!region_id || region_id > CPU_ACCEL_MAX_REGIONS)
		return NULL;
	return dev->regions[region_id - 1];
}

static u64 cpu_accel_region_next_epoch(u64 epoch)
{
	return epoch == U64_MAX ? 1 : epoch + 1;
}

static void cpu_accel_region_vm_open(struct vm_area_struct *vma)
{
	struct cpu_accel_region_vma *region_vma = vma->vm_private_data;

	if (region_vma->manager)
		atomic_inc(&region_vma->region->manager_mappings);
	else
		atomic_inc(&region_vma->region->owner_mappings);
}

static void cpu_accel_region_vm_close(struct vm_area_struct *vma)
{
	struct cpu_accel_region_vma *region_vma = vma->vm_private_data;

	if (region_vma->manager)
		atomic_dec(&region_vma->region->manager_mappings);
	else
		atomic_dec(&region_vma->region->owner_mappings);
}

static int cpu_accel_region_vm_may_split(struct vm_area_struct *vma,
					 unsigned long start)
{
	(void)vma;
	(void)start;
	return -EINVAL;
}

static int cpu_accel_region_vm_mremap(struct vm_area_struct *vma)
{
	(void)vma;
	return -EINVAL;
}

static int cpu_accel_region_vm_mprotect(struct vm_area_struct *vma,
					unsigned long start, unsigned long end,
					unsigned long newflags)
{
	vm_flags_t permission_mask = VM_READ | VM_WRITE | VM_EXEC | VM_SHARED;

	(void)start;
	(void)end;
	if ((newflags & permission_mask) != (vma->vm_flags & permission_mask))
		return -EINVAL;
	return 0;
}

static const struct vm_operations_struct cpu_accel_region_vm_ops = {
	.open = cpu_accel_region_vm_open,
	.close = cpu_accel_region_vm_close,
	.may_split = cpu_accel_region_vm_may_split,
	.mremap = cpu_accel_region_vm_mremap,
	.mprotect = cpu_accel_region_vm_mprotect,
};

static void cpu_accel_control_vm_open(struct vm_area_struct *vma)
{
	(void)vma;
}

static void cpu_accel_control_vm_close(struct vm_area_struct *vma)
{
	(void)vma;
}

static int cpu_accel_control_vm_may_split(struct vm_area_struct *vma,
					  unsigned long start)
{
	(void)vma;
	(void)start;
	return -EINVAL;
}

static int cpu_accel_control_vm_mremap(struct vm_area_struct *vma)
{
	(void)vma;
	return -EINVAL;
}

static int cpu_accel_control_vm_mprotect(struct vm_area_struct *vma,
					 unsigned long start,
					 unsigned long end,
					 unsigned long newflags)
{
	vm_flags_t permission_mask = VM_READ | VM_WRITE | VM_EXEC | VM_SHARED;

	(void)start;
	(void)end;
	if ((newflags & permission_mask) != (vma->vm_flags & permission_mask))
		return -EINVAL;
	return 0;
}

static const struct vm_operations_struct cpu_accel_control_vm_ops = {
	.open = cpu_accel_control_vm_open,
	.close = cpu_accel_control_vm_close,
	.may_split = cpu_accel_control_vm_may_split,
	.mremap = cpu_accel_control_vm_mremap,
	.mprotect = cpu_accel_control_vm_mprotect,
};

static int cpu_accel_mmio_vm_may_split(struct vm_area_struct *vma,
				       unsigned long start)
{
	(void)vma;
	(void)start;
	return -EINVAL;
}

static int cpu_accel_mmio_vm_mremap(struct vm_area_struct *vma)
{
	(void)vma;
	return -EINVAL;
}

static int cpu_accel_mmio_vm_mprotect(struct vm_area_struct *vma,
				      unsigned long start,
				      unsigned long end,
				      vm_flags_t newflags)
{
	vm_flags_t permission_mask = VM_READ | VM_WRITE | VM_EXEC | VM_SHARED;

	(void)start;
	(void)end;
	if ((newflags & permission_mask) != (vma->vm_flags & permission_mask))
		return -EINVAL;
	return 0;
}

static const struct vm_operations_struct cpu_accel_mmio_vm_ops = {
	.may_split = cpu_accel_mmio_vm_may_split,
	.mremap = cpu_accel_mmio_vm_mremap,
	.mprotect = cpu_accel_mmio_vm_mprotect,
};

static int cpu_accel_region_recover(struct cpu_accel_worker *worker)
{
	if (!worker->work_region_allocated)
		return 0;
	if (worker->lifecycle_thread)
		return -EBUSY;
	kfree(worker->work_region.address);
	worker->work_region.address = NULL;
	worker->work_region.bytes = 0;
	worker->work_region_allocated = false;
	return 0;
}

static int cpu_accel_region_begin(struct cpu_accel_worker *worker)
{
	if (!worker->work_region_allocated)
		return 0;
	worker->work_region.epoch =
		cpu_accel_region_next_epoch(worker->work_region.epoch);
	return 0;
}

static void cpu_accel_region_end(struct cpu_accel_worker *worker, u32 state)
{
	if (!worker->work_region_allocated)
		return;
	(void)state;
	kfree(worker->work_region.address);
	worker->work_region.address = NULL;
	worker->work_region.bytes = 0;
	worker->work_region_allocated = false;
}

static bool cpu_accel_region_control_idle_locked(struct cpu_accel_device *dev)
{
	if (current->mm != dev->companion_mm)
		return false;
	return READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_READY &&
		READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_RUNNING &&
		!dev->workers[0]->lifecycle_thread &&
		!dev->workers[0]->user_image.active && !dev->configured;
}

static void cpu_accel_region_finish(struct cpu_accel_worker *worker,
				    bool error)
{
	struct cpu_accel_region *region = worker->workload_region;

	if (!region)
		return;
	region->state = error ? CPU_ACCEL_REGION_ERROR :
		CPU_ACCEL_REGION_COMPLETE;
}

static void cpu_accel_region_detach_all(struct cpu_accel_device *dev)
{
	unsigned int index;

	mutex_lock(&dev->region_lock);
	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		struct cpu_accel_region *region = dev->regions[index];

		if (!region || !region->attached)
			continue;
		region->attached = false;
		region->state = CPU_ACCEL_REGION_CREATED;
		region->epoch = cpu_accel_region_next_epoch(region->epoch);
	}
	memset(dev->attached_regions, 0, sizeof(dev->attached_regions));
	mutex_unlock(&dev->region_lock);
}

static unsigned int cpu_accel_region_snapshot(struct cpu_accel_device *dev,
					      bool require_owner)
{
	unsigned int count = 0;
	unsigned int index;

	memset(dev->attached_regions, 0, sizeof(dev->attached_regions));
	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		struct cpu_accel_region *region = dev->regions[index];

		if (!region || !region->attached)
			continue;
		if (region->type != CPU_ACCEL_REGION_TYPE_WORKLOAD)
			continue;
		if (region->state != CPU_ACCEL_REGION_ATTACHED)
			goto fail;
		if (atomic_read(&region->manager_mappings) != 1 ||
		    (require_owner &&
		     atomic_read(&region->owner_mappings) != 1))
			goto fail;
		dev->attached_regions[count++] = region;
	}
	return count;

fail:
	memset(dev->attached_regions, 0, sizeof(dev->attached_regions));
	return U32_MAX;
}

static void cpu_accel_region_clear_snapshot(struct cpu_accel_device *dev,
					    bool active)
{
	unsigned int index;

	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		struct cpu_accel_region *region = dev->attached_regions[index];

		if (region && active)
			region->state = CPU_ACCEL_REGION_ATTACHED;
	}
	memset(dev->attached_regions, 0, sizeof(dev->attached_regions));
}

static void cpu_accel_region_activate_snapshot(struct cpu_accel_device *dev)
{
	unsigned int index;

	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		struct cpu_accel_region *region = dev->attached_regions[index];

		if (region)
			region->state = CPU_ACCEL_REGION_ACTIVE;
	}
}

static int
cpu_accel_region_mapping_complete(struct cpu_accel_worker *worker)
{
	struct cpu_accel_region *regions[3] = {
		worker->workload_region,
		worker->input_queue_region,
		worker->output_queue_region,
	};
	int ret = 0;
	unsigned int index;

	mutex_lock(&worker->dev->region_lock);
	for (index = 0; index < ARRAY_SIZE(regions); index++) {
		struct cpu_accel_region *region = regions[index];
		unsigned int owner_mappings;

		if (!region)
			continue;
		owner_mappings =
			region->type == CPU_ACCEL_REGION_TYPE_SPSC_QUEUE ? 2 : 1;
		if (atomic_read(&region->manager_mappings) != 1 ||
		    atomic_read(&region->owner_mappings) != owner_mappings)
			ret = -EACCES;
	}
	mutex_unlock(&worker->dev->region_lock);
	return ret;
}

static void cpu_accel_regions_release(struct cpu_accel_device *dev)
{
	unsigned int index;

	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		struct cpu_accel_region *region = dev->regions[index];

		if (!region)
			continue;
		if (atomic_read(&region->manager_mappings) ||
		    atomic_read(&region->owner_mappings)) {
			pr_warn("cpu_accel: region %u still mapped at release\n",
				index + 1);
			continue;
		}
		account_locked_vm(dev->companion_mm,
				  region->bytes >> PAGE_SHIFT, false);
		vfree(region->address);
		kfree(region);
		dev->regions[index] = NULL;
	}
	memset(dev->attached_regions, 0, sizeof(dev->attached_regions));
	dev->region_total_bytes = 0;
}

static unsigned int cpu_accel_region_count_limit(void)
{
	return min_t(unsigned int, cpu_accel_max_region_count,
		     CPU_ACCEL_MAX_REGIONS);
}

static int cpu_accel_region_create_locked(struct cpu_accel_device *dev,
					  struct cpu_accel_region_create *create)
{
	struct cpu_accel_region *region;
	unsigned long pages;
	u64 token_sequence;
	unsigned int index;
	int ret;

	if (!cpu_accel_region_control_idle_locked(dev) ||
	    create->size_bytes > ULONG_MAX ||
	    !create->size_bytes || !PAGE_ALIGNED(create->size_bytes) ||
	    create->size_bytes > cpu_accel_max_region_bytes ||
	    !cpu_accel_region_permissions_valid(create->permissions) ||
	    (create->region_type != CPU_ACCEL_REGION_TYPE_WORKLOAD &&
	     create->region_type != CPU_ACCEL_REGION_TYPE_SPSC_QUEUE) ||
	    (create->region_type == CPU_ACCEL_REGION_TYPE_SPSC_QUEUE &&
	     dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION))
		return -EINVAL;
	if (create->numa_node != NUMA_NO_NODE &&
	    (create->numa_node < 0 || create->numa_node >= MAX_NUMNODES ||
	     !node_state(create->numa_node, N_ONLINE)))
		return -EINVAL;
	if (dev->region_total_bytes > cpu_accel_max_total_region_bytes ||
	    cpu_accel_max_total_region_bytes - dev->region_total_bytes <
	    create->size_bytes)
		return -ENOMEM;

	/*
	 * Do not hold region_lock across account_locked_vm(): it takes the
	 * companion mmap write lock, while mmap takes that lock before
	 * region_lock.
	 */
	mutex_lock(&dev->region_lock);
	for (index = 0; index < cpu_accel_region_count_limit(); index++) {
		if (!dev->regions[index])
			break;
	}
	if (index == cpu_accel_region_count_limit()) {
		mutex_unlock(&dev->region_lock);
		return -ENOSPC;
	}
	mutex_unlock(&dev->region_lock);

	pages = create->size_bytes >> PAGE_SHIFT;
	ret = account_locked_vm(dev->companion_mm, pages, true);
	if (ret)
		return ret;

	region = kzalloc_obj(*region, GFP_KERNEL);
	if (!region) {
		ret = -ENOMEM;
		goto fail_account;
	}
	region->address = vmalloc_user_node(create->size_bytes,
					    create->numa_node);
	if (!region->address) {
		ret = -ENOMEM;
		goto fail_region;
	}

	token_sequence = atomic64_inc_return(&cpu_accel_region_token_sequence);
	if (!token_sequence || token_sequence > (ULONG_MAX >> PAGE_SHIFT)) {
		ret = -ENOSPC;
		goto fail_vmalloc;
	}

	region->bytes = create->size_bytes;
	region->epoch = 1;
	region->token = token_sequence << PAGE_SHIFT;
	region->permissions = create->permissions;
	region->type = create->region_type;
	region->numa_node = create->numa_node;
	region->state = CPU_ACCEL_REGION_CREATED;
	region->manager_vma.region = region;
	region->manager_vma.manager = true;
	region->owner_vma.region = region;
	atomic_set(&region->manager_mappings, 0);
	atomic_set(&region->owner_mappings, 0);

	/* The device lock serializes region-table mutation across this gap. */
	mutex_lock(&dev->region_lock);
	dev->regions[index] = region;
	dev->region_total_bytes += create->size_bytes;
	mutex_unlock(&dev->region_lock);

	create->region_id = index + 1;
	create->mmap_token = region->token;
	create->epoch = region->epoch;
	create->size_bytes = region->bytes;
	return 0;

fail_vmalloc:
	vfree(region->address);
fail_region:
	kfree(region);
fail_account:
	account_locked_vm(dev->companion_mm, pages, false);
	return ret;
}

static int cpu_accel_region_attach_locked(struct cpu_accel_device *dev,
					  struct cpu_accel_region_ref *ref)
{
	struct cpu_accel_region *region;

	if (!cpu_accel_region_control_idle_locked(dev) || ref->reserved)
		return -EINVAL;
	mutex_lock(&dev->region_lock);
	region = cpu_accel_region_find(dev, ref->region_id);
	if (!region || region->state != CPU_ACCEL_REGION_CREATED ||
	    ref->epoch != region->epoch ||
	    atomic_read(&region->manager_mappings) != 1 ||
	    atomic_read(&region->owner_mappings)) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	region->attached = true;
	region->state = CPU_ACCEL_REGION_ATTACHED;
	region->epoch = cpu_accel_region_next_epoch(region->epoch);
	ref->epoch = region->epoch;
	mutex_unlock(&dev->region_lock);
	return 0;
}

static int cpu_accel_region_detach_locked(struct cpu_accel_device *dev,
					  struct cpu_accel_region_ref *ref)
{
	struct cpu_accel_region *region;

	if (!cpu_accel_region_control_idle_locked(dev) || ref->reserved)
		return -EINVAL;
	if (cpu_accel_device_region_mapped(dev, ref->region_id))
		return -EBUSY;
	mutex_lock(&dev->region_lock);
	region = cpu_accel_region_find(dev, ref->region_id);
	if (!region || !region->attached || ref->epoch != region->epoch ||
	    atomic_read(&region->owner_mappings)) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	region->attached = false;
	region->state = CPU_ACCEL_REGION_CREATED;
	region->epoch = cpu_accel_region_next_epoch(region->epoch);
	ref->epoch = region->epoch;
	mutex_unlock(&dev->region_lock);
	return 0;
}

static int cpu_accel_region_destroy_locked(struct cpu_accel_device *dev,
					   const struct cpu_accel_region_ref *ref)
{
	struct cpu_accel_region *region;
	unsigned long pages;

	if (!cpu_accel_region_control_idle_locked(dev) || ref->reserved)
		return -EINVAL;
	if (cpu_accel_device_region_mapped(dev, ref->region_id))
		return -EBUSY;
	mutex_lock(&dev->region_lock);
	region = cpu_accel_region_find(dev, ref->region_id);
	if (!region) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	if (region->attached ||
	    atomic_read(&region->manager_mappings) ||
	    atomic_read(&region->owner_mappings)) {
		mutex_unlock(&dev->region_lock);
		return -EBUSY;
	}
	if (ref->epoch != region->epoch) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	pages = region->bytes >> PAGE_SHIFT;
	vfree(region->address);
	dev->regions[ref->region_id - 1] = NULL;
	dev->region_total_bytes -= region->bytes;
	kfree(region);
	mutex_unlock(&dev->region_lock);
	account_locked_vm(dev->companion_mm, pages, false);
	return 0;
}

static int cpu_accel_region_info_locked(struct cpu_accel_device *dev,
					struct cpu_accel_region_info *info)
{
	struct cpu_accel_region *region;

	if (info->region_id > CPU_ACCEL_MAX_REGIONS)
		return -EINVAL;
	mutex_lock(&dev->region_lock);
	region = cpu_accel_region_find(dev, info->region_id);
	if (!region) {
		mutex_unlock(&dev->region_lock);
		return -ENOENT;
	}
	info->state = region->state;
	info->permissions = region->permissions;
	info->numa_node = region->numa_node;
	info->manager_mappings = atomic_read(&region->manager_mappings);
	info->owner_mappings = atomic_read(&region->owner_mappings);
	info->size_bytes = region->bytes;
	info->mmap_token = region->token;
	info->epoch = region->epoch;
	mutex_unlock(&dev->region_lock);
	return 0;
}

static bool cpu_accel_device_region_mapped(struct cpu_accel_device *dev,
					   u32 region_id)
{
	unsigned int index;

	if (!dev->device.attached)
		return false;
	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		const struct cpu_accel_device_mapping *mapping =
			&dev->device.mappings[index];

		if (mapping->present && mapping->live &&
		    mapping->mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA &&
		    mapping->region_id == region_id)
			return true;
	}
	return false;
}

static int cpu_accel_device_clear(struct cpu_accel_device *dev)
{
	const struct cpu_accel_provider_ops *ops = dev->device.ops;
	int ret = 0;

	if (!dev->device.attached)
		return 0;
	if (ops && ops->release)
		ret = ops->release(dev);
	if (ret) {
		dev->device.state = CPU_ACCEL_DEVICE_STATE_FAILED;
		dev->device.result = ret;
		return ret;
	}
	memset(&dev->device, 0, sizeof(dev->device));
	return 0;
}

static int cpu_accel_device_activate(struct cpu_accel_device *dev)
{
	int ret;

	if (!dev->device.attached)
		return 0;
	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_ACTIVE)
		return 0;
	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_FAILED)
		return dev->device.result ? dev->device.result : -EIO;
	if (dev->device.state != CPU_ACCEL_DEVICE_STATE_ATTACHED &&
	    dev->device.state != CPU_ACCEL_DEVICE_STATE_PREPARED)
		return -EINVAL;

	if (dev->device.ops && dev->device.ops->validate_interrupt_affinity) {
		ret = dev->device.ops->validate_interrupt_affinity(dev);
		if (ret)
			goto fail;
	}
	if (dev->device.ops && dev->device.ops->mask_interrupts) {
		ret = dev->device.ops->mask_interrupts(dev);
		if (ret)
			goto fail;
	}

	dev->device.state = CPU_ACCEL_DEVICE_STATE_ACTIVE;
	dev->device.result = 0;
	dev->device.active_ns = ktime_get_ns();
	return 0;

fail:
	dev->device.state = CPU_ACCEL_DEVICE_STATE_FAILED;
	dev->device.result = ret;
	dev->device.terminal_ns = ktime_get_ns();
	return ret;
}

static int cpu_accel_device_mappings_clear(struct cpu_accel_device *dev)
{
	unsigned int index;
	int result = 0;

	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		struct cpu_accel_device_mapping *mapping =
			&dev->device.mappings[index];
		int ret;

		if (!mapping->live)
			continue;
		if (mapping->mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA)
			ret = dev->device.ops->unmap_dma(dev, mapping);
		else
			ret = dev->device.ops->unmap_mmio(dev, mapping);
		if (ret) {
			mapping->mapping_state =
				CPU_ACCEL_DEVICE_MAPPING_FAILED;
			if (!result)
				result = ret;
			continue;
		}

		mapping->mapping_state = CPU_ACCEL_DEVICE_MAPPING_REMOVED;
		mapping->live = false;
	}

	return result;
}

static int cpu_accel_device_failed(struct cpu_accel_device *dev, int result)
{
	int ret;

	ret = cpu_accel_device_mappings_clear(dev);
	if (ret)
		result = ret;
	dev->device.state = CPU_ACCEL_DEVICE_STATE_FAILED;
	dev->device.result = result;
	dev->device.terminal_ns = ktime_get_ns();
	return result;
}

static int cpu_accel_device_fail_terminal(struct cpu_accel_device *dev,
					  int result)
{
	const struct cpu_accel_provider_ops *ops = dev->device.ops;
	int ret;

	if (ops && ops->reset) {
		ret = ops->reset(dev);
		if (ret)
			result = ret;
	}
	return cpu_accel_device_failed(dev, result);
}

static int cpu_accel_device_terminal(struct cpu_accel_device *dev, bool failed)
{
	int ret;

	if (!dev->device.attached)
		return 0;
	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_FAILED)
		return dev->device.result ? dev->device.result : -EIO;
	if (dev->device.state != CPU_ACCEL_DEVICE_STATE_ACTIVE &&
	    dev->device.state != CPU_ACCEL_DEVICE_STATE_QUIESCING)
		return 0;

	if (failed) {
		if (dev->device.ops && dev->device.ops->mask_interrupts) {
			ret = dev->device.ops->mask_interrupts(dev);
			if (ret)
				goto fail;
		}
		if (dev->device.ops && dev->device.ops->begin_quiesce) {
			ret = dev->device.ops->begin_quiesce(dev);
			if (ret) {
				if (ret == -ETIMEDOUT)
					return cpu_accel_device_fail_terminal(dev,
									     ret);
				goto fail;
			}
			dev->device.state = CPU_ACCEL_DEVICE_STATE_QUIESCING;
		}
		if (dev->device.ops && dev->device.ops->reset) {
			ret = dev->device.ops->reset(dev);
			if (ret)
				return cpu_accel_device_failed(dev, ret);
		}
	} else {
		if (dev->device.ops && dev->device.ops->begin_quiesce) {
			ret = dev->device.ops->begin_quiesce(dev);
			if (ret)
				goto fail;
			dev->device.state = CPU_ACCEL_DEVICE_STATE_QUIESCING;
		}
		if (dev->device.ops && dev->device.ops->mask_interrupts) {
			ret = dev->device.ops->mask_interrupts(dev);
			if (ret)
				goto fail;
		}
		if (dev->device.ops && dev->device.ops->end_quiesce) {
			ret = dev->device.ops->end_quiesce(dev);
			if (ret)
				goto fail;
		}
	}

	dev->device.state = CPU_ACCEL_DEVICE_STATE_PREPARED;
	dev->device.result = 0;
	dev->device.terminal_ns = ktime_get_ns();
	ret = cpu_accel_device_mappings_clear(dev);
	if (ret)
		goto fail;

	dev->device.state = CPU_ACCEL_DEVICE_STATE_ATTACHED;
	return 0;

fail:
	dev->device.state = CPU_ACCEL_DEVICE_STATE_FAILED;
	dev->device.result = ret;
	dev->device.terminal_ns = ktime_get_ns();
	return ret;
}

static int cpu_accel_device_check(struct cpu_accel_device *dev, u64 epoch)
{
	if (dev->selected_abi != CPU_ACCEL_ABI_VERSION)
		return -EOPNOTSUPP;
	if (current->mm != dev->companion_mm)
		return -EACCES;
	if (!dev->device.attached)
		return -ENOENT;
	if (!epoch || epoch != dev->device.epoch)
		return -EINVAL;
	return 0;
}

static bool cpu_accel_device_domain_idle(struct cpu_accel_device *dev)
{
	return READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_IDLE &&
		!dev->domain_running &&
		!atomic_read(&dev->domain_joined) &&
		!atomic_read(&dev->domain_active);
}

static int cpu_accel_mock_fault(const char *operation)
{
	if (cpu_accel_mock_provider_fail_op &&
	    cpu_accel_mock_provider_fail_op[0] &&
	    sysfs_streq(cpu_accel_mock_provider_fail_op, operation))
		return -EIO;
	return 0;
}

static int cpu_accel_mock_validate_attach(struct cpu_accel_device *dev,
					  const struct cpu_accel_device_attach *attach)
{
	int ret = cpu_accel_mock_fault("validate_attach");
	struct cpu_accel_mock_provider_state *state;
	struct file *iommufd_file = NULL;
	struct file *device_file = NULL;

	if (ret)
		return ret;
	if (attach->iommufd < -1 || attach->device_fd < -1)
		return -EINVAL;
	if (attach->iommufd == -1 && attach->device_fd == -1)
		return 0;

	state = kzalloc_obj(*state, GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	if (attach->iommufd >= 0) {
		iommufd_file = fget(attach->iommufd);
		if (!iommufd_file)
			goto fail_iommufd;
	}
	if (attach->device_fd >= 0) {
		device_file = fget(attach->device_fd);
		if (!device_file)
			goto fail_device;
	}
	state->iommufd_file = iommufd_file;
	state->device_file = device_file;
	dev->device.provider_private = state;
	return 0;

fail_device:
	fput(iommufd_file);
fail_iommufd:
	kfree(state);
	return -EBADF;
}

static void cpu_accel_mock_release_provider_files(struct cpu_accel_device *dev)
{
	struct cpu_accel_mock_provider_state *state =
		dev->device.provider_private;

	if (!state)
		return;
	if (state->iommufd_file)
		fput(state->iommufd_file);
	if (state->device_file)
		fput(state->device_file);
	kfree(state);
	dev->device.provider_private = NULL;
}

static int cpu_accel_mock_fill_capabilities(struct cpu_accel_device *dev,
					    struct cpu_accel_device_capabilities *capabilities)
{
	int ret = cpu_accel_mock_fault("fill_capabilities");

	if (ret)
		return ret;
	*capabilities = (struct cpu_accel_device_capabilities){
		.device_epoch = dev->device.epoch,
		.iova_start = CPU_ACCEL_DEVICE_MOCK_IOVA_START,
		.iova_end = CPU_ACCEL_DEVICE_MOCK_IOVA_END,
		.iova_alignment = PAGE_SIZE,
		.max_dma_mapping_bytes = 1ULL << 30,
		.max_mmio_mapping_bytes = CPU_ACCEL_DEVICE_MOCK_MMIO_SIZE,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_MOCK,
		.max_dma_mappings = CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS,
		.max_mmio_mappings = CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS,
		.supported_dma_directions =
			(1U << CPU_ACCEL_DMA_DIRECTION_TO_DEVICE) |
			(1U << CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE) |
			(1U << CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL),
		.max_bar_index = 0,
	};
	return 0;
}

static u32 cpu_accel_mock_dma_supported_directions(struct cpu_accel_device *dev)
{
	(void)dev;
	return (1U << CPU_ACCEL_DMA_DIRECTION_TO_DEVICE) |
		(1U << CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE) |
		(1U << CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL);
}

static int cpu_accel_mock_map_dma(struct cpu_accel_device *dev,
				  const struct cpu_accel_region *region,
				  const struct cpu_accel_device_dma_map *map,
				  struct cpu_accel_device_mapping *mapping)
{
	u32 supported_directions = (1U << CPU_ACCEL_DMA_DIRECTION_TO_DEVICE) |
		(1U << CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE) |
		(1U << CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL);
	int ret = cpu_accel_mock_fault("map_dma");

	(void)dev;
	(void)mapping;
	if (ret)
		return ret;
	if (map->direction > CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL ||
	    !(supported_directions & (1U << map->direction)))
		return -EINVAL;
	if (region->bytes > 1ULL << 30)
		return -EINVAL;
	if (map->iova & (PAGE_SIZE - 1))
		return -EINVAL;
	if (map->iova < CPU_ACCEL_DEVICE_MOCK_IOVA_START ||
	    map->iova > CPU_ACCEL_DEVICE_MOCK_IOVA_END ||
	    region->bytes >
	    CPU_ACCEL_DEVICE_MOCK_IOVA_END - map->iova + 1)
		return -EINVAL;
	return 0;
}

static int cpu_accel_mock_unmap_dma(struct cpu_accel_device *dev,
				    const struct cpu_accel_device_mapping *mapping)
{
	int ret;

	(void)mapping;
	cpu_accel_mock_provider_unmap_dma_count++;
	ret = cpu_accel_mock_fault("unmap_dma");
	if (ret)
		return ret;
	if (READ_ONCE(cpu_accel_mock_provider_dma_busy))
		return -EBUSY;
	cpu_accel_mock_provider_quiesce_sequence++;
	if (READ_ONCE(cpu_accel_mock_provider_recovery))
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   CPU_ACCEL_MOCK_RECOVERY_ORDER_UNMAP_DMA);
	return 0;
}

static int cpu_accel_mock_map_mmio(struct cpu_accel_device *dev,
				   const struct cpu_accel_device_mmio_map *map,
				   struct cpu_accel_device_mapping *mapping)
{
	void *page;
	int ret = cpu_accel_mock_fault("map_mmio");

	(void)dev;
	if (ret)
		return ret;
	if (map->size_bytes != CPU_ACCEL_DEVICE_MOCK_MMIO_SIZE ||
	    map->bar_index || map->worker_index >= CPU_ACCEL_MAX_WORKERS)
		return -EINVAL;
	page = (void *)__get_free_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	mapping->provider_private = page;
	mapping->mmap_token = CPU_ACCEL_DEVICE_MOCK_MMIO_TOKEN_BASE |
			      ((u64)mapping->mapping_id << PAGE_SHIFT);
	return 0;
}

static int cpu_accel_mock_unmap_mmio(struct cpu_accel_device *dev,
				     struct cpu_accel_device_mapping *mapping)
{
	int ret = cpu_accel_mock_fault("unmap_mmio");

	if (ret)
		return ret;
	if (READ_ONCE(cpu_accel_mock_provider_dma_busy))
		return -EBUSY;
	if (mapping->provider_private) {
		__free_page(virt_to_page(mapping->provider_private));
		mapping->provider_private = NULL;
	}
	cpu_accel_mock_provider_quiesce_sequence++;
	if (READ_ONCE(cpu_accel_mock_provider_recovery) &&
	    mapping->worker_index < CPU_ACCEL_MAX_WORKERS)
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   (CPU_ACCEL_MOCK_RECOVERY_ORDER_UNMAP_MMIO_BASE <<
			    mapping->worker_index));
	return 0;
}

static int cpu_accel_mock_mmap_mmio(struct cpu_accel_device *dev,
				    const struct cpu_accel_device_mapping *mapping,
				    struct vm_area_struct *vma)
{
	struct page *page;
	int ret;

	(void)dev;
	if (!mapping->provider_private)
		return -EINVAL;

	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_DONTCOPY |
				  VM_DONTEXPAND | VM_DONTDUMP);
	vm_flags_clear(vma, VM_MAYEXEC);
	page = virt_to_page(mapping->provider_private);
	ret = vm_insert_page(vma, vma->vm_start, page);
	if (ret)
		return ret;
	vma->vm_private_data = (void *)mapping;
	vma->vm_ops = &cpu_accel_mmio_vm_ops;
	return 0;
}

static int cpu_accel_mock_validate_interrupt_affinity(struct cpu_accel_device *dev)
{
	unsigned int index;
	int route_cpu;
	int ret;

	ret = cpu_accel_mock_fault("validate_interrupt_affinity");
	if (ret)
		return ret;

	route_cpu = READ_ONCE(cpu_accel_mock_provider_route_irq_cpu);
	if (route_cpu < 0)
		return 0;
	if ((unsigned int)route_cpu >= nr_cpu_ids)
		return -EINVAL;
	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		if (dev->domain_config.cpus[index] == (unsigned int)route_cpu)
			return -EPERM;
	}
	return 0;
}

static int cpu_accel_mock_signal_event(struct cpu_accel_device *dev)
{
	int ret = cpu_accel_mock_fault("signal_event");

	if (ret)
		return ret;
	if (READ_ONCE(dev->device.state) != CPU_ACCEL_DEVICE_STATE_ACTIVE)
		return -EBUSY;
	cpu_accel_mock_provider_event_count++;
	WRITE_ONCE(cpu_accel_mock_provider_event_cpu,
		   raw_smp_processor_id());
	return 0;
}

static int cpu_accel_mock_release(struct cpu_accel_device *dev)
{
	int ret = cpu_accel_mock_fault("release");
	unsigned int index;

	if (ret)
		return ret;
	cpu_accel_mock_release_provider_files(dev);
	WRITE_ONCE(cpu_accel_mock_provider_never_quiesce, false);
	WRITE_ONCE(cpu_accel_mock_provider_dma_busy, false);
	WRITE_ONCE(cpu_accel_mock_provider_recovery, false);
	WRITE_ONCE(cpu_accel_mock_provider_recovery_order, 0);
	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		struct cpu_accel_device_mapping *mapping =
			&dev->device.mappings[index];

		if (mapping->provider_private) {
			__free_page(virt_to_page(mapping->provider_private));
			mapping->provider_private = NULL;
		}
	}
	return 0;
}

static int cpu_accel_mock_mask_interrupts(struct cpu_accel_device *dev)
{
	int ret = cpu_accel_mock_fault("mask_interrupts");

	if (ret)
		return ret;
	if ((dev->device.state == CPU_ACCEL_DEVICE_STATE_ATTACHED ||
	     dev->device.state == CPU_ACCEL_DEVICE_STATE_PREPARED) &&
	    READ_ONCE(cpu_accel_mock_provider_dma_busy_delay_ms))
		WRITE_ONCE(cpu_accel_mock_provider_dma_busy, true);
	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_ACTIVE &&
	    (READ_ONCE(cpu_accel_mock_provider_dma_busy_delay_ms) ||
	     READ_ONCE(cpu_accel_mock_provider_never_quiesce))) {
		if (READ_ONCE(cpu_accel_mock_provider_never_quiesce))
			WRITE_ONCE(cpu_accel_mock_provider_dma_busy, true);
		WRITE_ONCE(cpu_accel_mock_provider_recovery, true);
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   CPU_ACCEL_MOCK_RECOVERY_ORDER_MASK_IRQ);
	}
	return 0;
}

static int cpu_accel_mock_unmask_interrupts(struct cpu_accel_device *dev)
{
	(void)dev;
	return cpu_accel_mock_fault("unmask_interrupts");
}

static int cpu_accel_mock_begin_quiesce(struct cpu_accel_device *dev)
{
	u64 deadline;
	unsigned int delay_ms;
	int ret = cpu_accel_mock_fault("begin_quiesce");

	(void)dev;
	if (ret)
		return ret;
	if (READ_ONCE(cpu_accel_mock_provider_never_quiesce) &&
	    READ_ONCE(cpu_accel_mock_provider_recovery)) {
		delay_ms = READ_ONCE(cpu_accel_mock_provider_quiesce_timeout_ms);
		if (!delay_ms)
			return -EINVAL;
		WRITE_ONCE(cpu_accel_mock_provider_dma_busy, true);
		cpu_accel_mock_provider_dma_busy_count++;
		deadline = ktime_get_ns() + delay_ms * NSEC_PER_MSEC;
		while (ktime_before(ktime_get(), deadline))
			cpu_relax();
		cpu_accel_mock_provider_quiesce_timeout_count++;
		cpu_accel_mock_provider_quiesce_sequence++;
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   CPU_ACCEL_MOCK_RECOVERY_ORDER_BEGIN);
		return -ETIMEDOUT;
	}
	if (READ_ONCE(cpu_accel_mock_provider_dma_busy)) {
		cpu_accel_mock_provider_dma_busy_count++;
		delay_ms = cpu_accel_mock_provider_dma_busy_delay_ms;
		deadline = ktime_get_ns() + delay_ms * NSEC_PER_MSEC;
		while (ktime_before(ktime_get(), deadline))
			cpu_relax();
		WRITE_ONCE(cpu_accel_mock_provider_dma_busy, false);
	}
	cpu_accel_mock_provider_quiesce_sequence++;
	if (READ_ONCE(cpu_accel_mock_provider_recovery))
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   CPU_ACCEL_MOCK_RECOVERY_ORDER_BEGIN);
	return 0;
}

static int cpu_accel_mock_end_quiesce(struct cpu_accel_device *dev)
{
	int ret = cpu_accel_mock_fault("end_quiesce");

	(void)dev;
	if (ret)
		return ret;
	if (READ_ONCE(cpu_accel_mock_provider_dma_busy))
		return -EBUSY;
	cpu_accel_mock_provider_quiesce_sequence++;
	return 0;
}

static int cpu_accel_mock_reset(struct cpu_accel_device *dev)
{
	int ret;

	(void)dev;
	cpu_accel_mock_provider_reset_count++;
	ret = cpu_accel_mock_fault("reset");
	if (ret)
		return ret;
	if (READ_ONCE(cpu_accel_mock_provider_recovery)) {
		if (READ_ONCE(cpu_accel_mock_provider_never_quiesce))
			WRITE_ONCE(cpu_accel_mock_provider_dma_busy, false);
		WRITE_ONCE(cpu_accel_mock_provider_recovery_order,
			   cpu_accel_mock_provider_recovery_order |
			   CPU_ACCEL_MOCK_RECOVERY_ORDER_RESET);
	}
	return 0;
}

static const struct cpu_accel_provider_ops cpu_accel_mock_provider_ops = {
	.validate_attach = cpu_accel_mock_validate_attach,
	.fill_capabilities = cpu_accel_mock_fill_capabilities,
	.dma_supported_directions = cpu_accel_mock_dma_supported_directions,
	.map_dma = cpu_accel_mock_map_dma,
	.unmap_dma = cpu_accel_mock_unmap_dma,
	.map_mmio = cpu_accel_mock_map_mmio,
	.unmap_mmio = cpu_accel_mock_unmap_mmio,
	.mmap_mmio = cpu_accel_mock_mmap_mmio,
	.validate_interrupt_affinity =
		cpu_accel_mock_validate_interrupt_affinity,
	.signal_event = cpu_accel_mock_signal_event,
	.mask_interrupts = cpu_accel_mock_mask_interrupts,
	.unmask_interrupts = cpu_accel_mock_unmask_interrupts,
	.begin_quiesce = cpu_accel_mock_begin_quiesce,
	.end_quiesce = cpu_accel_mock_end_quiesce,
	.reset = cpu_accel_mock_reset,
	.release = cpu_accel_mock_release,
};

static void cpu_accel_vfio_iommufd_state_free(struct cpu_accel_device *dev)
{
	struct cpu_accel_vfio_iommufd_state *state = dev->device.provider_private;
	unsigned int index;

	if (!state)
		return;

	mutex_lock(&cpu_accel_vfio_iommufd_lock);
	xa_erase(&cpu_accel_vfio_iommufd_devices,
		 (unsigned long)state->vdev);

	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		struct cpu_accel_device_mapping *mapping =
			&dev->device.mappings[index];

		if (mapping->present && mapping->live &&
		    mapping->mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA)
			vfio_unpin_pages(state->vdev, mapping->iova,
					 mapping->size_bytes >> PAGE_SHIFT);
	}

	vfio_device_put_registration(state->vdev);
	fput(state->device_file);
	iommufd_ctx_put(state->ictx);
	kfree(state);
	dev->device.provider_private = NULL;
	mutex_unlock(&cpu_accel_vfio_iommufd_lock);
}

static bool cpu_accel_vfio_admission_only_profile(struct vfio_device *vdev)
{
	struct pci_dev *pdev;
	unsigned int bar;

	if (!vdev->dev || !dev_is_pci(vdev->dev))
		return false;

	pdev = to_pci_dev(vdev->dev);
	if (pdev->vendor != PCI_VENDOR_ID_AMD ||
	    pdev->device != CPU_ACCEL_VFIO_ADMISSION_ONLY_AMD_DEVICE)
		return false;
	if (pdev->msi_cap || pdev->msix_cap)
		return false;

	for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
		if (pci_resource_len(pdev, bar))
			return false;
	}

	return !pci_resource_len(pdev, PCI_ROM_RESOURCE);
}

static int cpu_accel_vfio_validate_attach(struct cpu_accel_device *dev,
					  const struct cpu_accel_device_attach *attach)
{
	struct cpu_accel_vfio_iommufd_state *state;
	struct file *device_file;
	struct vfio_device *vdev;
	struct iommufd_ctx *ictx;
	int ret;

	if (attach->iommufd < 0 || attach->device_fd < 0)
		return -EINVAL;

	state = kzalloc_obj(*state, GFP_KERNEL);
	if (!state)
		return -ENOMEM;

	device_file = fget(attach->device_fd);
	if (!device_file) {
		ret = -EBADF;
		goto fail_state;
	}

	vdev = vfio_device_get_from_file(device_file);
	if (IS_ERR(vdev)) {
		ret = PTR_ERR(vdev);
		goto fail_file;
	}
	if (!cpu_accel_vfio_admission_only_profile(vdev)) {
		ret = -EOPNOTSUPP;
		goto fail_vdev;
	}

	ictx = iommufd_ctx_from_fd(attach->iommufd);
	if (IS_ERR(ictx)) {
		ret = PTR_ERR(ictx);
		goto fail_vdev;
	}

	if (vfio_iommufd_device_ictx(vdev) != ictx) {
		ret = -EXDEV;
		goto fail_ictx;
	}

	state->device_file = device_file;
	state->vdev = vdev;
	state->ictx = ictx;
	state->admission_only = true;

	mutex_lock(&cpu_accel_vfio_iommufd_lock);
	ret = xa_insert(&cpu_accel_vfio_iommufd_devices,
			(unsigned long)vdev, state, GFP_KERNEL);
	mutex_unlock(&cpu_accel_vfio_iommufd_lock);
	if (ret)
		goto fail_ictx;

	dev->device.provider_private = state;
	return 0;

fail_ictx:
	iommufd_ctx_put(ictx);
fail_vdev:
	vfio_device_put_registration(vdev);
fail_file:
	fput(device_file);
fail_state:
	kfree(state);
	return ret;
}

static int cpu_accel_vfio_fill_capabilities(struct cpu_accel_device *dev,
					    struct cpu_accel_device_capabilities *capabilities)
{
	const struct cpu_accel_vfio_iommufd_state *state =
		dev->device.provider_private;

	if (!state)
		return -ENOENT;

	*capabilities = (struct cpu_accel_device_capabilities){
		.device_epoch = dev->device.epoch,
		.iova_start = 0,
		.iova_end = 0,
		.iova_alignment = PAGE_SIZE,
		.max_dma_mapping_bytes = 0,
		.max_mmio_mapping_bytes = 0,
		.provider = CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD,
		.max_dma_mappings = 0,
		.max_mmio_mappings = 0,
		.supported_dma_directions = 0,
		.max_bar_index = 0,
	};
	return 0;
}

static u32 cpu_accel_vfio_supported_directions(struct cpu_accel_device *dev)
{
	(void)dev;
	return 0;
}

static int cpu_accel_vfio_map_dma(struct cpu_accel_device *dev,
				  const struct cpu_accel_region *region,
				  const struct cpu_accel_device_dma_map *map,
				  struct cpu_accel_device_mapping *mapping)
{
	const struct cpu_accel_vfio_iommufd_state *state =
		dev->device.provider_private;
	struct page *pinned[CPU_ACCEL_VFIO_PIN_CHUNK];
	unsigned long region_base = (unsigned long)region->address;
	unsigned long pinned_bytes = 0;
	unsigned int remaining = region->bytes >> PAGE_SHIFT;
	unsigned long offset = 0;
	int prot;
	int ret;

	(void)mapping;
	if (!state)
		return -ENOENT;
	if (state->admission_only)
		return -EOPNOTSUPP;
	if (!PAGE_ALIGNED(map->iova) || !PAGE_ALIGNED(region->bytes) ||
	    !region->bytes || region->bytes > 1ULL << 30)
		return -EINVAL;
	if (map->iova > U64_MAX - region->bytes)
		return -EINVAL;

	switch (map->direction) {
	case CPU_ACCEL_DMA_DIRECTION_TO_DEVICE:
		prot = IOMMU_READ;
		break;
	case CPU_ACCEL_DMA_DIRECTION_FROM_DEVICE:
		prot = IOMMU_WRITE;
		break;
	case CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL:
		prot = IOMMU_READ | IOMMU_WRITE;
		break;
	default:
		return -EINVAL;
	}

	while (remaining) {
		unsigned int chunk = min_t(unsigned int, remaining,
					   CPU_ACCEL_VFIO_PIN_CHUNK);
		unsigned int index;

		ret = vfio_pin_pages(state->vdev, map->iova + offset, chunk,
				     prot, pinned);
		if (ret < 0)
			goto fail_unpin;
		if (ret != chunk) {
			pinned_bytes += (unsigned long)ret << PAGE_SHIFT;
			ret = -EIO;
			goto fail_unpin;
		}
		pinned_bytes += (unsigned long)chunk << PAGE_SHIFT;

		for (index = 0; index < chunk; index++) {
			void *address = (void *)(region_base +
						 offset +
						 index * PAGE_SIZE);
			struct page *expected =
				vmalloc_to_page(address);

			if (!expected || pinned[index] != expected) {
				ret = -EFAULT;
				goto fail_unpin;
			}
		}

		offset += (unsigned long)chunk << PAGE_SHIFT;
		remaining -= chunk;
	}

	return 0;

fail_unpin:
	if (pinned_bytes)
		vfio_unpin_pages(state->vdev, map->iova,
				 pinned_bytes >> PAGE_SHIFT);
	return ret;
}

static int cpu_accel_vfio_unmap_dma(struct cpu_accel_device *dev,
				    const struct cpu_accel_device_mapping *mapping)
{
	const struct cpu_accel_vfio_iommufd_state *state =
		dev->device.provider_private;

	if (!state)
		return -ENOENT;
	if (!PAGE_ALIGNED(mapping->iova) || !mapping->size_bytes ||
	    !PAGE_ALIGNED(mapping->size_bytes))
		return -EINVAL;

	vfio_unpin_pages(state->vdev, mapping->iova,
			 mapping->size_bytes >> PAGE_SHIFT);
	return 0;
}

static int cpu_accel_vfio_map_mmio(struct cpu_accel_device *dev,
				   const struct cpu_accel_device_mmio_map *map,
				   struct cpu_accel_device_mapping *mapping)
{
	(void)dev;
	(void)map;
	(void)mapping;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_unmap_mmio(struct cpu_accel_device *dev,
				     struct cpu_accel_device_mapping *mapping)
{
	(void)dev;
	(void)mapping;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_mask_interrupts(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_validate_interrupt_affinity(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_signal_event(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_unmask_interrupts(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_begin_quiesce(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_end_quiesce(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_reset(struct cpu_accel_device *dev)
{
	(void)dev;
	return -EOPNOTSUPP;
}

static int cpu_accel_vfio_release(struct cpu_accel_device *dev)
{
	cpu_accel_vfio_iommufd_state_free(dev);
	return 0;
}

static const struct cpu_accel_provider_ops cpu_accel_vfio_iommufd_provider_ops = {
	.validate_attach = cpu_accel_vfio_validate_attach,
	.fill_capabilities = cpu_accel_vfio_fill_capabilities,
	.dma_supported_directions = cpu_accel_vfio_supported_directions,
	.map_dma = cpu_accel_vfio_map_dma,
	.unmap_dma = cpu_accel_vfio_unmap_dma,
	.map_mmio = cpu_accel_vfio_map_mmio,
	.unmap_mmio = cpu_accel_vfio_unmap_mmio,
	.validate_interrupt_affinity =
		cpu_accel_vfio_validate_interrupt_affinity,
	.signal_event = cpu_accel_vfio_signal_event,
	.mask_interrupts = cpu_accel_vfio_mask_interrupts,
	.unmask_interrupts = cpu_accel_vfio_unmask_interrupts,
	.begin_quiesce = cpu_accel_vfio_begin_quiesce,
	.end_quiesce = cpu_accel_vfio_end_quiesce,
	.reset = cpu_accel_vfio_reset,
	.release = cpu_accel_vfio_release,
};

static const struct cpu_accel_provider_ops * const
cpu_accel_provider_ops_table[] = {
	[CPU_ACCEL_DEVICE_PROVIDER_MOCK] = &cpu_accel_mock_provider_ops,
	[CPU_ACCEL_DEVICE_PROVIDER_VFIO_IOMMUFD] =
		&cpu_accel_vfio_iommufd_provider_ops,
};

static int cpu_accel_provider_ops_for(u32 provider,
				      const struct cpu_accel_provider_ops **ops)
{
	if (provider >= ARRAY_SIZE(cpu_accel_provider_ops_table))
		return -EINVAL;
	if (!cpu_accel_provider_ops_table[provider])
		return -EOPNOTSUPP;
	*ops = cpu_accel_provider_ops_table[provider];
	return 0;
}

static int cpu_accel_device_attach(struct cpu_accel_device *dev,
				   struct cpu_accel_device_attach *attach)
{
	const struct cpu_accel_provider_ops *ops;
	u64 epoch;
	unsigned int index;
	int ret;

	if (dev->selected_abi != CPU_ACCEL_ABI_VERSION)
		return -EOPNOTSUPP;
	if (current->mm != dev->companion_mm)
		return -EACCES;
	if (attach->flags || attach->device_epoch)
		return -EINVAL;
	for (index = 0; index < ARRAY_SIZE(attach->reserved_words); index++) {
		if (attach->reserved_words[index])
			return -EINVAL;
	}
	ret = cpu_accel_provider_ops_for(attach->provider, &ops);
	if (ret)
		return ret;
	if (dev->device.attached)
		return -EBUSY;
	if (!cpu_accel_device_domain_idle(dev))
		return -EBUSY;
	ret = ops->validate_attach(dev, attach);
	if (ret)
		return ret;

	epoch = atomic64_inc_return(&cpu_accel_device_epoch_sequence);
	if (!epoch)
		epoch = atomic64_inc_return(&cpu_accel_device_epoch_sequence);
	dev->device.attached = true;
	dev->device.provider = attach->provider;
	dev->device.ops = ops;
	dev->device.state = CPU_ACCEL_DEVICE_STATE_ATTACHED;
	dev->device.result = 0;
	dev->device.epoch = epoch;
	dev->device.attach_ns = ktime_get_ns();
	attach->device_epoch = epoch;
	return 0;
}

static int cpu_accel_device_detach(struct cpu_accel_device *dev,
				   const struct cpu_accel_device_ref *ref)
{
	int ret;

	ret = cpu_accel_device_check(dev, ref->device_epoch);
	if (ret)
		return ret;
	if (ref->flags || ref->reserved)
		return -EINVAL;
	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_ACTIVE ||
	    dev->device.state == CPU_ACCEL_DEVICE_STATE_QUIESCING)
		return -EBUSY;
	if (!cpu_accel_device_domain_idle(dev))
		return -EBUSY;
	return cpu_accel_device_clear(dev);
}

static int cpu_accel_device_get_capabilities(
		struct cpu_accel_device *dev,
		struct cpu_accel_device_capabilities *capabilities)
{
	unsigned int index;
	int ret;

	ret = cpu_accel_device_check(dev, capabilities->device_epoch);
	if (ret)
		return ret;
	if (capabilities->reserved || capabilities->flags)
		return -EINVAL;
	for (index = 0; index < ARRAY_SIZE(capabilities->reserved_words);
	     index++) {
		if (capabilities->reserved_words[index])
			return -EINVAL;
	}
	ret = dev->device.ops->fill_capabilities(dev, capabilities);
	if (ret)
		return ret;
	return 0;
}

static bool cpu_accel_device_iova_overlaps(
		const struct cpu_accel_device_mapping *mapping,
		u64 iova, u64 size_bytes)
{
	u64 mapping_end;
	u64 new_end;

	if (mapping->iova > U64_MAX - mapping->size_bytes + 1)
		return true;
	if (iova > U64_MAX - size_bytes + 1)
		return true;
	mapping_end = mapping->iova + mapping->size_bytes;
	new_end = iova + size_bytes;
	return mapping->iova < new_end && iova < mapping_end;
}

static int cpu_accel_device_dma_map(struct cpu_accel_device *dev,
				    struct cpu_accel_device_dma_map *map)
{
	struct cpu_accel_device_mapping *mapping = NULL;
	struct cpu_accel_region *region;
	unsigned int dma_mapping_count = 0;
	unsigned int index;
	int ret;

	ret = cpu_accel_device_check(dev, map->device_epoch);
	if (ret)
		return ret;
	if (map->flags || map->mapping_id)
		return -EINVAL;
	for (index = 0; index < ARRAY_SIZE(map->reserved_words); index++) {
		if (map->reserved_words[index])
			return -EINVAL;
	}
	if (!cpu_accel_device_domain_idle(dev))
		return -EBUSY;
	if (map->direction > CPU_ACCEL_DMA_DIRECTION_BIDIRECTIONAL ||
	    !(dev->device.ops->dma_supported_directions(dev) &
	      (1U << map->direction)))
		return -EINVAL;
	if (!map->region_id || map->region_id > CPU_ACCEL_MAX_REGIONS)
		return -ENOENT;

	mutex_lock(&dev->region_lock);
	region = cpu_accel_region_find(dev, map->region_id);
	if (!region) {
		mutex_unlock(&dev->region_lock);
		return -ENOENT;
	}
	if (region->type != CPU_ACCEL_REGION_TYPE_WORKLOAD ||
	    !region->attached ||
	    region->state != CPU_ACCEL_REGION_ATTACHED ||
	    atomic_read(&region->manager_mappings) != 1) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	mutex_unlock(&dev->region_lock);

	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		struct cpu_accel_device_mapping *candidate =
			&dev->device.mappings[index];

		if (candidate->live &&
		    candidate->mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA) {
			dma_mapping_count++;
			if (candidate->region_id == map->region_id)
				return -EINVAL;
			if (cpu_accel_device_iova_overlaps(candidate,
							   map->iova,
							   region->bytes))
				return -EINVAL;
		}
		if (!mapping && !candidate->live)
			mapping = candidate;
	}
	if (dma_mapping_count >= CPU_ACCEL_MAX_DEVICE_DMA_MAPPINGS)
		return -EBUSY;
	if (!mapping)
		return -EBUSY;

	mapping->mapping_id = mapping - dev->device.mappings + 1;
	mapping->mapping_type = CPU_ACCEL_DEVICE_MAPPING_DMA;
	mapping->present = true;
	ret = dev->device.ops->map_dma(dev, region, map, mapping);
	if (ret) {
		memset(mapping, 0, sizeof(*mapping));
		return ret;
	}

	mapping->iova = map->iova;
	mapping->size_bytes = region->bytes;
	mapping->mapping_state = CPU_ACCEL_DEVICE_MAPPING_MAPPED;
	mapping->direction = map->direction;
	mapping->region_id = map->region_id;
	mapping->live = true;
	map->mapping_id = mapping->mapping_id;

	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_ATTACHED) {
		dev->device.state = CPU_ACCEL_DEVICE_STATE_PREPARED;
		dev->device.prepare_ns = ktime_get_ns();
	}
	return 0;
}

static int cpu_accel_device_mapping_unmap(
		struct cpu_accel_device *dev,
		const struct cpu_accel_device_mapping_ref *ref,
		u32 mapping_type)
{
	struct cpu_accel_device_mapping *mapping;
	int ret;

	ret = cpu_accel_device_check(dev, ref->device_epoch);
	if (ret)
		return ret;
	if (ref->flags)
		return -EINVAL;
	if (!ref->mapping_id ||
	    ref->mapping_id > ARRAY_SIZE(dev->device.mappings))
		return -ENOENT;

	mapping = &dev->device.mappings[ref->mapping_id - 1];
	if (!mapping->present)
		return -ENOENT;
	if (mapping->mapping_type != mapping_type)
		return -EINVAL;
	if (!mapping->live)
		return -EALREADY;
	if (!cpu_accel_device_domain_idle(dev))
		return -EBUSY;

	if (mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA)
		ret = dev->device.ops->unmap_dma(dev, mapping);
	else
		ret = dev->device.ops->unmap_mmio(dev, mapping);
	if (ret)
		return ret;

	mapping->mapping_state = CPU_ACCEL_DEVICE_MAPPING_REMOVED;
	mapping->live = false;
	return 0;
}

static int cpu_accel_device_mmio_map(struct cpu_accel_device *dev,
				     struct cpu_accel_device_mmio_map *map)
{
	struct cpu_accel_device_mapping *mapping = NULL;
	unsigned int mmio_mapping_count = 0;
	unsigned int index;
	int ret;

	ret = cpu_accel_device_check(dev, map->device_epoch);
	if (ret)
		return ret;
	if (map->flags || map->mapping_id || map->mmap_token)
		return -EINVAL;
	for (index = 0; index < ARRAY_SIZE(map->reserved_words); index++) {
		if (map->reserved_words[index])
			return -EINVAL;
	}
	if (!cpu_accel_device_domain_idle(dev))
		return -EBUSY;

	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		struct cpu_accel_device_mapping *candidate =
			&dev->device.mappings[index];

		if (candidate->live &&
		    candidate->mapping_type == CPU_ACCEL_DEVICE_MAPPING_MMIO) {
			mmio_mapping_count++;
			if (candidate->bar_index == map->bar_index &&
			    candidate->worker_index == map->worker_index)
				return -EINVAL;
		}
		if (!mapping && !candidate->live)
			mapping = candidate;
	}
	if (mmio_mapping_count >= CPU_ACCEL_MAX_DEVICE_MMIO_MAPPINGS)
		return -EBUSY;
	if (!mapping)
		return -EBUSY;

	mapping->mapping_id = mapping - dev->device.mappings + 1;
	mapping->mapping_type = CPU_ACCEL_DEVICE_MAPPING_MMIO;
	mapping->present = true;
	ret = dev->device.ops->map_mmio(dev, map, mapping);
	if (ret) {
		memset(mapping, 0, sizeof(*mapping));
		return ret;
	}

	mapping->size_bytes = map->size_bytes;
	mapping->bar_index = map->bar_index;
	mapping->worker_index = map->worker_index;
	mapping->mapping_state = CPU_ACCEL_DEVICE_MAPPING_MAPPED;
	mapping->live = true;
	map->mapping_id = mapping->mapping_id;
	map->mmap_token = mapping->mmap_token;

	if (dev->device.state == CPU_ACCEL_DEVICE_STATE_ATTACHED) {
		dev->device.state = CPU_ACCEL_DEVICE_STATE_PREPARED;
		dev->device.prepare_ns = ktime_get_ns();
	}
	return 0;
}

static int cpu_accel_device_mapping_info(
		struct cpu_accel_device *dev,
		struct cpu_accel_device_mapping_info *info)
{
	const struct cpu_accel_device_mapping *mapping;
	unsigned int index;
	int ret;

	ret = cpu_accel_device_check(dev, info->device_epoch);
	if (ret)
		return ret;
	for (index = 0; index < ARRAY_SIZE(info->reserved_words); index++) {
		if (info->reserved_words[index])
			return -EINVAL;
	}
	if (!info->mapping_id ||
	    info->mapping_id > ARRAY_SIZE(dev->device.mappings))
		return -ENOENT;

	mapping = &dev->device.mappings[info->mapping_id - 1];
	if (!mapping->present)
		return -ENOENT;

	*info = (struct cpu_accel_device_mapping_info){
		.device_epoch = dev->device.epoch,
		.iova = mapping->iova,
		.size_bytes = mapping->size_bytes,
		.mmap_token = mapping->mmap_token,
		.mapping_id = mapping->mapping_id,
		.mapping_type = mapping->mapping_type,
		.mapping_state = mapping->mapping_state,
		.direction = mapping->direction,
		.region_id = mapping->region_id,
		.bar_index = mapping->bar_index,
		.worker_index = mapping->worker_index,
	};
	return 0;
}

static int cpu_accel_device_status(struct cpu_accel_device *dev,
				   struct cpu_accel_device_status *status)
{
	const struct cpu_accel_provider_ops *ops = dev->device.ops;
	unsigned int dma_mappings = 0;
	unsigned int mmio_mappings = 0;
	unsigned int index;
	int ret;

	ret = cpu_accel_device_check(dev, status->device_epoch);
	if (ret)
		return ret;
	if (status->reserved)
		return -EINVAL;
	for (index = 0; index < ARRAY_SIZE(status->reserved_words); index++) {
		if (status->reserved_words[index])
			return -EINVAL;
	}
	if (READ_ONCE(cpu_accel_mock_provider_signal_active_event)) {
		WRITE_ONCE(cpu_accel_mock_provider_signal_active_event, 0);
		if (dev->device.state != CPU_ACCEL_DEVICE_STATE_ACTIVE)
			return -EBUSY;
		if (!ops || !ops->signal_event)
			return -EOPNOTSUPP;
		ret = ops->signal_event(dev);
		if (ret)
			return ret;
	}
	for (index = 0; index < ARRAY_SIZE(dev->device.mappings); index++) {
		const struct cpu_accel_device_mapping *mapping =
			&dev->device.mappings[index];

		if (!mapping->live)
			continue;
		if (mapping->mapping_type == CPU_ACCEL_DEVICE_MAPPING_DMA)
			dma_mappings++;
		else
			mmio_mappings++;
	}
	*status = (struct cpu_accel_device_status){
		.device_epoch = dev->device.epoch,
		.attach_ns = dev->device.attach_ns,
		.prepare_ns = dev->device.prepare_ns,
		.active_ns = dev->device.active_ns,
		.terminal_ns = dev->device.terminal_ns,
		.provider = dev->device.provider,
		.state = dev->device.state,
		.dma_mapping_count = dma_mappings,
		.mmio_mapping_count = mmio_mappings,
		.result = dev->device.result,
	};
	return 0;
}

static int cpu_accel_free_workload(struct cpu_accel_worker *worker)
{
	if (worker->work_region_allocated)
		kfree(worker->work_region.address);
	worker->work_region.address = NULL;
	worker->work_region.bytes = 0;
	worker->work_region_allocated = false;
	return 0;
}

static int cpu_accel_prepare_workload(struct cpu_accel_worker *worker,
				       const struct cpu_accel_config *config)
{
	void *buffer;
	size_t bytes;
	size_t size;

	if (config->workload == CPU_ACCEL_WORKLOAD_TIMESTAMP)
		return cpu_accel_free_workload(worker);
	if (cpu_accel_user_workload(config->workload))
		return cpu_accel_free_workload(worker);
	if (config->workload != CPU_ACCEL_WORKLOAD_MEMMOVE ||
	    config->work_bytes < 64 ||
	    config->work_bytes > CPU_ACCEL_MAX_MEMMOVE_WORK_BYTES)
		return -EINVAL;

	bytes = (size_t)config->work_bytes;
	size = bytes * 2;
	buffer = kmalloc(size, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;

	/* Touch both halves before the accelerator entry point runs. */
	memset(buffer, 0xa5, bytes);
	memset((char *)buffer + bytes, 0x5a, bytes);
	if (cpu_accel_free_workload(worker)) {
		kfree(buffer);
		return -EBUSY;
	}
	worker->work_region.address = buffer;
	worker->work_region.bytes = size;
	worker->work_region_allocated = true;
	return 0;
}

static struct cpu_accel_worker *
cpu_accel_workqueue_target_active(struct cpu_accel_device *dev, int cpu)
{
	struct cpu_accel_worker *worker = cpu_accel_worker_for_cpu(dev, cpu);

	if (worker && atomic_read(&worker->running))
		return worker;
	return NULL;
}

static void cpu_accel_workqueue_queue(void *data, int req_cpu,
				      struct pool_workqueue *pwq,
				      struct work_struct *work)
{
	struct cpu_accel_device *dev = data;

	(void)pwq;
	(void)work;
	{
		struct cpu_accel_worker *worker =
			cpu_accel_workqueue_target_active(dev, req_cpu);

		if (worker)
			atomic64_inc(&worker->workqueue_queued);
	}
}

static void cpu_accel_workqueue_execute_start(void *data,
					       struct work_struct *work)
{
	struct cpu_accel_device *dev = data;

	(void)work;
	{
		struct cpu_accel_worker *worker =
			cpu_accel_workqueue_target_active(dev,
					raw_smp_processor_id());

		if (worker)
			atomic64_inc(&worker->workqueue_executed);
	}
}

static int cpu_accel_register_tracepoints(void)
{
	int ret;

	ret = register_trace_workqueue_queue_work(cpu_accel_workqueue_queue,
						  &cpu_accel);
	if (ret)
		return ret;

	ret = register_trace_workqueue_execute_start(
		cpu_accel_workqueue_execute_start, &cpu_accel);
	if (ret)
		goto out_queue_work;

#ifdef CONFIG_X86
	ret = register_trace_cpu_accel_process_exit_early(
			cpu_accel_owner_exit_early, NULL);
	if (ret)
		goto out_execute_start;

	ret = register_trace_sched_process_exit(cpu_accel_owner_death, NULL);
	if (ret)
		goto out_exit_early;
#endif
	return 0;
#ifdef CONFIG_X86
out_exit_early:
	unregister_trace_cpu_accel_process_exit_early(
			cpu_accel_owner_exit_early, NULL);
out_execute_start:
	unregister_trace_workqueue_execute_start(
		cpu_accel_workqueue_execute_start, &cpu_accel);
#endif
out_queue_work:
	unregister_trace_workqueue_queue_work(cpu_accel_workqueue_queue,
					      &cpu_accel);
	return ret;
}

static void cpu_accel_unregister_tracepoints(void)
{
#ifdef CONFIG_X86
	unregister_trace_sched_process_exit(cpu_accel_owner_death, NULL);
	unregister_trace_cpu_accel_process_exit_early(
			cpu_accel_owner_exit_early, NULL);
#endif
	unregister_trace_workqueue_execute_start(
		cpu_accel_workqueue_execute_start, &cpu_accel);
	unregister_trace_workqueue_queue_work(cpu_accel_workqueue_queue,
					      &cpu_accel);
	tracepoint_synchronize_unregister();
}

static void cpu_accel_watchdog(struct timer_list *timer)
{
	struct cpu_accel_worker *worker =
		container_of(timer, struct cpu_accel_worker, watchdog_timer);

	if (!atomic_read(&worker->enter_requested))
		return;

	atomic_set(&worker->watchdog_fired, 1);
	atomic_set(&worker->stop_requested, 1);
	WRITE_ONCE(worker->shared->stop_requested, 1);
}

static void cpu_accel_reset_shared(struct cpu_accel_device *dev)
{
	memset(dev->shared, 0, CPU_ACCEL_MAP_SIZE);
	dev->domain_result = 0;
	dev->shared->abi_version = dev->selected_abi;
	dev->shared->struct_size = sizeof(*dev->shared);
	dev->shared->layout_fingerprint = CPU_ACCEL_LAYOUT_FINGERPRINT();
	dev->shared->backend = cpu_accel_backend_id();
	dev->shared->backend_flags = 0;
	dev->shared->recovery_state = CPU_ACCEL_RECOVERY_NONE;
	dev->shared->mode = CPU_ACCEL_MODE_LINUX;
	dev->shared->workload = CPU_ACCEL_WORKLOAD_TIMESTAMP;
	cpu_accel_state_write(dev, CPU_ACCEL_STATE_IDLE);
}

static void cpu_accel_reset_worker_shared(struct cpu_accel_worker *worker)
{
	memset(worker->shared, 0, CPU_ACCEL_MAP_SIZE);
	worker->shared->abi_version = CPU_ACCEL_ABI_VERSION;
	worker->shared->struct_size = sizeof(*worker->shared);
	worker->shared->layout_fingerprint = CPU_ACCEL_LAYOUT_FINGERPRINT();
	worker->shared->backend =
		cpu_accel_backend_id_for_workload(worker->config.workload);
	worker->shared->backend_flags =
		cpu_accel_backend_flags_for_workload(worker->config.workload);
	worker->shared->recovery_state = CPU_ACCEL_RECOVERY_NONE;
	worker->shared->mode = CPU_ACCEL_MODE_LINUX;
	worker->shared->workload = worker->config.workload;
	worker->shared->cpu = worker->config.cpu;
	worker->shared->flags = worker->config.flags;
	worker->shared->duration_ns = worker->config.duration_ns;
	worker->shared->period_ns = worker->config.period_ns;
	cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_IDLE);
}

static void cpu_accel_domain_try_finish(struct cpu_accel_device *dev)
{
	unsigned int terminal = atomic_read(&dev->domain_terminal);
	unsigned int joined = atomic_read(&dev->domain_joined);
	u64 start_ns = U64_MAX;
	u64 end_ns = 0;
	u32 state = CPU_ACCEL_STATE_COMPLETE;
	unsigned int index;
	int result = 0;

	if (!dev->domain_config.cpu_count ||
	    terminal != dev->domain_config.cpu_count)
		return;
	if (joined != dev->domain_config.cpu_count)
		return;

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];
		u32 worker_state = READ_ONCE(worker->shared->state);

		result = worker->lifecycle_ret ? worker->lifecycle_ret : result;
		if (worker->shared->start_ns)
			start_ns = min_t(u64, start_ns,
					 worker->shared->start_ns);
		end_ns = max_t(u64, end_ns, worker->shared->end_ns);
		if (worker_state == CPU_ACCEL_STATE_ERROR)
			state = CPU_ACCEL_STATE_ERROR;
		else if (worker_state == CPU_ACCEL_STATE_WATCHDOG &&
			 state != CPU_ACCEL_STATE_ERROR)
			state = CPU_ACCEL_STATE_WATCHDOG;
		else if (worker_state == CPU_ACCEL_STATE_ESCAPED &&
			 state != CPU_ACCEL_STATE_ERROR &&
			 state != CPU_ACCEL_STATE_WATCHDOG)
			state = CPU_ACCEL_STATE_ESCAPED;
		else if (worker_state == CPU_ACCEL_STATE_STOPPED &&
			 state == CPU_ACCEL_STATE_COMPLETE)
			state = CPU_ACCEL_STATE_STOPPED;
	}

	{
		bool device_failed = state == CPU_ACCEL_STATE_ERROR ||
			state == CPU_ACCEL_STATE_WATCHDOG ||
			state == CPU_ACCEL_STATE_ESCAPED;
		int device_ret = cpu_accel_device_terminal(dev, device_failed);

		if (device_ret) {
			if (!result)
				result = device_ret;
			state = CPU_ACCEL_STATE_ERROR;
		}
	}

	dev->domain_result = result;
	dev->domain_running = false;
	WRITE_ONCE(dev->shared->start_ns, start_ns == U64_MAX ? 0 : start_ns);
	WRITE_ONCE(dev->shared->end_ns, end_ns);
	WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_LINUX);
	smp_wmb();
	cpu_accel_state_write(dev, state);
}

static void cpu_accel_observation_begin(struct cpu_accel_observation *obs)
{
	obs->cpu = smp_processor_id();
	obs->lifecycle_entry_ns = ktime_get_mono_fast_ns();
	obs->irq_entry = kstat_cpu_irqs_sum(obs->cpu);
	obs->softirq_entry = kstat_cpu_softirqs_sum(obs->cpu);
	obs->timer_softirq_entry = kstat_softirqs_cpu(TIMER_SOFTIRQ, obs->cpu);
	obs->hrtimer_softirq_entry = kstat_softirqs_cpu(HRTIMER_SOFTIRQ, obs->cpu);
	obs->rcu_softirq_entry = kstat_softirqs_cpu(RCU_SOFTIRQ, obs->cpu);
	obs->sched_softirq_entry = kstat_softirqs_cpu(SCHED_SOFTIRQ, obs->cpu);
	obs->context_switches_entry = READ_ONCE(current->nvcsw) +
		READ_ONCE(current->nivcsw);
	obs->arch_irq_entry = cpu_accel_arch_irq_count(obs->cpu);
	obs->arch_ipi_entry = cpu_accel_arch_ipi_count(obs->cpu);
	obs->arch_tlb_entry = cpu_accel_arch_tlb_count(obs->cpu);
	obs->arch_tlb_shootdown_targets_entry =
		cpu_accel_arch_tlb_shootdown_targets(obs->cpu);
	obs->arch_reschedule_deferred_entry =
		cpu_accel_arch_reschedule_deferred(obs->cpu);
	obs->arch_call_function_deferred_entry =
		cpu_accel_arch_call_function_deferred(obs->cpu);
	obs->arch_nmi_entry = cpu_accel_arch_nmi_count(obs->cpu);
	obs->arch_mce_exception_entry =
		cpu_accel_arch_mce_exception_count(obs->cpu);
	obs->arch_mce_poll_entry = cpu_accel_arch_mce_poll_count(obs->cpu);
	obs->need_resched_entry = need_resched();
	obs->softirq_pending_entry = local_softirq_pending();
	obs->preempt_count_entry = preempt_count();
	obs->need_resched_samples = 0;
}

static void cpu_accel_observation_finish(struct cpu_accel_worker *worker,
					 struct cpu_accel_observation *obs)
{
	struct cpu_accel_shared *shared = worker->shared;
	u64 now = ktime_get_mono_fast_ns();
	u64 irq_count = kstat_cpu_irqs_sum(obs->cpu);
	u64 softirq_count = kstat_cpu_softirqs_sum(obs->cpu);
	u64 timer_softirq_count = kstat_softirqs_cpu(TIMER_SOFTIRQ,
		obs->cpu);
	u64 hrtimer_softirq_count = kstat_softirqs_cpu(HRTIMER_SOFTIRQ,
		obs->cpu);
	u64 rcu_softirq_count = kstat_softirqs_cpu(RCU_SOFTIRQ, obs->cpu);
	u64 sched_softirq_count = kstat_softirqs_cpu(SCHED_SOFTIRQ,
		obs->cpu);
	u64 context_switches = READ_ONCE(current->nvcsw) +
		READ_ONCE(current->nivcsw);
	u64 arch_irq_count = cpu_accel_arch_irq_count(obs->cpu);
	u64 arch_ipi_count = cpu_accel_arch_ipi_count(obs->cpu);
	u64 arch_tlb_count = cpu_accel_arch_tlb_count(obs->cpu);
	u64 arch_tlb_shootdown_targets =
		cpu_accel_arch_tlb_shootdown_targets(obs->cpu);
	u64 arch_reschedule_deferred =
		cpu_accel_arch_reschedule_deferred(obs->cpu);
	u64 arch_call_function_deferred =
		cpu_accel_arch_call_function_deferred(obs->cpu);
	u64 arch_nmi_count = cpu_accel_arch_nmi_count(obs->cpu);
	u64 arch_mce_exception_count =
		cpu_accel_arch_mce_exception_count(obs->cpu);
	u64 arch_mce_poll_count = cpu_accel_arch_mce_poll_count(obs->cpu);
	u64 irq_delta = cpu_accel_counter_delta(irq_count, obs->irq_entry);
	u64 softirq_delta = cpu_accel_counter_delta(softirq_count,
		obs->softirq_entry);
	u64 context_switch_delta = cpu_accel_counter_delta(context_switches,
		obs->context_switches_entry);
	u64 arch_irq_delta = cpu_accel_counter_delta(arch_irq_count,
		obs->arch_irq_entry);
	u64 arch_ipi_delta = cpu_accel_counter_delta(arch_ipi_count,
		obs->arch_ipi_entry);
	u64 arch_tlb_delta = cpu_accel_counter_delta(arch_tlb_count,
		obs->arch_tlb_entry);
	u64 arch_tlb_shootdown_targets_delta = cpu_accel_counter_delta(
		arch_tlb_shootdown_targets,
		obs->arch_tlb_shootdown_targets_entry);
	u64 arch_reschedule_deferred_delta =
		cpu_accel_counter_delta(arch_reschedule_deferred,
					obs->arch_reschedule_deferred_entry);
	u64 arch_call_function_deferred_delta =
		cpu_accel_counter_delta(arch_call_function_deferred,
					obs->arch_call_function_deferred_entry);
	u64 arch_nmi_delta = cpu_accel_counter_delta(arch_nmi_count,
						     obs->arch_nmi_entry);
	u64 arch_mce_exception_delta =
		cpu_accel_counter_delta(arch_mce_exception_count,
					obs->arch_mce_exception_entry);
	u64 arch_mce_poll_delta =
		cpu_accel_counter_delta(arch_mce_poll_count,
					obs->arch_mce_poll_entry);
	u64 timer_softirq_delta = cpu_accel_counter_delta(timer_softirq_count,
		obs->timer_softirq_entry);
	u64 hrtimer_softirq_delta = cpu_accel_counter_delta(hrtimer_softirq_count,
		obs->hrtimer_softirq_entry);
	u64 rcu_softirq_delta = cpu_accel_counter_delta(rcu_softirq_count,
		obs->rcu_softirq_entry);
	u64 sched_softirq_delta = cpu_accel_counter_delta(sched_softirq_count,
		obs->sched_softirq_entry);
	u32 exit_cpu = smp_processor_id();

	shared->lifecycle_entry_ns = obs->lifecycle_entry_ns;
	shared->lifecycle_exit_ns = now;
	shared->irq_count = irq_delta;
	shared->irq_quarantined = worker->irq_quarantined;
	shared->irq_quarantine_blockers = worker->irq_quarantine_blockers;
	shared->softirq_count = softirq_delta;
	shared->timer_softirq_count = timer_softirq_delta;
	shared->hrtimer_softirq_count = hrtimer_softirq_delta;
	shared->rcu_softirq_count = rcu_softirq_delta;
	shared->sched_softirq_count = sched_softirq_delta;
	shared->workqueue_queued = atomic64_read(&worker->workqueue_queued);
	shared->workqueue_executed = atomic64_read(&worker->workqueue_executed);
	shared->context_switches = context_switch_delta;
	shared->need_resched_samples = obs->need_resched_samples;
	shared->arch_irq_count = arch_irq_delta;
	shared->arch_ipi_count = arch_ipi_delta;
	shared->arch_tlb_count = arch_tlb_delta;
	shared->arch_tlb_shootdown_targets =
		arch_tlb_shootdown_targets_delta;
	shared->arch_reschedule_deferred = arch_reschedule_deferred_delta;
	shared->arch_call_function_deferred = arch_call_function_deferred_delta;
	shared->arch_nmi_count = arch_nmi_delta;
	shared->arch_mce_exception_count = arch_mce_exception_delta;
	shared->arch_mce_poll_count = arch_mce_poll_delta;
	shared->need_resched_entry = obs->need_resched_entry;
	shared->need_resched_exit = need_resched();
	shared->softirq_pending_entry = obs->softirq_pending_entry;
	shared->softirq_pending_exit = local_softirq_pending();
	shared->preempt_count_entry = obs->preempt_count_entry;
	shared->preempt_count_exit = preempt_count();
	shared->arch_counters_valid = cpu_accel_arch_counters_valid();
	shared->lifecycle_cpu_entry = obs->cpu;
	shared->lifecycle_cpu_exit = exit_cpu;
	shared->migration_detected = obs->cpu != exit_cpu;
}

#ifdef CONFIG_X86
#define CPU_ACCEL_MAX_USER_IMAGE_BYTES	(4UL * 1024UL * 1024UL)
#define CPU_ACCEL_MAX_USER_STACK_BYTES	(1UL * 1024UL * 1024UL)
#define CPU_ACCEL_MAX_USER_RECLAIM_BYTES	(64UL * 1024UL * 1024UL)

static int cpu_accel_validate_user_range(struct mm_struct *mm,
					unsigned long start, unsigned long bytes,
					unsigned long required_flags)
{
	unsigned long addr = start;
	unsigned long end;

	if (!bytes || bytes > ULONG_MAX - start ||
	    !access_ok((void __user *)start, bytes))
		return -EINVAL;
	end = start + bytes;
	while (addr < end) {
		struct vm_area_struct *vma = vma_lookup(mm, addr);
		unsigned long next;

		if (!vma || addr < vma->vm_start ||
		    (vma->vm_flags & required_flags) != required_flags ||
		    (required_flags & VM_EXEC && vma->vm_flags & VM_WRITE))
			return -EACCES;
		next = min(end, vma->vm_end);
		if (next <= addr)
			return -EFAULT;
		addr = next;
	}
	return 0;
}

static bool cpu_accel_vma_has_permissions(struct vm_area_struct *vma,
					  vm_flags_t required,
					  vm_flags_t forbidden)
{
	return (vma->vm_flags & required) == required &&
		!(vma->vm_flags & forbidden);
}

static bool cpu_accel_region_vma_permissions_match(
		struct vm_area_struct *vma, struct cpu_accel_region *region,
		bool manager)
{
	vm_flags_t permission_mask =
		VM_READ | VM_WRITE | VM_EXEC | VM_SHARED;
	vm_flags_t allowed = VM_SHARED;

	if (vma->vm_end - vma->vm_start != region->bytes ||
	    vma->vm_pgoff != (region->token >> PAGE_SHIFT))
		return false;
	allowed |= (manager && (region->permissions &
			 CPU_ACCEL_REGION_PERM_MANAGER_READ)) ||
	    (!manager && (region->permissions &
			  CPU_ACCEL_REGION_PERM_OWNER_READ)) ? VM_READ : 0;
	allowed |= (manager && (region->permissions &
			 CPU_ACCEL_REGION_PERM_MANAGER_WRITE)) ||
	    (!manager && (region->permissions &
			  CPU_ACCEL_REGION_PERM_OWNER_WRITE)) ? VM_WRITE : 0;
	return (vma->vm_flags & permission_mask) == allowed;
}

static bool cpu_accel_region_vma_matches(struct vm_area_struct *vma,
					 struct cpu_accel_region *region,
					 bool manager)
{
	struct cpu_accel_region_vma *region_vma = vma->vm_private_data;

	if (!region_vma || region_vma->region != region ||
	    region_vma->manager != manager)
		return false;

	return cpu_accel_region_vma_permissions_match(vma, region, manager);
}

static bool cpu_accel_mmio_vma_matches(struct vm_area_struct *vma,
				       struct cpu_accel_device *dev,
				       const struct cpu_accel_worker *worker)
{
	const struct cpu_accel_device_mapping *mapping = vma->vm_private_data;
	vm_flags_t permission_mask =
		VM_READ | VM_WRITE | VM_EXEC | VM_SHARED;

	if (vma->vm_ops != &cpu_accel_mmio_vm_ops ||
	    !vma->vm_file || vma->vm_file->private_data != dev || !mapping ||
	    !mapping->live ||
	    mapping->mapping_type != CPU_ACCEL_DEVICE_MAPPING_MMIO ||
	    mapping->mapping_state != CPU_ACCEL_DEVICE_MAPPING_MAPPED ||
	    mapping->worker_index != worker->index ||
	    mapping->size_bytes != vma->vm_end - vma->vm_start ||
	    mapping->mmap_token != ((u64)vma->vm_pgoff << PAGE_SHIFT))
		return false;

	return (vma->vm_flags & permission_mask) ==
		(VM_READ | VM_WRITE | VM_SHARED) &&
		!(vma->vm_flags & VM_MAYEXEC);
}

static int cpu_accel_validate_control_and_regions(struct cpu_accel_device *dev,
						  struct mm_struct *mm,
						  const struct cpu_accel_worker *worker)
{
	struct cpu_accel_region *expected_regions[3] = {
		worker->workload_region,
		worker->input_queue_region,
		worker->output_queue_region,
	};
	bool region_found[3] = {
		!expected_regions[0],
		!expected_regions[1],
		!expected_regions[2],
	};
	struct vm_area_struct *vma;
	bool control_found = false;
	bool worker_control_found = false;
	bool mmio_found = false;
	unsigned int index;

	VMA_ITERATOR(vmi, mm, 0);
	for_each_vma(vmi, vma) {
		struct cpu_accel_region_vma *region_vma;

		if (vma->vm_ops == &cpu_accel_control_vm_ops &&
		    vma->vm_file && vma->vm_file->private_data == dev &&
		    vma->vm_end - vma->vm_start == CPU_ACCEL_MAP_SIZE &&
		    cpu_accel_vma_has_permissions(vma, VM_READ | VM_SHARED,
						  VM_WRITE | VM_EXEC)) {
			bool worker_mapping = false;

			if (!vma->vm_pgoff) {
				if (control_found)
					return -EACCES;
				control_found = true;
				continue;
			}
			for (unsigned int index = 0;
			     index < dev->domain_config.cpu_count; index++) {
				if ((vma->vm_pgoff << PAGE_SHIFT) !=
				    dev->workers[index]->mmap_token)
					continue;
				worker_mapping = true;
				break;
			}
			if (!worker_mapping || worker_control_found)
				return -EACCES;
			worker_control_found = true;
			continue;
		}
		if (cpu_accel_mmio_vma_matches(vma, dev, worker)) {
			if (mmio_found)
				return -EACCES;
			mmio_found = true;
			continue;
		}
		if (vma->vm_ops != &cpu_accel_region_vm_ops ||
		    !vma->vm_file || vma->vm_file->private_data != dev)
			continue;
		region_vma = vma->vm_private_data;
		if (!region_vma || region_vma->manager)
			return -EACCES;
		for (index = 0; index < ARRAY_SIZE(expected_regions); index++) {
			if (!expected_regions[index] ||
			    region_vma->region != expected_regions[index])
				continue;
			if (region_found[index] ||
			    !cpu_accel_region_vma_matches(
					vma, expected_regions[index], false))
				return -EACCES;
			region_found[index] = true;
			break;
		}
		if (index == ARRAY_SIZE(expected_regions))
			return -EACCES;
	}

	if ((control_found && worker_control_found) ||
	    (!control_found && !worker_control_found) ||
	    !region_found[0] || !region_found[1] || !region_found[2])
		return -EACCES;
	return 0;
}

static int cpu_accel_validate_user_vma_set(struct cpu_accel_device *dev,
					  struct mm_struct *mm,
					  unsigned long image_start,
					  unsigned long image_end,
					  unsigned long stack_start,
					  unsigned long stack_end,
					  unsigned long rseq_start,
					  unsigned long rseq_end,
						  unsigned long reclaim_page,
						  const struct cpu_accel_worker *worker)
{
	struct vm_area_struct *vma;
	VMA_ITERATOR(vmi, mm, 0);
	bool image_found = false;
	bool stack_found = false;
	int ret;
	bool rseq_found = !rseq_start;
	bool reclaim_found = !reclaim_page;

	for_each_vma(vmi, vma) {
		bool contains_rseq = rseq_start &&
			vma->vm_start <= rseq_start && vma->vm_end >= rseq_end;

		if (contains_rseq) {
			if (!cpu_accel_vma_has_permissions(vma,
							 VM_READ | VM_WRITE,
							 VM_EXEC | VM_SHARED))
				return -EACCES;
			rseq_found = true;
		}

		/* This fixed architecture mapping cannot be removed by munmap(). */
		if (vma->vm_start == VSYSCALL_ADDR &&
		    vma->vm_end == VSYSCALL_ADDR + PAGE_SIZE && !vma->vm_file &&
		    cpu_accel_vma_has_permissions(vma, VM_EXEC,
						 VM_READ | VM_WRITE))
			continue;
		if (vma->vm_start == image_start && vma->vm_end == image_end &&
		    vma->vm_file &&
		    cpu_accel_vma_has_permissions(vma, VM_READ | VM_EXEC,
						 VM_WRITE | VM_SHARED)) {
			image_found = true;
			continue;
		}
		if (vma->vm_start == stack_start && vma->vm_end == stack_end &&
		    !vma->vm_file &&
		    cpu_accel_vma_has_permissions(vma, VM_READ | VM_WRITE,
						 VM_EXEC | VM_SHARED)) {
			stack_found = true;
			continue;
		}
		if (reclaim_page && vma->vm_start == reclaim_page &&
		    vma->vm_end > reclaim_page &&
		    vma->vm_end - reclaim_page <=
				CPU_ACCEL_MAX_USER_RECLAIM_BYTES && vma->vm_file &&
		    vma->vm_file->f_inode &&
		    S_ISREG(file_inode(vma->vm_file)->i_mode) &&
		    cpu_accel_vma_has_permissions(vma, VM_READ,
						  VM_WRITE | VM_EXEC | VM_IO |
						  VM_PFNMAP) &&
		    (vma->vm_flags & (VM_MAYSHARE | VM_MAYWRITE))) {
			/* Accept read-only shared and private regular-file mappings. */
			reclaim_found = true;
			continue;
		}
		if (vma->vm_ops == &cpu_accel_control_vm_ops ||
		    vma->vm_ops == &cpu_accel_region_vm_ops) {
			continue;
		}
		if (cpu_accel_mmio_vma_matches(vma, dev, worker))
			continue;
		if (rseq_start && vma->vm_start == rseq_start &&
		    vma->vm_end == rseq_end &&
		    cpu_accel_vma_has_permissions(vma, VM_READ | VM_WRITE,
						 VM_EXEC | VM_SHARED)) {
			/* The user-return RSEQ slowpath may update this page. */
			rseq_found = true;
			continue;
		}

		return -EACCES;
	}

	ret = cpu_accel_validate_control_and_regions(dev, mm, worker);
	if (ret)
		return ret;

	return image_found && stack_found &&
		rseq_found && reclaim_found ? 0 : -EACCES;
}

static void cpu_accel_user_image_release(struct cpu_accel_worker *worker)
{
	struct cpu_accel_user_image *image = &worker->user_image;

	/* Keep mm writers out until CPU ownership and TLB state are reconciled. */
#ifdef CONFIG_X86_LOCAL_APIC
	if (image->owner_active) {
			u64 targets = x86_cpu_accel_user_exit(worker->config.cpu);

		/*
		 * Prefer the stop-context snapshot: the release path runs
		 * after the NMI exit, so its read can include targets counted
		 * after ownership ended.
		 */
			if (atomic_read(&worker->user_stop_exit_done))
				targets = atomic64_read(&worker->user_stop_exit_tlb_targets);
			worker->shared->arch_tlb_shootdown_targets =
				cpu_accel_counter_delta(targets, worker->user_observation.
				arch_tlb_shootdown_targets_entry);
		image->owner_active = false;
	}
	atomic_set(&worker->user_stop_exit_done, 0);
	atomic64_set(&worker->user_stop_exit_tlb_targets, 0);
#endif
	if (image->mm_locked) {
		mmap_write_unlock(image->mm);
		image->mm_locked = false;
	}
	if (image->pages) {
		unpin_user_pages(image->pages, image->pinned_pages);
		kvfree(image->pages);
	}
	if (image->mm)
		mmput(image->mm);
	if (image->task)
		put_task_struct(image->task);
	memset(image, 0, sizeof(*image));
}

static int cpu_accel_user_image_prepare(struct cpu_accel_worker *worker)
{
	struct cpu_accel_user_image *image = &worker->user_image;
	struct mm_struct *mm = current->mm;
	unsigned long stack_start;
	unsigned long rseq_start = 0;
	unsigned long rseq_end = 0;
	unsigned long reclaim_page = worker->config.user_reclaim_page;
	unsigned int image_pages;
	unsigned int stack_pages;
	unsigned int rseq_pages;
	long pinned;
	int ret;

	if (!mm)
		return -EINVAL;
	if (mm == worker->dev->companion_mm)
		return -EXDEV;
	if (atomic_read(&mm->mm_users) != 1 || get_nr_threads(current) != 1)
		return -EBUSY;
	if (!PAGE_ALIGNED(worker->config.user_image_start) ||
	    !PAGE_ALIGNED(worker->config.user_image_bytes) ||
	    !PAGE_ALIGNED(worker->config.user_stack_top) ||
	    !PAGE_ALIGNED(worker->config.user_stack_bytes) ||
	    !worker->config.user_image_bytes ||
	    !worker->config.user_stack_bytes ||
	    worker->config.user_image_bytes > CPU_ACCEL_MAX_USER_IMAGE_BYTES ||
	    worker->config.user_stack_bytes > CPU_ACCEL_MAX_USER_STACK_BYTES ||
	    worker->config.user_stack_top < worker->config.user_stack_bytes)
		return -EINVAL;
	stack_start = worker->config.user_stack_top -
		worker->config.user_stack_bytes;
#ifdef CONFIG_RSEQ
	if (current->rseq.usrptr) {
		unsigned long rseq_addr =
			(unsigned long)current->rseq.usrptr;
		unsigned long rseq_bytes = current->rseq.len;
		unsigned long rseq_limit;

		if (!rseq_bytes || rseq_bytes > PAGE_SIZE ||
		    rseq_addr > ULONG_MAX - rseq_bytes)
			return -EINVAL;
		rseq_limit = rseq_addr + rseq_bytes;
		if (rseq_limit > ULONG_MAX - (PAGE_SIZE - 1))
			return -EINVAL;
		rseq_start = rseq_addr & PAGE_MASK;
		rseq_end = PAGE_ALIGN(rseq_limit);
		if (rseq_end <= rseq_start)
			return -EINVAL;
	}
#endif
	if (worker->config.user_image_start + worker->config.user_image_bytes <
		worker->config.user_image_start ||
	    worker->config.user_stack_top < stack_start)
		return -EINVAL;
	if (worker->config.user_entry_ip < worker->config.user_image_start ||
	    worker->config.user_entry_ip >= worker->config.user_image_start +
		worker->config.user_image_bytes ||
	    worker->config.user_escape_ip < worker->config.user_image_start ||
	    worker->config.user_escape_ip >= worker->config.user_image_start +
		worker->config.user_image_bytes ||
	    worker->config.user_arg < stack_start ||
	    worker->config.user_arg >= worker->config.user_stack_top)
		return -EINVAL;
	if (worker->config.user_image_start + worker->config.user_image_bytes >
	    stack_start && worker->config.user_image_start <
		worker->config.user_stack_top)
		return -EINVAL;
	if (worker->config.workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM) {
		if (!reclaim_page || !PAGE_ALIGNED(reclaim_page) ||
		    reclaim_page > ULONG_MAX - PAGE_SIZE ||
		    !access_ok((void __user *)reclaim_page, PAGE_SIZE) ||
			    (reclaim_page < worker->config.user_image_start +
					worker->config.user_image_bytes &&
			     worker->config.user_image_start <
					reclaim_page + PAGE_SIZE) ||
			    (reclaim_page < worker->config.user_stack_top &&
		     stack_start < reclaim_page + PAGE_SIZE) ||
		    (rseq_start && reclaim_page < rseq_end &&
		     rseq_start < reclaim_page + PAGE_SIZE))
			return -EINVAL;
	} else if (reclaim_page) {
		return -EINVAL;
	}

	image_pages = worker->config.user_image_bytes >> PAGE_SHIFT;
	stack_pages = worker->config.user_stack_bytes >> PAGE_SHIFT;
	rseq_pages = (rseq_end - rseq_start) >> PAGE_SHIFT;
	image->pages = kvmalloc_array(image_pages + stack_pages + rseq_pages,
				      sizeof(*image->pages), GFP_KERNEL);
	if (!image->pages)
		return -ENOMEM;
	image->nr_pages = image_pages + stack_pages + rseq_pages;

	image->mm = get_task_mm(current);
	if (!image->mm) {
		ret = -ESRCH;
		goto fail;
	}
	mmap_read_lock(image->mm);
	ret = cpu_accel_validate_user_range(image->mm,
					    worker->config.user_image_start,
					    worker->config.user_image_bytes,
					    VM_READ | VM_EXEC);
	if (!ret)
		ret = cpu_accel_validate_user_range(image->mm, stack_start,
						    worker->config.user_stack_bytes,
						    VM_READ | VM_WRITE);
	if (!ret && reclaim_page)
		ret = cpu_accel_validate_user_range(image->mm, reclaim_page,
						    PAGE_SIZE, VM_READ);
	mmap_read_unlock(image->mm);
	if (ret)
		goto fail;

	pinned = pin_user_pages_fast(worker->config.user_image_start,
				     image_pages, 0, image->pages);
	if (pinned > 0)
		image->pinned_pages = pinned;
	if (pinned != image_pages) {
		ret = pinned < 0 ? (int)pinned : -EFAULT;
		goto fail;
	}
	pinned = pin_user_pages_fast(stack_start, stack_pages, FOLL_WRITE,
				     image->pages + image_pages);
	if (pinned > 0)
		image->pinned_pages += pinned;
	if (pinned != stack_pages) {
		ret = pinned < 0 ? (int)pinned : -EFAULT;
		goto fail;
	}
	if (rseq_pages) {
		/* Keep the registered user area resident for kernel RSEQ paths. */
		pinned = pin_user_pages_fast(rseq_start, rseq_pages, FOLL_WRITE,
					     image->pages + image_pages + stack_pages);
		if (pinned > 0)
			image->pinned_pages += pinned;
		if (pinned != rseq_pages) {
			ret = pinned < 0 ? (int)pinned : -EFAULT;
			goto fail;
		}
	}
	mmap_write_lock(image->mm);
	image->mm_locked = true;
	ret = cpu_accel_region_mapping_complete(worker);
	if (ret)
		goto fail;
	ret = cpu_accel_validate_user_range(image->mm,
					    worker->config.user_image_start,
					    worker->config.user_image_bytes,
					    VM_READ | VM_EXEC);
	if (!ret)
		ret = cpu_accel_validate_user_range(image->mm, stack_start,
						    worker->config.user_stack_bytes,
						    VM_READ | VM_WRITE);
	if (!ret && reclaim_page)
		ret = cpu_accel_validate_user_range(image->mm, reclaim_page,
						    PAGE_SIZE, VM_READ);
	if (!ret)
		ret = cpu_accel_validate_user_vma_set(worker->dev, image->mm,
				worker->config.user_image_start,
				worker->config.user_image_start +
				worker->config.user_image_bytes,
				stack_start,
				worker->config.user_stack_top,
				rseq_start, rseq_end,
				reclaim_page,
				worker);
	if (ret)
		goto fail;

	get_task_struct(current);
	image->task = current;
	image->entry_ip = worker->config.user_entry_ip;
	image->stack_top = worker->config.user_stack_top;
	image->stack_bytes = worker->config.user_stack_bytes;
	image->image_start = worker->config.user_image_start;
	image->image_bytes = worker->config.user_image_bytes;
	image->arg = worker->config.user_arg;
	image->escape_ip = worker->config.user_escape_ip;
	return 0;

fail:
	cpu_accel_user_image_release(worker);
	return ret;
}

static int cpu_accel_arch_user_enter(struct cpu_accel_worker *worker)
{
	struct cpu_accel_user_image *image = &worker->user_image;
	struct pt_regs *regs = current_pt_regs();
	bool death_safe = cpu_accel_user_death_safe(worker->config.workload);
#ifdef CONFIG_X86_LOCAL_APIC
	u64 tlb_targets_entry = 0;
	int ret = 0;
#endif

#ifdef CONFIG_X86_LOCAL_APIC
	/*
	 * Accelerated owners register the mmu-owner stop callback (escape NMI
	 * on a later stop/MCE).  Death-safe owners are ordinary tasks and need
	 * no stop hook, so leave owner_active false.
	 */
	if (!death_safe) {
		ret = x86_cpu_accel_user_enter(raw_smp_processor_id(), image->mm,
						   cpu_accel_arch_stop_user, worker,
					       &tlb_targets_entry);
		if (ret)
			return ret;
		image->owner_active = true;
	}
#endif
	cpu_accel_observation_begin(&worker->user_observation);
#ifdef CONFIG_X86_LOCAL_APIC
	worker->user_observation.arch_tlb_shootdown_targets_entry =
		tlb_targets_entry;
#endif
	WRITE_ONCE(worker->shared->start_ns,
		   worker->user_observation.lifecycle_entry_ns);
	WRITE_ONCE(worker->shared->lifecycle_entry_ns,
		   worker->user_observation.lifecycle_entry_ns);
	WRITE_ONCE(worker->shared->user_active_start_ns,
		   worker->user_observation.lifecycle_entry_ns);
	image->return_regs = *regs;
	regs->ip = image->entry_ip;
	regs->sp = image->stack_top - 8;
	regs->csx = __USER_CS;
	regs->ssx = __USER_DS;
	regs->di = image->arg;
	/*
	 * Force the syscall exit path to use IRET.  Accelerated owners enter
	 * with IF cleared (no interrupts in the protected interval); death-safe
	 * owners keep IF set so a fatal signal can interrupt them.
	 */
	regs->flags = death_safe ?
		(X86_EFLAGS_FIXED | X86_EFLAGS_IF) : X86_EFLAGS_FIXED;
	regs->cx = ~regs->ip;
	regs->r11 = ~regs->flags;
	return 0;
}

static void cpu_accel_arch_user_exit(const struct pt_regs *return_regs)
{
	struct pt_regs *regs = current_pt_regs();

	/*
	 * Restore every user register; the compiler may keep the handle in any
	 * callee-saved register across the USER_EXIT ioctl.
	 */
	*regs = *return_regs;
	regs->flags = return_regs->flags |
		X86_EFLAGS_IF | X86_EFLAGS_FIXED;
	regs->ax = 0;
}
#else
static int cpu_accel_user_image_prepare(struct cpu_accel_worker *worker)
{
	(void)worker;
	return -EOPNOTSUPP;
}

static void cpu_accel_user_image_release(struct cpu_accel_worker *worker)
{
	(void)worker;
}

static int cpu_accel_arch_user_enter(struct cpu_accel_worker *worker)
{
	(void)worker;
	return -EOPNOTSUPP;
}
#endif

static struct cpu_accel_worker *
cpu_accel_active_user_worker(struct cpu_accel_device *dev)
{
	unsigned int index;

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];
		struct cpu_accel_user_image *image = &worker->user_image;

		if (READ_ONCE(image->active) && image->task == current &&
		    image->mm == current->mm)
			return worker;
	}
	return NULL;
}

static int cpu_accel_user_exit_locked(struct cpu_accel_device *dev)
{
#ifdef CONFIG_X86
	struct cpu_accel_worker *worker = cpu_accel_active_user_worker(dev);
	struct pt_regs return_regs;
	bool escaped;
	bool watchdog;
	int irq_ret;

	if (!worker)
		return -EPERM;
	return_regs = worker->user_image.return_regs;
	escaped = atomic_read(&worker->user_escape_seen);
	watchdog = atomic_read(&worker->watchdog_fired);

	WRITE_ONCE(worker->shared->user_active_end_ns,
		   ktime_get_mono_fast_ns());
	WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_EXITING);
	/*
	 * The protected user interval ends at the terminal syscall boundary;
	 * exclude all following Linux-owned cleanup from activity telemetry.
	 */
	atomic_set(&worker->running, 0);
	atomic_dec(&dev->domain_active);
	worker->shared->end_ns = ktime_get_mono_fast_ns();
	worker->shared->stop_requested = 0;
	cpu_accel_observation_finish(worker, &worker->user_observation);
	worker->shared->end_ns = worker->shared->lifecycle_exit_ns;
	worker->shared->user_escape_count =
		atomic64_read(&worker->user_escape_count);
	if (escaped) {
		WRITE_ONCE(worker->shared->recovery_state,
			   CPU_ACCEL_RECOVERY_SUCCEEDED);
		WRITE_ONCE(worker->shared->recovery_error, 0);
		WRITE_ONCE(worker->shared->recovery_completed_ns,
			   READ_ONCE(worker->shared->user_active_end_ns));
	}
	worker->user_image.active = false;
#ifdef CONFIG_X86_LOCAL_APIC
	timer_delete(&worker->stop_escalation_timer);
#endif
	atomic_set(&worker->enter_requested, 0);
	atomic_set(&worker->stop_requested, 0);
	atomic_set(&worker->watchdog_fired, 0);
	atomic_set(&worker->user_escape_requested, 0);

	/* The user interval is over before Linux-owned cleanup resumes. */
	cpu_accel_user_image_release(worker);
	local_irq_enable();
	irq_ret = cpu_accel_restore_irq_quarantine(worker);
	if (!irq_ret)
		cpu_accel_release_workqueue(worker);
	worker->lifecycle_ret = irq_ret;
	if (irq_ret) {
		/* NMI escape succeeded, but Linux ownership was not fully restored. */
		WRITE_ONCE(worker->shared->recovery_state,
			   CPU_ACCEL_RECOVERY_FAILED);
		WRITE_ONCE(worker->shared->recovery_error, irq_ret);
		WRITE_ONCE(worker->shared->recovery_completed_ns,
			   ktime_get_mono_fast_ns());
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_RECOVERY);
		worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
	} else {
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_LINUX);
		worker->lifecycle_final_state = watchdog ?
			CPU_ACCEL_STATE_WATCHDOG : escaped ?
			CPU_ACCEL_STATE_ESCAPED : CPU_ACCEL_STATE_COMPLETE;
	}
	cpu_accel_region_finish(worker, escaped || irq_ret);
	if (!worker->terminal) {
		worker->terminal = true;
		atomic_inc(&dev->domain_terminal);
	}
	cpu_accel_worker_state_write(worker, worker->lifecycle_final_state);
	cpu_accel_domain_try_finish(dev);
	complete(&worker->lifecycle_done);
	/* Publish terminal telemetry before restoring the saved user frame. */
	smp_wmb();
	local_irq_disable();
	/*
	 * Module code cannot use preempt_enable_no_resched(); keep this decrement
	 * non-scheduling while interrupts remain disabled.  Accelerated owners
	 * entered with preempt_disable() (pc 0->1); death-safe owners entered
	 * with pc already 0, so only decrement the accelerated case.
	 */
	if (!cpu_accel_user_death_safe(worker->config.workload)) {
		barrier();
		preempt_count_dec();
	}
	cpu_accel_arch_user_exit(&return_regs);
	return irq_ret;
#else
	(void)dev;
	return -EOPNOTSUPP;
#endif
}

static int cpu_accel_user_exit_ioctl(struct cpu_accel_device *dev)
{
	int ret;

	while (!mutex_trylock(&dev->lock))
		cpu_relax();
	ret = cpu_accel_user_exit_locked(dev);
	mutex_unlock(&dev->lock);
	return ret;
}

#ifdef CONFIG_X86
/*
 * Accelerated owners enter the user image with interrupts and preemption
 * disabled and holding the image mm write lock (see cpu_accel_arch_user_enter
 * and cpu_accel_user_image_prepare).  A fatal signal -- a killed owner, a
 * fatal #MC delivered as SIGBUS at the next return to user mode -- takes it
 * into do_exit(), which may sleep (acct_collect, exit_mm): illegal while
 * preemption is disabled, and exit_mm's mmap_read_lock() would deadlock
 * against the held write lock.  Death-safe owners are ordinary tasks (no
 * context to restore) but still hold the mm write lock, so they need the
 * unlock too.  Do the mode-appropriate part here, early in do_exit() and
 * before acct_collect().  The full image release (mmput, state) is deferred
 * to the sched_process_exit death work, which runs later in the same do_exit().
 */
static void cpu_accel_owner_exit_early(void *data, struct task_struct *task)
{
	unsigned int index;

	/* Fires for every process exit; the compare is the whole cost. */
	(void)data;
	for (index = 0; index < cpu_accel.domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = cpu_accel.workers[index];
		struct cpu_accel_user_image *image = &worker->user_image;

		if (task != READ_ONCE(image->task) ||
		    !READ_ONCE(image->active))
			continue;

	/*
	 * Accelerated owners (owner_active): balance the entry's
	 * preempt_disable(); with interrupts still disabled this decrement
	 * cannot reschedule, then re-enable interrupts so do_exit() may
	 * sleep.  Death-safe owners are already a normal task, so skip this
	 * (a decrement would underflow their preempt count).
	 */
	if (READ_ONCE(image->owner_active)) {
		preempt_count_dec();
		local_irq_enable();
	}
	/*
	 * Both modes: drop the mm write lock so exit_mm's read lock cannot
	 * deadlock.  mm_locked=false tells the deferred release to skip its
	 * own unlock.
	 */
		if (READ_ONCE(image->mm_locked)) {
			mmap_write_unlock(image->mm);
			WRITE_ONCE(image->mm_locked, false);
		}
	}
}

/*
 * The owner can die without running its exit path (for example a fatal
 * #MC kills it with SIGBUS at the next return to user mode). Release the
 * image once the task has fully exited so the driver state does not stay
 * stale and the work region and CPU ownership can reconcile.
 */
static void cpu_accel_owner_death(void *data, struct task_struct *task,
				  bool group_dead)
{
	unsigned int index;

	/* Fires for every process exit; the compare is the whole cost. */
	(void)data;
	(void)group_dead;
	for (index = 0; index < cpu_accel.domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = cpu_accel.workers[index];

		if (task == READ_ONCE(worker->user_image.task) &&
		    READ_ONCE(worker->user_image.active))
			schedule_work(&worker->owner_death_work);
	}
}

static void cpu_accel_owner_death_work(struct work_struct *work)
{
	struct cpu_accel_worker *worker =
		container_of(work, struct cpu_accel_worker, owner_death_work);
	struct cpu_accel_device *dev = worker->dev;
	struct cpu_accel_user_image *image = &worker->user_image;
	u64 now;

	mutex_lock(&dev->lock);
	/*
	 * The image is released only through the exit path or here, both
	 * under this lock, so a live image is still the probed owner's.
	 * PF_EXITING is set at the start of do_exit(), so it holds for the
	 * whole death window, unlike TASK_DEAD which is set at the end.
	 */
	if (!image->active ||
	    !(READ_ONCE(image->task->flags) & PF_EXITING)) {
		mutex_unlock(&dev->lock);
		return;
	}
	now = ktime_get_mono_fast_ns();
	WRITE_ONCE(worker->shared->user_active_end_ns, now);
	worker->shared->end_ns = now;
	worker->shared->stop_requested = 0;
	atomic_set(&worker->running, 0);
	worker->shared->user_escape_count =
		atomic64_read(&worker->user_escape_count);
	WRITE_ONCE(worker->shared->recovery_state, CPU_ACCEL_RECOVERY_FAILED);
	WRITE_ONCE(worker->shared->recovery_error, -ESRCH);
	WRITE_ONCE(worker->shared->recovery_completed_ns, now);
	atomic_dec(&dev->domain_active);
	worker->user_image.active = false;
	atomic_set(&worker->enter_requested, 0);
	atomic_set(&worker->stop_requested, 0);
	atomic_set(&worker->watchdog_fired, 0);
	atomic_set(&worker->user_escape_requested, 0);
#ifdef CONFIG_X86_LOCAL_APIC
	timer_delete_sync(&worker->stop_escalation_timer);
#endif
	/*
	 * The owner mm is still alive here: the driver holds its own
	 * reference and the mmu-owner registry keeps one until
	 * user_exit() unregisters, so the standard release stays safe.
	 */
	cpu_accel_user_image_release(worker);
	(void)cpu_accel_domain_abort_user_locked(dev, worker, -ESRCH);
	mutex_unlock(&dev->lock);
}
#endif

/*
 * This is the first architecture-neutral accelerator workload.  The
 * lifecycle backend dispatches this function synchronously to the target CPU.
 * The target stays online, but does not return to the scheduler while this
 * function is running.
 */
static void cpu_accel_run(struct cpu_accel_worker *worker,
			  struct cpu_accel_observation *obs)
{
	struct cpu_accel_shared *shared = worker->shared;
	u64 start = 0, deadline = 0, now;
	u64 work_iterations = 0;
	u32 final_state = CPU_ACCEL_STATE_COMPLETE;
	bool persistent = worker->config.flags & CPU_ACCEL_FLAG_PERSISTENT;

	if (atomic_read(&worker->stop_requested)) {
		final_state = atomic_read(&worker->watchdog_fired) ?
			CPU_ACCEL_STATE_WATCHDOG : CPU_ACCEL_STATE_STOPPED;
		goto finish;
	}

	atomic_set(&worker->running, 1);
	atomic_inc(&worker->dev->domain_active);
	cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_RUNNING);
		worker->lifecycle_ret = 0;
	complete(&worker->activation_done);
	start = ktime_get_mono_fast_ns();
	shared->start_ns = start;
	deadline = start + worker->config.period_ns;

	for (;;) {
		now = ktime_get_mono_fast_ns();
		if (now < deadline) {
			cpu_relax();
			continue;
		}
		if (need_resched())
			obs->need_resched_samples++;

	if (worker->work_region.address) {
		char *buffer = worker->work_region.address;
		size_t bytes = worker->work_region.bytes / 2;

			if (work_iterations & 1)
				memcpy(buffer + bytes, buffer, bytes);
			else
				memcpy(buffer, buffer + bytes, bytes);
			work_iterations++;
		}

		if (atomic_read(&worker->watchdog_fired)) {
			final_state = CPU_ACCEL_STATE_WATCHDOG;
			break;
		}
		if (atomic_read(&worker->stop_requested)) {
			final_state = CPU_ACCEL_STATE_STOPPED;
			break;
		}
		if (now - start >= worker->config.duration_ns) {
			final_state = persistent ? CPU_ACCEL_STATE_WATCHDOG :
				CPU_ACCEL_STATE_COMPLETE;
			break;
		}
		if (deadline > U64_MAX - worker->config.period_ns) {
			final_state = CPU_ACCEL_STATE_ERROR;
			break;
		}
		deadline += worker->config.period_ns;
	}

finish:
	now = ktime_get_mono_fast_ns();
	shared->end_ns = now;
	shared->stop_requested = 0;
	cpu_accel_region_end(worker, final_state);
	atomic_set(&worker->stop_requested, 0);
	atomic_set(&worker->watchdog_fired, 0);
	atomic_set(&worker->running, 0);
	atomic_dec(&worker->dev->domain_active);
	cpu_accel_observation_finish(worker, obs);
	/* Publish all result fields before publishing the terminal state. */
	smp_wmb();
	worker->lifecycle_final_state = final_state;
}

static void cpu_accel_lifecycle_entry(void *data)
{
	struct cpu_accel_worker *worker = data;
	struct cpu_accel_observation obs;
	unsigned long irq_flags;
	bool quiescent;

	preempt_disable();
	local_irq_save(irq_flags);
	WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_ACCELERATOR);
	cpu_accel_observation_begin(&obs);
	quiescent = !obs.need_resched_entry &&
		!obs.softirq_pending_entry;
	if ((worker->config.flags & CPU_ACCEL_FLAG_REQUIRE_QUIESCENT) &&
	    !quiescent) {
			worker->lifecycle_ret = -EAGAIN;
			complete(&worker->activation_done);
		cpu_accel_observation_finish(worker, &obs);
		cpu_accel_region_end(worker, CPU_ACCEL_STATE_ERROR);
		worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_RECOVERY);
		/* Publish the failed admission before restoring execution. */
		smp_wmb();
		local_irq_restore(irq_flags);
		preempt_enable();
		return;
	}
	cpu_accel_run(worker, &obs);
	WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_EXITING);
	local_irq_restore(irq_flags);
	preempt_enable();
}

/*
 * Keep this dispatch in one place so architecture backends do not leak into
 * the control plane or workload implementation.
 */
static int cpu_accel_lifecycle_enter(struct cpu_accel_worker *worker)
{
	u64 targets_entry =
		cpu_accel_arch_tlb_shootdown_targets(worker->config.cpu);
	int ret;

	ret = cpu_accel_arch_enter(worker->config.cpu,
				   cpu_accel_lifecycle_entry, worker);
	if (!ret)
		worker->shared->arch_tlb_shootdown_targets =
			cpu_accel_counter_delta(
				cpu_accel_arch_tlb_shootdown_targets(
					worker->config.cpu), targets_entry);

	return ret;
}

static int cpu_accel_lifecycle_thread(void *data)
{
	struct cpu_accel_worker *worker = data;
	struct cpu_accel_device *dev = worker->dev;
	int irq_ret;
	int ret;

	/* Keep the target online while the direct entry owns its execution. */
	cpus_read_lock();
	ret = cpu_accel_lifecycle_enter(worker);
	if (ret)
		complete(&worker->activation_done);
	irq_ret = cpu_accel_restore_irq_quarantine(worker);
	if (!ret && irq_ret)
		ret = irq_ret;
	if (!irq_ret)
		cpu_accel_release_workqueue(worker);
	cpus_read_unlock();
	worker->lifecycle_ret = ret;
	atomic_set(&worker->enter_requested, 0);
	if (ret) {
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_RECOVERY);
		worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
	} else {
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_LINUX);
	}
	if (!worker->terminal) {
		worker->terminal = true;
		atomic_inc(&dev->domain_terminal);
	}
	cpu_accel_worker_state_write(worker, worker->lifecycle_final_state);
	mutex_lock(&dev->lock);
	cpu_accel_domain_try_finish(dev);
	mutex_unlock(&dev->lock);
	complete(&worker->lifecycle_done);
	module_put(THIS_MODULE);
	return 0;
}

static int cpu_accel_create_lifecycle_thread(struct cpu_accel_worker *worker)
{
	if (worker->lifecycle_thread)
		return -EBUSY;
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	worker->lifecycle_thread = kthread_create(cpu_accel_lifecycle_thread,
						   worker, "cpu_accel/%u",
						   worker->config.cpu);
	if (IS_ERR(worker->lifecycle_thread)) {
		int ret = PTR_ERR(worker->lifecycle_thread);

		worker->lifecycle_thread = NULL;
		module_put(THIS_MODULE);
		return ret;
	}

	kthread_bind(worker->lifecycle_thread, worker->dev->controller_cpu);
	wake_up_process(worker->lifecycle_thread);
	return 0;
}

static void cpu_accel_destroy_lifecycle_thread(struct cpu_accel_worker *worker)
{
	if (!worker->lifecycle_thread)
		return;

	kthread_stop(worker->lifecycle_thread);
	worker->lifecycle_thread = NULL;
}

static int cpu_accel_lifecycle_exit(struct cpu_accel_device *dev)
{
	unsigned int index;
	int ret = 0;

	if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
	    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING)
		cpu_accel_domain_stop_all(dev);
	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (worker->lifecycle_thread || worker->user_image.active) {
			bool timed_out;

			mutex_unlock(&dev->lock);
			timed_out = !wait_for_completion_timeout(
				&worker->lifecycle_done,
				msecs_to_jiffies(6000));
			mutex_lock(&dev->lock);
			if (timed_out)
				return -ETIMEDOUT;
		} else if (worker->joined && !worker->terminal) {
			worker->terminal = true;
			atomic_inc(&dev->domain_terminal);
			worker->lifecycle_ret = -ECANCELED;
			worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
			cpu_accel_worker_state_write(worker,
						     CPU_ACCEL_STATE_ERROR);
			complete(&worker->lifecycle_done);
		}
	}

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		timer_delete_sync(&worker->watchdog_timer);
		cpu_accel_destroy_lifecycle_thread(worker);
		cpu_accel_region_recover(worker);
	}
	cpu_accel_domain_release_resources(dev);
	if (dev->device.attached &&
	    (dev->device.state == CPU_ACCEL_DEVICE_STATE_ACTIVE ||
	     dev->device.state == CPU_ACCEL_DEVICE_STATE_QUIESCING))
		cpu_accel_device_terminal(dev, true);
	cpu_accel_domain_try_finish(dev);
	return ret;
}

static int cpu_accel_open(struct inode *inode, struct file *file)
{
	struct mm_struct *mm = current->mm;

	if (!mm)
		return -EINVAL;
	if (!capable(CAP_SYS_ADMIN)) {
		return -EPERM;
	}
	if (atomic_cmpxchg(&cpu_accel.opened, 0, 1))
		goto busy;

	mutex_lock(&cpu_accel.lock);
	cpu_accel.selected_abi = CPU_ACCEL_ABI_MIN_VERSION;
	WRITE_ONCE(cpu_accel.shared->abi_version, cpu_accel.selected_abi);
	mutex_unlock(&cpu_accel.lock);
	mmgrab(mm);
	cpu_accel.companion_mm = mm;
	file->private_data = &cpu_accel;
	return 0;

busy:
	return -EBUSY;
}

static int cpu_accel_release(struct inode *inode, struct file *file)
{
	struct cpu_accel_device *dev = file->private_data;
	unsigned int index;
	int ret;

	mutex_lock(&dev->lock);
	if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
	    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING) {
		for (index = 0; index < dev->domain_config.cpu_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			atomic_set(&worker->stop_requested, 1);
			WRITE_ONCE(worker->shared->stop_requested, 1);
		}
	}
	if (dev->domain_config.cpu_count) {
		ret = cpu_accel_lifecycle_exit(dev);
		if (ret)
			pr_err("unable to exit accelerator domain after release: %d\n",
			       ret);
	}
	if (!atomic_read(&dev->domain_active)) {
		cpu_accel_device_clear(dev);
		cpu_accel_regions_release(dev);
		dev->configured = false;
	}
	mutex_unlock(&dev->lock);
	if (dev->companion_mm) {
		mmdrop(dev->companion_mm);
		dev->companion_mm = NULL;
	}

	atomic_set(&dev->opened, 0);
	return 0;
}

static int cpu_accel_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct cpu_accel_device *dev = file->private_data;
	size_t size = vma->vm_end - vma->vm_start;
	struct cpu_accel_region *region;
	bool manager;
	unsigned int index;
	int ret;

	manager = current->mm == dev->companion_mm;
	if ((manager || dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION) &&
	    (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
	     READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING))
		return -EBUSY;

	mutex_lock(&dev->region_lock);

	if (!vma->vm_pgoff && size == CPU_ACCEL_MAP_SIZE) {
		if (dev->configured) {
			mutex_unlock(&dev->region_lock);
			return -EBUSY;
		}
		if (!cpu_accel_vma_has_permissions(vma, VM_READ | VM_SHARED,
						   VM_WRITE | VM_EXEC)) {
			mutex_unlock(&dev->region_lock);
			return -EACCES;
		}
		vma->vm_ops = &cpu_accel_control_vm_ops;
		ret = remap_vmalloc_range(vma, dev->shared, 0);
		mutex_unlock(&dev->region_lock);
		return ret;
	}

	if (size == CPU_ACCEL_MAP_SIZE &&
	    dev->selected_abi >= CPU_ACCEL_ABI_DOMAIN_VERSION) {
		struct cpu_accel_worker *worker = NULL;

		if ((vma->vm_flags & (VM_EXEC | VM_WRITE)) ||
		    !(vma->vm_flags & VM_SHARED)) {
			mutex_unlock(&dev->region_lock);
			return -EACCES;
		}
		for (index = 0; index < dev->domain_config.cpu_count; index++) {
			if (dev->workers[index]->mmap_token ==
			    (vma->vm_pgoff << PAGE_SHIFT)) {
				worker = dev->workers[index];
				break;
			}
		}
		if (!worker) {
			mutex_unlock(&dev->region_lock);
			return -ENOENT;
		}
		ret = remap_vmalloc_range(vma, dev->worker_shared,
					  worker->index *
					  (CPU_ACCEL_MAP_SIZE >> PAGE_SHIFT));
		if (ret) {
			mutex_unlock(&dev->region_lock);
			return ret;
		}
		vma->vm_ops = &cpu_accel_control_vm_ops;
		mutex_unlock(&dev->region_lock);
		return 0;
	}

	if (dev->selected_abi >= CPU_ACCEL_ABI_DOMAIN_VERSION &&
	    ((u64)vma->vm_pgoff << PAGE_SHIFT) &
	    CPU_ACCEL_DEVICE_MOCK_MMIO_TOKEN_BASE) {
		u64 token = (u64)vma->vm_pgoff << PAGE_SHIFT;
		struct cpu_accel_device_mapping *mapping = NULL;

		mutex_unlock(&dev->region_lock);
		if (manager || (vma->vm_flags & VM_EXEC) ||
		    (vma->vm_flags & (VM_READ | VM_WRITE | VM_SHARED)) !=
		    (VM_READ | VM_WRITE | VM_SHARED))
			return -EACCES;
		mutex_lock(&dev->lock);
		for (index = 0; index < ARRAY_SIZE(dev->device.mappings);
		     index++) {
			struct cpu_accel_device_mapping *candidate =
				&dev->device.mappings[index];

			if (candidate->live &&
			    candidate->mapping_type ==
			    CPU_ACCEL_DEVICE_MAPPING_MMIO &&
			    candidate->mmap_token == token) {
				mapping = candidate;
				break;
			}
		}
		if (!mapping || mapping->size_bytes != size ||
		    mapping->mapping_state !=
		    CPU_ACCEL_DEVICE_MAPPING_MAPPED ||
		    mapping->worker_index >= dev->domain_config.cpu_count ||
		    READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_READY ||
		    !dev->device.ops->mmap_mmio) {
			mutex_unlock(&dev->lock);
			return -ENOENT;
		}
		ret = dev->device.ops->mmap_mmio(dev, mapping, vma);
		mutex_unlock(&dev->lock);
		return ret;
	}

	if (vma->vm_flags & VM_EXEC)
		goto invalid_permissions;
	if (!(vma->vm_flags & VM_SHARED))
		goto not_shared;
	region = NULL;
	for (index = 0; index < CPU_ACCEL_MAX_REGIONS; index++) {
		if (dev->regions[index] &&
		    dev->regions[index]->token == (vma->vm_pgoff << PAGE_SHIFT)) {
			region = dev->regions[index];
			break;
		}
	}
	if (!region || region->bytes != size ||
	    (dev->configured && !region->attached) ||
	    (manager ? atomic_read(&region->manager_mappings) :
		       atomic_read(&region->owner_mappings) >=
		       (region->type == CPU_ACCEL_REGION_TYPE_SPSC_QUEUE ? 2 : 1)) ||
	    (!manager && !region->attached)) {
		mutex_unlock(&dev->region_lock);
		return -EINVAL;
	}
	if (!cpu_accel_region_vma_permissions_match(vma, region, manager)) {
		mutex_unlock(&dev->region_lock);
		return -EACCES;
	}
	ret = remap_vmalloc_range(vma, region->address, 0);
	if (ret) {
		mutex_unlock(&dev->region_lock);
		return ret;
	}
	vma->vm_ops = &cpu_accel_region_vm_ops;
	vma->vm_private_data = manager ? &region->manager_vma :
		&region->owner_vma;
	if (manager)
		atomic_inc(&region->manager_mappings);
	else
		atomic_inc(&region->owner_mappings);
	mutex_unlock(&dev->region_lock);

	return 0;

invalid_permissions:
	mutex_unlock(&dev->region_lock);
	return -EACCES;

not_shared:
	mutex_unlock(&dev->region_lock);
	return -EINVAL;
}

static int cpu_accel_start_locked(struct cpu_accel_device *dev)
{
	struct cpu_accel_worker *worker = dev->workers[0];
	unsigned int irq_quarantined = 0;
	unsigned int irq_quarantine_blockers = 0;
	bool user_workload = cpu_accel_user_workload(worker->config.workload);
	int current_cpu;
	int ret;

	if (!dev->configured || worker->lifecycle_thread)
		return -EINVAL;
	if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
	    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING)
		return -EBUSY;
	ret = cpu_accel_restore_irq_quarantine(worker);
	if (ret)
		return ret;
	cpu_accel_release_workqueue(worker);

	if (user_workload) {
		current_cpu = raw_smp_processor_id();
			if (current_cpu != worker->config.cpu ||
		    cpumask_weight(current->cpus_ptr) != 1 ||
			    !cpumask_test_cpu(worker->config.cpu,
					      current->cpus_ptr))
			return -EXDEV;
	} else {
		current_cpu = get_cpu();
			if (current_cpu == worker->config.cpu) {
			put_cpu();
			return -EBUSY;
		}
			dev->controller_cpu = current_cpu;
		put_cpu();
	}
	dev->controller_cpu = current_cpu;

	cpus_read_lock();
	ret = cpu_online(worker->config.cpu) ? 0 : -ENODEV;
	if (!ret) {
		ret = workqueue_accel_cpu_reserve(worker->config.cpu);
		worker->workqueue_reserved = !ret;
	}
	if (!ret && worker->config.flags & CPU_ACCEL_FLAG_IRQ_QUARANTINE)
		ret = irq_accel_quarantine_cpu(worker->config.cpu,
					       &worker->irq_quarantine,
					       &irq_quarantined,
					       &irq_quarantine_blockers);
	cpus_read_unlock();
	if (ret) {
		if (irq_quarantine_blockers)
			worker->irq_quarantine_blockers = irq_quarantine_blockers;
		if (worker->irq_quarantine) {
			int irq_ret;

			irq_ret = cpu_accel_restore_irq_quarantine(worker);
			if (irq_ret)
				pr_err("cpu_accel: IRQ quarantine cleanup failed for CPU %u: %d\n",
				       worker->config.cpu, irq_ret);
		}
			if (!worker->irq_quarantine)
				cpu_accel_release_workqueue(worker);
			worker->shared->irq_quarantined = 0;
			worker->shared->irq_quarantine_blockers =
			irq_quarantine_blockers;
		return ret;
	}
	worker->irq_quarantined = irq_quarantined;
	worker->irq_quarantine_blockers = irq_quarantine_blockers;
	ret = cpu_accel_region_begin(worker);
	if (ret) {
		int irq_ret = cpu_accel_restore_irq_quarantine(worker);

		if (irq_ret)
			pr_err("cpu_accel: region admission cleanup failed for CPU %u: %d\n",
			       worker->config.cpu, irq_ret);
		cpu_accel_release_workqueue(worker);
		return ret;
	}

	dev->sequence++;
	worker->shared->sequence = dev->sequence;
	worker->shared->stop_requested = 0;
	worker->shared->start_ns = 0;
	worker->shared->end_ns = 0;
	worker->shared->lifecycle_entry_ns = 0;
	worker->shared->lifecycle_exit_ns = 0;
	worker->shared->user_active_start_ns = 0;
	worker->shared->user_active_end_ns = 0;
	worker->shared->user_escape_count = 0;
	worker->shared->recovery_state = CPU_ACCEL_RECOVERY_NONE;
	worker->shared->recovery_error = 0;
	worker->shared->recovery_requested_ns = 0;
	worker->shared->recovery_completed_ns = 0;
	worker->shared->recovery_attempts = 0;
	worker->shared->reserved_recovery = 0;
	worker->shared->irq_count = 0;
	worker->shared->irq_quarantined = irq_quarantined;
	worker->shared->irq_quarantine_blockers = irq_quarantine_blockers;
	worker->shared->softirq_count = 0;
	worker->shared->timer_softirq_count = 0;
	worker->shared->hrtimer_softirq_count = 0;
	worker->shared->rcu_softirq_count = 0;
	worker->shared->sched_softirq_count = 0;
	worker->shared->workqueue_queued = 0;
	worker->shared->workqueue_executed = 0;
	worker->shared->context_switches = 0;
	worker->shared->need_resched_samples = 0;
	worker->shared->arch_irq_count = 0;
	worker->shared->arch_ipi_count = 0;
	worker->shared->arch_tlb_count = 0;
	worker->shared->arch_tlb_shootdown_targets = 0;
	worker->shared->need_resched_entry = 0;
	worker->shared->need_resched_exit = 0;
	worker->shared->softirq_pending_entry = 0;
	worker->shared->softirq_pending_exit = 0;
	worker->shared->preempt_count_entry = 0;
	worker->shared->preempt_count_exit = 0;
	worker->shared->arch_counters_valid = 0;
	worker->shared->lifecycle_cpu_entry = 0;
	worker->shared->lifecycle_cpu_exit = 0;
	worker->shared->migration_detected = 0;
	atomic64_set(&worker->workqueue_queued, 0);
	atomic64_set(&worker->workqueue_executed, 0);
	atomic64_set(&worker->user_escape_count, 0);
	atomic_set(&worker->user_escape_requested, 0);
	atomic_set(&worker->user_escape_seen, 0);
	reinit_completion(&worker->lifecycle_done);
	reinit_completion(&worker->activation_done);
	worker->lifecycle_ret = -EINPROGRESS;
	atomic_set(&worker->stop_requested, 0);
	atomic_set(&worker->watchdog_fired, 0);
	atomic_set(&worker->enter_requested, 1);
	atomic_set(&dev->domain_joined, 1);
	atomic_set(&dev->domain_active, 0);
	atomic_set(&dev->domain_terminal, 0);
	dev->domain_result = 0;
	worker->joined = true;
	worker->terminal = false;
	WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_ENTERING);
	cpu_accel_state_write(dev, CPU_ACCEL_STATE_READY);

	if (user_workload) {
		ret = cpu_accel_user_image_prepare(worker);
		if (ret)
			goto user_start_fail;
		worker->user_image.active = true;
		atomic_set(&worker->running, 1);
		atomic_inc(&dev->domain_active);
		worker->lifecycle_ret = 0;
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_ACCELERATOR);
		cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_RUNNING);
		if (worker->config.flags & CPU_ACCEL_FLAG_PERSISTENT) {
			unsigned long watchdog_jiffies;

			watchdog_jiffies = max_t(unsigned long, 1,
						 nsecs_to_jiffies(worker->config.duration_ns));
			mod_timer(&worker->watchdog_timer,
				  jiffies + watchdog_jiffies);
		}
		local_irq_disable();
		ret = cpu_accel_arch_user_enter(worker);
		/*
		 * Accelerated owners must not be preempted or interrupted in
		 * the protected interval, so disable preemption here (their
		 * IF is cleared by the entry).  Death-safe owners stay a
		 * normal task and are left preemptible.
		 */
		if (!ret && !cpu_accel_user_death_safe(worker->config.workload))
			preempt_disable();
		local_irq_enable();
		if (!ret)
			return 0;
		worker->user_image.active = false;
		cpu_accel_user_image_release(worker);

user_start_fail:
		if (worker->irq_quarantine) {
			int irq_ret;

			irq_ret = cpu_accel_restore_irq_quarantine(worker);
			if (irq_ret)
				pr_err("cpu_accel: user image cleanup failed for CPU %u: %d\n",
				       worker->config.cpu, irq_ret);
		}
		if (!worker->irq_quarantine)
			cpu_accel_release_workqueue(worker);
		cpu_accel_region_finish(worker, true);
		atomic_set(&worker->running, 0);
		atomic_set(&dev->domain_active, 0);
		atomic_set(&worker->enter_requested, 0);
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_RECOVERY);
		worker->terminal = true;
		atomic_set(&dev->domain_terminal, 1);
		worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
		worker->lifecycle_ret = ret;
		cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_ERROR);
		cpu_accel_domain_try_finish(dev);
		return ret;
	}

	ret = cpu_accel_create_lifecycle_thread(worker);
	if (ret) {
		if (worker->irq_quarantine) {
			int irq_ret;

			irq_ret = cpu_accel_restore_irq_quarantine(worker);
			if (irq_ret)
				pr_err("cpu_accel: IRQ quarantine cleanup failed for CPU %u: %d\n",
				       worker->config.cpu, irq_ret);
		}
		if (!worker->irq_quarantine)
			cpu_accel_release_workqueue(worker);
		cpu_accel_region_recover(worker);
		atomic_set(&worker->enter_requested, 0);
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_RECOVERY);
		worker->terminal = true;
		atomic_set(&dev->domain_terminal, 1);
		worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
		worker->lifecycle_ret = ret;
		cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_ERROR);
		cpu_accel_domain_try_finish(dev);
	} else if (worker->config.flags & CPU_ACCEL_FLAG_PERSISTENT) {
		unsigned long watchdog_jiffies;

		watchdog_jiffies = max_t(unsigned long, 1,
					 nsecs_to_jiffies(worker->config.duration_ns));
		mod_timer(&worker->watchdog_timer, jiffies + watchdog_jiffies);
	}
	return ret;
}

static bool cpu_accel_domain_common_config_valid(
		const struct cpu_accel_domain_config *config)
{
	if (!config->flags)
		return false;
	if (!(config->flags & CPU_ACCEL_FLAG_IRQS_OFF) ||
	    config->flags & ~(CPU_ACCEL_FLAG_IRQS_OFF |
			      CPU_ACCEL_FLAG_PERSISTENT |
			      CPU_ACCEL_FLAG_REQUIRE_QUIESCENT |
			      CPU_ACCEL_FLAG_IRQ_QUARANTINE) ||
	    config->reserved || config->reserved_words[0] ||
	    config->reserved_words[1] || config->reserved_words[2] ||
	    config->reserved_words[3] ||
	    config->workload > CPU_ACCEL_WORKLOAD_USER_PIPELINE ||
	    config->work_bytes > CPU_ACCEL_MAX_WORK_BYTES ||
	    !config->period_ns || !config->duration_ns ||
	    config->duration_ns > CPU_ACCEL_MAX_DURATION_NS)
		return false;
	if (config->workload == CPU_ACCEL_WORKLOAD_TIMESTAMP)
		return !config->work_bytes;
	if (config->workload == CPU_ACCEL_WORKLOAD_MEMMOVE)
		return config->work_bytes >= 64 &&
			config->work_bytes <= CPU_ACCEL_MAX_MEMMOVE_WORK_BYTES;
	if (config->workload != CPU_ACCEL_WORKLOAD_USER_REGION &&
	    config->work_bytes)
		return false;
	if (config->workload == CPU_ACCEL_WORKLOAD_USER_REGION)
		return config->work_bytes &&
			config->work_bytes <= CPU_ACCEL_MAX_WORK_BYTES;
	return true;
}

static int cpu_accel_domain_topology_valid(
		const struct cpu_accel_domain_config *config)
{
	cpumask_t selected;
	int numa_node = NUMA_NO_NODE;
	unsigned int index;
	unsigned int sibling;

	cpumask_clear(&selected);
	if (!config->cpu_count || config->cpu_count > CPU_ACCEL_MAX_WORKERS)
		return -EINVAL;
	for (index = 0; index < config->cpu_count; index++) {
		unsigned int cpu = config->cpus[index];

		if (cpu >= nr_cpu_ids || cpu == 0 || cpumask_test_cpu(cpu,
								      &selected))
			return -EINVAL;
		cpumask_set_cpu(cpu, &selected);
	}
	if (cpumask_test_cpu(0, &selected) ||
	    cpumask_weight(&selected) >= num_online_cpus())
		return -EINVAL;
	for (index = 0; index < config->cpu_count; index++) {
		unsigned int cpu = config->cpus[index];
		const struct cpumask *siblings;
		int node;

		if (!cpu_online(cpu))
			return -ENODEV;
		node = cpu_to_node(cpu);
		if (numa_node == NUMA_NO_NODE)
			numa_node = node;
		else if (numa_node != node)
			return -EINVAL;
		siblings = topology_sibling_cpumask(cpu);
		for_each_cpu(sibling, siblings) {
			if (!cpumask_test_cpu(sibling, &selected))
				return -EINVAL;
		}
	}
	return 0;
}

static bool cpu_accel_spsc_capacity_valid(u32 capacity)
{
	return capacity && capacity <= CPU_ACCEL_SPSC_MAX_CAPACITY &&
		!(capacity & (capacity - 1));
}

static bool cpu_accel_spsc_queue_valid(
		const struct cpu_accel_region *region, u32 capacity,
		u32 producer_worker, u32 consumer_worker)
{
	const struct cpu_accel_spsc_queue *queue = region->address;

	return queue->magic == CPU_ACCEL_SPSC_MAGIC &&
		queue->abi_version == CPU_ACCEL_SPSC_ABI_VERSION &&
		queue->header_size == sizeof(*queue) &&
		queue->capacity == capacity &&
		queue->slot_mask == capacity - 1 &&
		queue->producer_worker == producer_worker &&
		queue->consumer_worker == consumer_worker &&
		queue->region_size == region->bytes &&
		queue->epoch == region->epoch &&
		queue->mmap_token == region->token;
}

static void cpu_accel_domain_queue_clear(struct cpu_accel_device *dev)
{
	unsigned int index;

	memset(&dev->queue_config, 0, sizeof(dev->queue_config));
	memset(dev->queue_regions, 0, sizeof(dev->queue_regions));
	for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++) {
		dev->workers[index]->input_queue_region = NULL;
		dev->workers[index]->output_queue_region = NULL;
	}
	dev->queue_configured = false;
}

static int cpu_accel_domain_queue_config_locked(
		struct cpu_accel_device *dev,
		struct cpu_accel_domain_queue_config *config)
{
	struct cpu_accel_region *regions[CPU_ACCEL_MAX_SPSC_QUEUES] = {};
	unsigned int cpu_count = dev->domain_config.cpu_count;
	unsigned int index;
	int ret = 0;

	if (dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION ||
	    current->mm != dev->companion_mm || !dev->configured ||
	    dev->queue_configured ||
	    READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_IDLE ||
	    dev->domain_config.workload != CPU_ACCEL_WORKLOAD_USER_PIPELINE ||
	    cpu_count < 2 || config->reserved ||
	    config->queue_count != cpu_count - 1)
		return -EINVAL;

	mutex_lock(&dev->region_lock);
	for (index = 0; index < config->queue_count; index++) {
		struct cpu_accel_region *region =
			cpu_accel_region_find(dev, config->region_ids[index]);
		unsigned int sibling;

		if (!region || region->type != CPU_ACCEL_REGION_TYPE_SPSC_QUEUE ||
		    !region->attached ||
		    region->state != CPU_ACCEL_REGION_ATTACHED ||
		    region->permissions != CPU_ACCEL_REGION_PERM_BIDIRECTIONAL ||
		    atomic_read(&region->manager_mappings) != 1 ||
		    atomic_read(&region->owner_mappings) ||
		    !cpu_accel_spsc_capacity_valid(config->capacities[index]) ||
		    !cpu_accel_spsc_queue_valid(region, config->capacities[index],
						index, index + 1)) {
			ret = -EINVAL;
			break;
		}
		for (sibling = 0; sibling < index; sibling++) {
			if (regions[sibling] == region) {
				ret = -EINVAL;
				break;
			}
		}
		if (ret)
			break;
		regions[index] = region;
	}
	if (!ret) {
		memcpy(dev->queue_regions, regions, sizeof(regions));
		dev->queue_config = *config;
		for (index = 0; index < cpu_count; index++) {
			dev->workers[index]->input_queue_region =
				index ? regions[index - 1] : NULL;
			dev->workers[index]->output_queue_region =
				index + 1 < cpu_count ? regions[index] : NULL;
		}
		for (index = 0; index < config->queue_count; index++)
			regions[index]->state = CPU_ACCEL_REGION_ACTIVE;
		dev->queue_configured = true;
	}
	mutex_unlock(&dev->region_lock);
	return ret;
}

static u64 cpu_accel_worker_mmap_token(void)
{
	u64 sequence = atomic64_inc_return(&cpu_accel_worker_token_sequence);

	if (!sequence || sequence > (ULONG_MAX >> PAGE_SHIFT))
		return 0;
	return (sequence << PAGE_SHIFT) | (1ULL << 48);
}

static void cpu_accel_domain_stop_all(struct cpu_accel_device *dev)
{
	unsigned int index;

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		atomic_set(&worker->stop_requested, 1);
		WRITE_ONCE(worker->shared->stop_requested, 1);
	}
}

static void cpu_accel_domain_release_resources(struct cpu_accel_device *dev)
{
	unsigned int index;

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];
		int ret;

		ret = cpu_accel_restore_irq_quarantine(worker);
		if (ret)
			pr_err("cpu_accel: IRQ cleanup failed for worker CPU %u: %d\n",
			       worker->config.cpu, ret);
		if (!worker->irq_quarantine)
			cpu_accel_release_workqueue(worker);
		cpu_accel_region_recover(worker);
	}
}

static int cpu_accel_domain_config_locked(struct cpu_accel_device *dev,
					  struct cpu_accel_domain_config *config)
{
	struct cpu_accel_worker *worker;
	unsigned int attached_count;
	unsigned int index;
	int ret;

	if (dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION ||
	    current->mm != dev->companion_mm)
		return -EOPNOTSUPP;
	if (dev->configured || READ_ONCE(dev->shared->state) ==
	    CPU_ACCEL_STATE_READY || READ_ONCE(dev->shared->state) ==
	    CPU_ACCEL_STATE_RUNNING)
		return -EBUSY;
	if (!cpu_accel_domain_common_config_valid(config))
		return -EINVAL;
	ret = cpu_accel_domain_topology_valid(config);
	if (ret)
		return ret;
	cpu_accel_domain_queue_clear(dev);

	mutex_lock(&dev->region_lock);
	attached_count = cpu_accel_region_snapshot(dev, false);
	if (attached_count == U32_MAX) {
		ret = -EINVAL;
		goto unlock;
	}
	if (attached_count !=
	    (cpu_accel_user_workload(config->workload) ?
	     config->cpu_count : 0)) {
		ret = -EINVAL;
		goto unlock;
	}
	mutex_unlock(&dev->region_lock);

	for (index = 0; index < config->cpu_count; index++) {
		u64 token = cpu_accel_worker_mmap_token();

		if (!token) {
			ret = -ENOSPC;
			goto fail;
		}
		worker = dev->workers[index];
		worker->index = index;
		worker->shared = (struct cpu_accel_shared *)
			((char *)dev->worker_shared +
			 (size_t)index * CPU_ACCEL_MAP_SIZE);
		worker->mmap_token = token;
		config->mmap_tokens[index] = token;
		worker->config = (struct cpu_accel_config){
			.cpu = config->cpus[index],
			.flags = config->flags,
			.workload = config->workload,
			.work_bytes = config->work_bytes,
			.duration_ns = config->duration_ns,
			.period_ns = config->period_ns,
		};
		worker->workload_region =
			cpu_accel_user_workload(config->workload) ?
			dev->attached_regions[index] : NULL;
		ret = cpu_accel_prepare_workload(worker, &worker->config);
		if (ret)
			goto fail;
	}

	mutex_lock(&dev->region_lock);
	cpu_accel_region_activate_snapshot(dev);
	mutex_unlock(&dev->region_lock);
	dev->region_set_epoch =
		cpu_accel_region_next_epoch(dev->region_set_epoch);
	dev->domain_config = *config;
	dev->configured = true;
	dev->domain_running = false;
	cpu_accel_reset_shared(dev);
	dev->shared->cpu = config->cpus[0];
	dev->shared->flags = config->flags;
	dev->shared->workload = config->workload;
	dev->shared->backend =
		cpu_accel_backend_id_for_workload(config->workload);
	dev->shared->backend_flags =
		cpu_accel_backend_flags_for_workload(config->workload);
	dev->shared->region_count = attached_count;
	dev->shared->region_set_epoch = dev->region_set_epoch;
	dev->shared->duration_ns = config->duration_ns;
	dev->shared->period_ns = config->period_ns;
	for (index = 0; index < config->cpu_count; index++)
		cpu_accel_reset_worker_shared(dev->workers[index]);
	return 0;

fail:
	for (index = 0; index < config->cpu_count; index++)
		cpu_accel_free_workload(dev->workers[index]);
	for (index = 0; index < config->cpu_count; index++)
		dev->workers[index]->workload_region = NULL;
	mutex_lock(&dev->region_lock);
	cpu_accel_region_clear_snapshot(dev, false);
	mutex_unlock(&dev->region_lock);
	return ret;

unlock:
	mutex_unlock(&dev->region_lock);
	return ret;
}

static int cpu_accel_domain_start_locked(struct cpu_accel_device *dev)
{
	struct cpu_accel_domain_config *config = &dev->domain_config;
	bool user_workload = cpu_accel_user_workload(config->workload);
	unsigned int index;
	unsigned int current_cpu;
	int ret;

	if (dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION ||
	    !dev->configured)
		return -EOPNOTSUPP;
	if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
	    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING)
		return -EBUSY;
	current_cpu = get_cpu();
	dev->controller_cpu = current_cpu;
	put_cpu();
	for (index = 0; index < config->cpu_count; index++) {
		if (config->cpus[index] == current_cpu)
			return -EBUSY;
	}

	ret = 0;
	cpus_read_lock();
	for (index = 0; index < config->cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (!cpu_online(worker->config.cpu)) {
			ret = -ENODEV;
			break;
		}
		ret = workqueue_accel_cpu_reserve(worker->config.cpu);
		worker->workqueue_reserved = !ret;
		if (ret)
			break;
		if (worker->config.flags & CPU_ACCEL_FLAG_IRQ_QUARANTINE) {
			ret = irq_accel_quarantine_cpu(worker->config.cpu,
						       &worker->irq_quarantine,
						       &worker->irq_quarantined,
						       &worker->irq_quarantine_blockers);
			if (ret)
				break;
		}
	}
	if (!ret) {
		for (index = 0; index < config->cpu_count; index++) {
			ret = cpu_accel_region_begin(dev->workers[index]);
			if (ret)
				break;
		}
	}
	cpus_read_unlock();
	if (ret) {
		cpu_accel_domain_release_resources(dev);
		return ret;
	}
	ret = cpu_accel_device_activate(dev);
	if (ret) {
		cpu_accel_domain_release_resources(dev);
		return ret;
	}

	dev->sequence++;
	atomic_set(&dev->domain_joined, user_workload ? 0 : config->cpu_count);
	atomic_set(&dev->domain_active, 0);
	atomic_set(&dev->domain_terminal, 0);
	dev->domain_result = 0;
	dev->domain_running = false;
	for (index = 0; index < config->cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		reinit_completion(&worker->lifecycle_done);
		reinit_completion(&worker->activation_done);
		worker->lifecycle_ret = -EINPROGRESS;
		worker->lifecycle_final_state = CPU_ACCEL_STATE_COMPLETE;
		worker->joined = !user_workload;
		worker->terminal = false;
		worker->shared->sequence = dev->sequence;
		worker->shared->stop_requested = 0;
		worker->shared->start_ns = 0;
		worker->shared->end_ns = 0;
		worker->shared->lifecycle_entry_ns = 0;
		worker->shared->lifecycle_exit_ns = 0;
		worker->shared->user_active_start_ns = 0;
		worker->shared->user_active_end_ns = 0;
		worker->shared->user_escape_count = 0;
		worker->shared->recovery_state = CPU_ACCEL_RECOVERY_NONE;
		worker->shared->recovery_error = 0;
		worker->shared->recovery_requested_ns = 0;
		worker->shared->recovery_completed_ns = 0;
		worker->shared->recovery_attempts = 0;
		atomic_set(&worker->enter_requested, 1);
		atomic_set(&worker->stop_requested, 0);
		atomic_set(&worker->watchdog_fired, 0);
		atomic_set(&worker->user_escape_requested, 0);
		atomic_set(&worker->user_escape_seen, 0);
		atomic64_set(&worker->workqueue_queued, 0);
		atomic64_set(&worker->workqueue_executed, 0);
		atomic64_set(&worker->user_escape_count, 0);
		WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_ENTERING);
		cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_IDLE);
	}
	WRITE_ONCE(dev->shared->sequence, dev->sequence);
	WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_ENTERING);
	cpu_accel_state_write(dev, CPU_ACCEL_STATE_READY);
	if (user_workload)
		return 0;

	ret = 0;
	for (index = 0; index < config->cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (index == cpu_accel_domain_activation_fail_worker) {
			ret = -ENOMEM;
			worker->terminal = true;
			atomic_inc(&dev->domain_terminal);
			worker->lifecycle_ret = ret;
			worker->lifecycle_final_state =
				CPU_ACCEL_STATE_ERROR;
			cpu_accel_worker_state_write(worker,
						     CPU_ACCEL_STATE_ERROR);
			complete(&worker->lifecycle_done);
			break;
		}
		ret = cpu_accel_create_lifecycle_thread(worker);
		if (ret) {
			worker->terminal = true;
			atomic_inc(&dev->domain_terminal);
			worker->lifecycle_ret = ret;
			worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
			cpu_accel_worker_state_write(worker,
						     CPU_ACCEL_STATE_ERROR);
			complete(&worker->lifecycle_done);
			break;
		}
	}
	if (!ret) {
		for (index = 0; index < config->cpu_count; index++) {
			if (!wait_for_completion_timeout(
					&dev->workers[index]->activation_done,
					msecs_to_jiffies(6000))) {
				ret = -ETIMEDOUT;
				break;
			}
			if (dev->workers[index]->lifecycle_ret)
				ret = dev->workers[index]->lifecycle_ret;
		}
	}
	if (ret) {
		bool timed_out = false;

		cpu_accel_domain_stop_all(dev);
		for (index = 0; index < config->cpu_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			if (!worker->lifecycle_thread && !worker->terminal) {
				worker->terminal = true;
				atomic_inc(&dev->domain_terminal);
				worker->lifecycle_ret = ret;
				worker->lifecycle_final_state =
					CPU_ACCEL_STATE_ERROR;
				cpu_accel_worker_state_write(worker,
							     CPU_ACCEL_STATE_ERROR);
				complete(&worker->lifecycle_done);
			}
		}
		mutex_unlock(&dev->lock);
		for (index = 0; index < config->cpu_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			if (!wait_for_completion_timeout(&worker->lifecycle_done,
							msecs_to_jiffies(6000))) {
				timed_out = true;
				break;
			}
			complete(&worker->lifecycle_done);
		}
		mutex_lock(&dev->lock);
		if (timed_out) {
			ret = -ETIMEDOUT;
			return ret;
		}
		cpu_accel_domain_release_resources(dev);
		cpu_accel_domain_try_finish(dev);
		return ret;
	}

	for (index = 0; index < config->cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (worker->config.flags & CPU_ACCEL_FLAG_PERSISTENT) {
			unsigned long watchdog_jiffies =
				max_t(unsigned long, 1,
				      nsecs_to_jiffies(worker->config.duration_ns));

			mod_timer(&worker->watchdog_timer,
				  jiffies + watchdog_jiffies);
		}
	}
	WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_ACCELERATOR);
	dev->domain_running = true;
	cpu_accel_state_write(dev, CPU_ACCEL_STATE_RUNNING);
	return 0;
}

static int cpu_accel_domain_abort_user_locked(
		struct cpu_accel_device *dev, struct cpu_accel_worker *failed,
		int result)
{
	unsigned int index;

	if (!failed->joined) {
		failed->joined = true;
		atomic_inc(&dev->domain_joined);
	}
	if (!failed->terminal) {
		failed->terminal = true;
		atomic_inc(&dev->domain_terminal);
		complete(&failed->lifecycle_done);
	}
	failed->lifecycle_ret = result;
	failed->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
	cpu_accel_worker_state_write(failed, CPU_ACCEL_STATE_ERROR);
	WRITE_ONCE(failed->shared->mode, CPU_ACCEL_MODE_RECOVERY);

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (!worker->joined) {
			worker->joined = true;
			atomic_inc(&dev->domain_joined);
		}
		if (!worker->terminal && !worker->user_image.active) {
			worker->terminal = true;
			atomic_inc(&dev->domain_terminal);
			worker->lifecycle_ret = -ECANCELED;
			worker->lifecycle_final_state = CPU_ACCEL_STATE_ERROR;
			cpu_accel_worker_state_write(worker,
						     CPU_ACCEL_STATE_ERROR);
			WRITE_ONCE(worker->shared->mode,
				   CPU_ACCEL_MODE_RECOVERY);
			complete(&worker->lifecycle_done);
		}
	}

	cpu_accel_domain_stop_all(dev);
	WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_RECOVERY);
	mutex_unlock(&dev->lock);

	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (worker->user_image.active &&
		    !wait_for_completion_timeout(&worker->lifecycle_done,
						 msecs_to_jiffies(6000))) {
			mutex_lock(&dev->lock);
			return -ETIMEDOUT;
		}
	}

	mutex_lock(&dev->lock);
	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		struct cpu_accel_worker *worker = dev->workers[index];

		if (!worker->user_image.active)
			WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_LINUX);
	}
	cpu_accel_user_image_release(failed);
	cpu_accel_region_finish(failed, true);
	cpu_accel_domain_release_resources(dev);
	cpu_accel_domain_try_finish(dev);
	return result;
}

static int cpu_accel_domain_worker_join_locked(
		struct cpu_accel_device *dev,
		struct cpu_accel_domain_worker_join *join,
		void __user *user_argument)
{
	struct cpu_accel_worker *worker = NULL;
	unsigned int index;
	int ret;

	if (dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION ||
	    READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_READY ||
	    !cpu_accel_user_workload(dev->domain_config.workload) ||
	    (dev->domain_config.workload ==
	     CPU_ACCEL_WORKLOAD_USER_PIPELINE && !dev->queue_configured) ||
	    current->mm == dev->companion_mm)
		return -EOPNOTSUPP;
	if (join->reserved)
		return -EINVAL;
	for (index = 0; index < dev->domain_config.cpu_count; index++) {
		worker = dev->workers[index];
		if (worker->config.cpu == join->cpu)
			break;
		worker = NULL;
	}
	if (!worker || worker->joined ||
	    raw_smp_processor_id() != worker->config.cpu ||
	    cpumask_weight(current->cpus_ptr) != 1 ||
	    !cpumask_test_cpu(worker->config.cpu, current->cpus_ptr))
		return -EXDEV;

	worker->config.user_entry_ip = join->user_entry_ip;
	worker->config.user_stack_top = join->user_stack_top;
	worker->config.user_stack_bytes = join->user_stack_bytes;
	worker->config.user_image_start = join->user_image_start;
	worker->config.user_image_bytes = join->user_image_bytes;
	worker->config.user_arg = join->user_arg;
	worker->config.user_escape_ip = join->user_escape_ip;
	worker->config.user_reclaim_page = join->user_reclaim_page;
	ret = cpu_accel_user_image_prepare(worker);
	if (ret)
		goto fail;

	worker->joined = true;
	atomic_inc(&dev->domain_joined);
	join->worker_index = worker->index;
	if (copy_to_user(user_argument, join, sizeof(*join))) {
		ret = -EFAULT;
		goto fail_after_join;
	}

	worker->user_image.active = true;
	atomic_set(&worker->running, 1);
	atomic_inc(&dev->domain_active);
	worker->lifecycle_ret = 0;
	WRITE_ONCE(worker->shared->mode, CPU_ACCEL_MODE_ACCELERATOR);
	cpu_accel_worker_state_write(worker, CPU_ACCEL_STATE_READY);
	if (atomic_read(&dev->domain_joined) ==
	    dev->domain_config.cpu_count) {
		if (atomic_read(&dev->domain_active) !=
		    dev->domain_config.cpu_count ||
		    atomic_read(&dev->domain_terminal)) {
			ret = -ECANCELED;
			goto fail_after_join;
		}
		for (index = 0; index < dev->domain_config.cpu_count; index++) {
			struct cpu_accel_worker *domain_worker = dev->workers[index];

			if (domain_worker->config.flags & CPU_ACCEL_FLAG_PERSISTENT) {
				unsigned long watchdog_jiffies =
					max_t(unsigned long, 1,
					      nsecs_to_jiffies(domain_worker->config.duration_ns));

				mod_timer(&domain_worker->watchdog_timer,
					  jiffies + watchdog_jiffies);
			}
			cpu_accel_worker_state_write(domain_worker,
						     CPU_ACCEL_STATE_RUNNING);
		}
		WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_ACCELERATOR);
		dev->domain_running = true;
		cpu_accel_state_write(dev, CPU_ACCEL_STATE_RUNNING);
	}
	local_irq_disable();
	ret = cpu_accel_arch_user_enter(worker);
	if (!ret && !cpu_accel_user_death_safe(worker->config.workload))
		preempt_disable();
	local_irq_enable();
	if (ret)
		goto fail_after_join;
	return 0;

fail_after_join:
	if (worker->user_image.active)
		atomic_dec(&dev->domain_active);
	worker->user_image.active = false;
	atomic_set(&worker->running, 0);
	return cpu_accel_domain_abort_user_locked(dev, worker, ret);

fail:
	return cpu_accel_domain_abort_user_locked(dev, worker, ret);
}

static long cpu_accel_ioctl(struct file *file, unsigned int command,
			    unsigned long argument)
{
	struct cpu_accel_device *dev = file->private_data;
	struct cpu_accel_config config;
	struct cpu_accel_capabilities capabilities;
	struct cpu_accel_abi_info abi_info;
	struct cpu_accel_abi_select abi_select;
	struct cpu_accel_arch_telemetry arch_telemetry;
	struct cpu_accel_x86_image_admission x86_image;
	struct cpu_accel_domain_config domain_config;
	struct cpu_accel_domain_worker_join domain_join;
	struct cpu_accel_domain_worker_escape domain_worker_escape;
	struct cpu_accel_domain_status domain_status;
	struct cpu_accel_domain_queue_config domain_queue_config;
	struct cpu_accel_region_create region_create;
	struct cpu_accel_region_ref region_ref;
	struct cpu_accel_region_info region_info;
	unsigned int attached_count;
	int ret = 0;

	if (_IOC_TYPE(command) != CPU_ACCEL_IOC_MAGIC)
		return -ENOTTY;
	if (command == CPU_ACCEL_IOC_USER_ESCAPE)
		return cpu_accel_user_escape(dev);
	if (command == CPU_ACCEL_IOC_USER_EXIT)
		return cpu_accel_user_exit_ioctl(dev);

	mutex_lock(&dev->lock);
	switch (command) {
	case CPU_ACCEL_IOC_GET_ABI_INFO:
		abi_info = (struct cpu_accel_abi_info){
			.current_abi = CPU_ACCEL_ABI_VERSION,
			.min_abi = CPU_ACCEL_ABI_MIN_VERSION,
			.max_abi = CPU_ACCEL_ABI_VERSION,
			.selected_abi = dev->selected_abi,
		};
		if (copy_to_user((void __user *)argument, &abi_info,
				 sizeof(abi_info)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_SET_ABI_VERSION:
		if (copy_from_user(&abi_select, (void __user *)argument,
				   sizeof(abi_select))) {
			ret = -EFAULT;
			break;
		}
		if (abi_select.reserved ||
		    abi_select.requested_abi < CPU_ACCEL_ABI_MIN_VERSION ||
		    abi_select.requested_abi > CPU_ACCEL_ABI_VERSION) {
			ret = -EINVAL;
			break;
		}
		abi_select.selected_abi = abi_select.requested_abi;
		if (copy_to_user((void __user *)argument, &abi_select,
				 sizeof(abi_select))) {
			ret = -EFAULT;
		} else {
			dev->selected_abi = abi_select.requested_abi;
			dev->shared->abi_version = dev->selected_abi;
		}
		break;

	case CPU_ACCEL_IOC_GET_ARCH_TELEMETRY:
		arch_telemetry = (struct cpu_accel_arch_telemetry){
			.arch_irq_count = dev->shared->arch_irq_count,
			.arch_ipi_count = dev->shared->arch_ipi_count,
			.arch_tlb_count = dev->shared->arch_tlb_count,
			.arch_tlb_shootdown_targets =
				dev->shared->arch_tlb_shootdown_targets,
			.arch_reschedule_deferred =
				dev->shared->arch_reschedule_deferred,
			.arch_call_function_deferred =
				dev->shared->arch_call_function_deferred,
			.arch_nmi_count = dev->shared->arch_nmi_count,
			.arch_mce_exception_count =
				dev->shared->arch_mce_exception_count,
			.arch_mce_poll_count =
				dev->shared->arch_mce_poll_count,
			.arch_counters_valid =
				dev->shared->arch_counters_valid,
		};
		if (copy_to_user((void __user *)argument, &arch_telemetry,
				 sizeof(arch_telemetry)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_X86_IMAGE_ADMISSION:
		if (copy_from_user(&x86_image, (void __user *)argument,
				   sizeof(x86_image))) {
			ret = -EFAULT;
			break;
		}
		if (x86_image.reserved || x86_image.image_handle ||
		    !x86_image.user_entry_ip || !x86_image.user_stack_top ||
		    !x86_image.user_stack_bytes ||
		    !x86_image.user_image_start ||
		    !x86_image.user_image_bytes || !x86_image.user_arg ||
		    !x86_image.user_escape_ip) {
			ret = -EINVAL;
			break;
		}
		x86_image.image_handle = 1;
		if (copy_to_user((void __user *)argument, &x86_image,
				 sizeof(x86_image)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_DOMAIN_CONFIG:
		if (copy_from_user(&domain_config, (void __user *)argument,
				   sizeof(domain_config))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_domain_config_locked(dev, &domain_config);
		if (!ret && copy_to_user((void __user *)argument,
					 &domain_config,
					 sizeof(domain_config)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_DOMAIN_START:
		ret = cpu_accel_domain_start_locked(dev);
		break;

	case CPU_ACCEL_IOC_DOMAIN_WORKER_JOIN:
		if (copy_from_user(&domain_join, (void __user *)argument,
				   sizeof(domain_join))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_domain_worker_join_locked(dev, &domain_join,
							  (void __user *)argument);
		break;

	case CPU_ACCEL_IOC_DOMAIN_WORKER_ESCAPE:
		if (copy_from_user(&domain_worker_escape,
				   (void __user *)argument,
				   sizeof(domain_worker_escape))) {
			ret = -EFAULT;
			break;
		}
		if (dev->selected_abi < CPU_ACCEL_ABI_DOMAIN_VERSION) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (domain_worker_escape.reserved ||
		    domain_worker_escape.worker_index >=
		    CPU_ACCEL_MAX_WORKERS) {
			ret = -EINVAL;
			break;
		}
		mutex_unlock(&dev->lock);
		return cpu_accel_user_escape_worker(
			dev, dev->workers[domain_worker_escape.worker_index]);

	case CPU_ACCEL_IOC_DOMAIN_STATUS:
		if (copy_from_user(&domain_status, (void __user *)argument,
				   sizeof(domain_status))) {
			ret = -EFAULT;
			break;
		}
		if (domain_status.reserved || dev->selected_abi !=
		    CPU_ACCEL_ABI_VERSION) {
			ret = -EINVAL;
			break;
		}
		domain_status = (struct cpu_accel_domain_status){
			.state = READ_ONCE(dev->shared->state),
			.worker_count = dev->domain_config.cpu_count,
			.joined_workers = atomic_read(&dev->domain_joined),
			.active_workers = atomic_read(&dev->domain_active),
			.terminal_workers = atomic_read(&dev->domain_terminal),
			.result = dev->domain_result,
			.start_ns = READ_ONCE(dev->shared->start_ns),
			.end_ns = READ_ONCE(dev->shared->end_ns),
		};
		for (unsigned int index = 0;
		     index < dev->domain_config.cpu_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			domain_status.worker_states[index] =
				READ_ONCE(worker->shared->state);
			domain_status.worker_results[index] =
				worker->lifecycle_ret;
		}
		if (copy_to_user((void __user *)argument, &domain_status,
				 sizeof(domain_status)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_DOMAIN_QUEUE_CONFIG:
		if (copy_from_user(&domain_queue_config,
				   (void __user *)argument,
				   sizeof(domain_queue_config))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_domain_queue_config_locked(
			dev, &domain_queue_config);
		if (!ret && copy_to_user((void __user *)argument,
					 &domain_queue_config,
					 sizeof(domain_queue_config)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_DEVICE_GET_CAPABILITIES:
	{
		struct cpu_accel_device_capabilities device_capabilities;

		if (copy_from_user(&device_capabilities,
				   (void __user *)argument,
				   sizeof(device_capabilities))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_get_capabilities(dev,
							&device_capabilities);
		if (!ret &&
		    copy_to_user((void __user *)argument, &device_capabilities,
				 sizeof(device_capabilities)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_ATTACH:
	{
		struct cpu_accel_device_attach device_attach;

		if (copy_from_user(&device_attach, (void __user *)argument,
				   sizeof(device_attach))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_attach(dev, &device_attach);
		if (!ret &&
		    copy_to_user((void __user *)argument, &device_attach,
				 sizeof(device_attach)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_DETACH:
	{
		struct cpu_accel_device_ref device_ref;

		if (copy_from_user(&device_ref, (void __user *)argument,
				   sizeof(device_ref))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_detach(dev, &device_ref);
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_DMA_MAP:
	{
		struct cpu_accel_device_dma_map device_dma_map;

		if (copy_from_user(&device_dma_map,
				   (void __user *)argument,
				   sizeof(device_dma_map))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_dma_map(dev, &device_dma_map);
		if (!ret &&
		    copy_to_user((void __user *)argument, &device_dma_map,
				 sizeof(device_dma_map)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_DMA_UNMAP:
	case CPU_ACCEL_IOC_DEVICE_MMIO_UNMAP:
	{
		struct cpu_accel_device_mapping_ref device_mapping_ref;

		if (copy_from_user(&device_mapping_ref,
				   (void __user *)argument,
				   sizeof(device_mapping_ref))) {
			ret = -EFAULT;
			break;
		}
		if (command == CPU_ACCEL_IOC_DEVICE_DMA_UNMAP)
			ret = cpu_accel_device_mapping_unmap(
				dev, &device_mapping_ref,
				CPU_ACCEL_DEVICE_MAPPING_DMA);
		else
			ret = cpu_accel_device_mapping_unmap(
				dev, &device_mapping_ref,
				CPU_ACCEL_DEVICE_MAPPING_MMIO);
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_MMIO_MAP:
	{
		struct cpu_accel_device_mmio_map device_mmio_map;

		if (copy_from_user(&device_mmio_map,
				   (void __user *)argument,
				   sizeof(device_mmio_map))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_mmio_map(dev, &device_mmio_map);
		if (!ret &&
		    copy_to_user((void __user *)argument, &device_mmio_map,
				 sizeof(device_mmio_map)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_MAPPING_INFO:
	{
		struct cpu_accel_device_mapping_info device_mapping_info;

		if (copy_from_user(&device_mapping_info,
				   (void __user *)argument,
				   sizeof(device_mapping_info))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_mapping_info(dev,
						    &device_mapping_info);
		if (!ret &&
		    copy_to_user((void __user *)argument,
				 &device_mapping_info,
				 sizeof(device_mapping_info)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_DEVICE_STATUS:
	{
		struct cpu_accel_device_status device_status;

		if (copy_from_user(&device_status, (void __user *)argument,
				   sizeof(device_status))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_device_status(dev, &device_status);
		if (!ret &&
		    copy_to_user((void __user *)argument, &device_status,
				 sizeof(device_status)))
			ret = -EFAULT;
		break;
	}

	case CPU_ACCEL_IOC_CONFIG:
	{
		struct cpu_accel_worker *worker = dev->workers[0];

		if (copy_from_user(&config, (void __user *)argument,
				   sizeof(config))) {
			ret = -EFAULT;
			break;
		}
		if (dev->selected_abi >= CPU_ACCEL_ABI_DOMAIN_VERSION) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING ||
		    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY ||
		    worker->lifecycle_thread || worker->user_image.active) {
			ret = -EBUSY;
			break;
		}
		if (cpu_accel_user_workload(config.workload) &&
		    current->mm == dev->companion_mm) {
			ret = -EXDEV;
			break;
		}
		if (dev->configured) {
			ret = -EBUSY;
			break;
		}
		if (!config.flags)
			config.flags = CPU_ACCEL_FLAG_IRQS_OFF;
		if (!(config.flags & CPU_ACCEL_FLAG_IRQS_OFF) ||
		    config.flags & ~(CPU_ACCEL_FLAG_IRQS_OFF |
				     CPU_ACCEL_FLAG_PERSISTENT |
				     CPU_ACCEL_FLAG_REQUIRE_QUIESCENT |
				     CPU_ACCEL_FLAG_IRQ_QUARANTINE) ||
			    config.reserved ||
		    config.workload > CPU_ACCEL_WORKLOAD_USER_PIPELINE ||
		    config.work_bytes > CPU_ACCEL_MAX_WORK_BYTES ||
		    (config.workload == CPU_ACCEL_WORKLOAD_TIMESTAMP &&
		     config.work_bytes) ||
		    (config.workload == CPU_ACCEL_WORKLOAD_MEMMOVE &&
		     (config.work_bytes < 64 ||
		      config.work_bytes >
		      CPU_ACCEL_MAX_MEMMOVE_WORK_BYTES)) ||
			(config.workload == CPU_ACCEL_WORKLOAD_USER_HANG &&
			 !(cpu_accel_backend_flags_for_workload(config.workload) &
			   CPU_ACCEL_BACKEND_FLAG_USER_ESCAPE)) ||
			(cpu_accel_user_workload(config.workload) &&
				 ((config.workload != CPU_ACCEL_WORKLOAD_USER_REGION &&
				   config.work_bytes) ||
				  (config.workload == CPU_ACCEL_WORKLOAD_USER_REGION &&
				   (!config.work_bytes ||
				    config.work_bytes > CPU_ACCEL_MAX_WORK_BYTES)) ||
			  config.user_entry_ip == 0 || config.user_stack_top == 0 ||
			  config.user_stack_bytes == 0 || config.user_image_start == 0 ||
			  config.user_image_bytes == 0 || config.user_arg == 0 ||
			  config.user_escape_ip == 0 ||
			  ((config.workload == CPU_ACCEL_WORKLOAD_USER_RECLAIM) !=
			   !!config.user_reclaim_page))) ||
			(!cpu_accel_user_workload(config.workload) &&
			 (config.user_entry_ip || config.user_stack_top ||
			  config.user_stack_bytes || config.user_image_start ||
			  config.user_image_bytes || config.user_arg ||
			  config.user_escape_ip || config.user_reclaim_page)) ||
		    !config.period_ns || !config.duration_ns ||
		    config.duration_ns > CPU_ACCEL_MAX_DURATION_NS ||
		    config.cpu >= nr_cpu_ids || config.cpu == 0) {
			ret = -EINVAL;
			break;
		}

		cpus_read_lock();
		if (!cpu_online(config.cpu))
			ret = -ENODEV;
		cpus_read_unlock();
		if (ret)
			break;

		mutex_lock(&dev->region_lock);
		attached_count = cpu_accel_region_snapshot(dev, true);
		if (attached_count == U32_MAX) {
			ret = -EINVAL;
			goto config_unlock;
		}
		if (attached_count !=
		    ((config.workload == CPU_ACCEL_WORKLOAD_USER_REGION ||
		      config.workload == CPU_ACCEL_WORKLOAD_USER_CYCLICTEST ||
			      config.workload == CPU_ACCEL_WORKLOAD_USER_OSLAT ||
			      config.workload == CPU_ACCEL_WORKLOAD_USER_PIPELINE) ? 1 : 0)) {
			ret = -EINVAL;
			goto config_unlock;
		}
		worker->config = config;
		worker->workload_region = attached_count ?
			dev->attached_regions[0] : NULL;
		dev->domain_config = (struct cpu_accel_domain_config){
			.cpu_count = 1,
			.flags = config.flags,
			.workload = config.workload,
			.work_bytes = config.work_bytes,
			.duration_ns = config.duration_ns,
			.period_ns = config.period_ns,
		};
		dev->domain_config.cpus[0] = config.cpu;
		dev->configured = true;
		mutex_unlock(&dev->region_lock);

#ifdef CONFIG_X86
		if (cpu_accel_user_workload(config.workload)) {
			struct mm_struct *mm = current->mm;

			mmap_read_lock(current->mm);
			ret = cpu_accel_validate_control_and_regions(
				dev, mm, worker);
			mmap_read_unlock(current->mm);
			if (ret)
				goto config_fail;
		}
#endif
		ret = cpu_accel_prepare_workload(worker, &config);
		if (ret)
			goto config_fail;

		mutex_lock(&dev->region_lock);
		cpu_accel_region_activate_snapshot(dev);
		mutex_unlock(&dev->region_lock);
		dev->region_set_epoch =
			cpu_accel_region_next_epoch(dev->region_set_epoch);
		cpu_accel_reset_shared(dev);
		worker->shared = dev->shared;
		worker->index = 0;
		dev->shared->cpu = config.cpu;
		dev->shared->flags = config.flags;
		dev->shared->workload = config.workload;
		dev->shared->backend =
			cpu_accel_backend_id_for_workload(config.workload);
		dev->shared->backend_flags =
			cpu_accel_backend_flags_for_workload(config.workload);
		dev->shared->region_count = attached_count;
		dev->shared->region_set_epoch = dev->region_set_epoch;
		dev->shared->duration_ns = config.duration_ns;
		dev->shared->period_ns = config.period_ns;
		break;
	}

config_unlock:
		cpu_accel_region_clear_snapshot(dev, false);
		mutex_unlock(&dev->region_lock);
		break;

config_fail:
		mutex_lock(&dev->region_lock);
		cpu_accel_region_clear_snapshot(dev, false);
		mutex_unlock(&dev->region_lock);
		dev->workers[0]->workload_region = NULL;
		dev->configured = false;
		break;

	case CPU_ACCEL_IOC_START:
		if (dev->selected_abi >= CPU_ACCEL_ABI_DOMAIN_VERSION) {
			ret = -EOPNOTSUPP;
			break;
		}
		ret = cpu_accel_start_locked(dev);
		break;

	case CPU_ACCEL_IOC_STOP:
	{
		unsigned int index;

		if (READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_RUNNING &&
		    READ_ONCE(dev->shared->state) != CPU_ACCEL_STATE_READY) {
			ret = -EALREADY;
			break;
		}
		for (index = 0; index < dev->domain_config.cpu_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			atomic_set(&worker->stop_requested, 1);
			WRITE_ONCE(worker->shared->stop_requested, 1);
		}
		WRITE_ONCE(dev->shared->mode, CPU_ACCEL_MODE_EXITING);
		break;
	}

	case CPU_ACCEL_IOC_EXIT:
		if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING ||
		    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY) {
			ret = -EBUSY;
			break;
		}
		ret = cpu_accel_lifecycle_exit(dev);
		break;

	case CPU_ACCEL_IOC_GET_CAPABILITIES:
		capabilities = (struct cpu_accel_capabilities){
			.max_region_count = cpu_accel_region_count_limit(),
			.max_region_bytes = cpu_accel_max_region_bytes,
			.max_total_region_bytes =
				cpu_accel_max_total_region_bytes,
			.supported_region_permissions =
				CPU_ACCEL_REGION_PERM_BIDIRECTIONAL |
				CPU_ACCEL_REGION_PERM_MANAGER_TO_OWNER |
				CPU_ACCEL_REGION_PERM_OWNER_TO_MANAGER,
		};
		if (copy_to_user((void __user *)argument, &capabilities,
				 sizeof(capabilities)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_REGION_CREATE:
		if (copy_from_user(&region_create, (void __user *)argument,
				   sizeof(region_create))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_region_create_locked(dev, &region_create);
		if (!ret && copy_to_user((void __user *)argument,
					 &region_create,
					 sizeof(region_create)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_REGION_ATTACH:
	case CPU_ACCEL_IOC_REGION_DETACH:
		if (copy_from_user(&region_ref, (void __user *)argument,
				   sizeof(region_ref))) {
			ret = -EFAULT;
			break;
		}
		if (command == CPU_ACCEL_IOC_REGION_ATTACH)
			ret = cpu_accel_region_attach_locked(dev, &region_ref);
		else
			ret = cpu_accel_region_detach_locked(dev, &region_ref);
		if (!ret && copy_to_user((void __user *)argument,
					 &region_ref, sizeof(region_ref)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_REGION_DESTROY:
		if (copy_from_user(&region_ref, (void __user *)argument,
				   sizeof(region_ref))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_region_destroy_locked(dev, &region_ref);
		break;

	case CPU_ACCEL_IOC_REGION_GET_INFO:
		if (copy_from_user(&region_info, (void __user *)argument,
				   sizeof(region_info))) {
			ret = -EFAULT;
			break;
		}
		ret = cpu_accel_region_info_locked(dev, &region_info);
		if (!ret && copy_to_user((void __user *)argument,
					 &region_info,
					 sizeof(region_info)))
			ret = -EFAULT;
		break;

	case CPU_ACCEL_IOC_RESET:
	{
		unsigned int worker_count = dev->domain_config.cpu_count;

		if (READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_RUNNING ||
		    READ_ONCE(dev->shared->state) == CPU_ACCEL_STATE_READY) {
			ret = -EBUSY;
			break;
		}
		for (unsigned int index = 0; index < worker_count; index++) {
			struct cpu_accel_worker *worker = dev->workers[index];

			if (worker->lifecycle_thread ||
			    worker->user_image.active) {
				ret = -EBUSY;
				break;
			}
			ret = cpu_accel_free_workload(worker);
			if (ret)
				break;
			worker->workload_region = NULL;
			worker->joined = false;
			worker->terminal = false;
		}
		if (ret)
			break;
		cpu_accel_device_clear(dev);
		cpu_accel_domain_queue_clear(dev);
		cpu_accel_region_detach_all(dev);
		dev->configured = false;
		dev->domain_running = false;
		dev->sequence = 0;
		dev->region_set_epoch =
			cpu_accel_region_next_epoch(dev->region_set_epoch);
		cpu_accel_reset_shared(dev);
		atomic_set(&dev->domain_joined, 0);
		atomic_set(&dev->domain_active, 0);
		atomic_set(&dev->domain_terminal, 0);
		dev->workers[0]->shared = dev->shared;
		memset(&dev->domain_config, 0, sizeof(dev->domain_config));
		dev->domain_config.cpu_count = 1;
		dev->domain_config.cpus[0] = dev->workers[0]->config.cpu;
		break;
	}

	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&dev->lock);
	return ret;
}

static __poll_t cpu_accel_poll(struct file *file, poll_table *wait)
{
	struct cpu_accel_device *dev = file->private_data;
	__poll_t events = 0;

	poll_wait(file, &dev->poll_wait, wait);
	if (cpu_accel_state_terminal(READ_ONCE(dev->shared->state)))
		events |= EPOLLIN | EPOLLRDNORM;
	return events;
}

static const struct file_operations cpu_accel_fops = {
	.owner		= THIS_MODULE,
	.open		= cpu_accel_open,
	.release	= cpu_accel_release,
	.mmap		= cpu_accel_mmap,
	.unlocked_ioctl	= cpu_accel_ioctl,
	.poll		= cpu_accel_poll,
};

static int __init cpu_accel_init(void)
{
	unsigned int index;
	int ret;

#ifdef CONFIG_X86
	/* Xen uses different IPI vectors and TLB-flush paths. */
	if (xen_domain()) {
		pr_err("cpu_accel: Xen guests are unsupported by the native x86 "
		       "backend\n");
		return -EOPNOTSUPP;
	}
#endif

	BUILD_BUG_ON(sizeof(struct cpu_accel_shared) > CPU_ACCEL_MAP_SIZE);

	mutex_init(&cpu_accel.lock);
	mutex_init(&cpu_accel.region_lock);
	init_waitqueue_head(&cpu_accel.poll_wait);
	cpu_accel.selected_abi = CPU_ACCEL_ABI_MIN_VERSION;
	atomic_set(&cpu_accel.opened, 0);
	atomic_set(&cpu_accel.domain_joined, 0);
	atomic_set(&cpu_accel.domain_active, 0);
	atomic_set(&cpu_accel.domain_terminal, 0);
	cpu_accel.shared = vmalloc_user(CPU_ACCEL_MAP_SIZE);
	if (!cpu_accel.shared)
		return -ENOMEM;
	cpu_accel.worker_shared = vmalloc_user(
		(size_t)CPU_ACCEL_MAX_WORKERS * CPU_ACCEL_MAP_SIZE);
	if (!cpu_accel.worker_shared) {
		vfree(cpu_accel.shared);
		return -ENOMEM;
	}
	for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++) {
		struct cpu_accel_worker *worker = &cpu_accel_workers[index];

		worker->dev = &cpu_accel;
		worker->index = index;
		worker->poll_wait = &cpu_accel.poll_wait;
		worker->config.workload = CPU_ACCEL_WORKLOAD_TIMESTAMP;
		cpu_accel.workers[index] = worker;
		init_completion(&worker->lifecycle_done);
		init_completion(&worker->activation_done);
		atomic_set(&worker->enter_requested, 0);
		atomic_set(&worker->stop_requested, 0);
		atomic_set(&worker->watchdog_fired, 0);
		atomic_set(&worker->user_escape_requested, 0);
		atomic_set(&worker->user_escape_seen, 0);
		atomic_set(&worker->running, 0);
		atomic64_set(&worker->workqueue_queued, 0);
		atomic64_set(&worker->workqueue_executed, 0);
		atomic64_set(&worker->user_escape_count, 0);
		timer_setup(&worker->watchdog_timer, cpu_accel_watchdog, 0);
#ifdef CONFIG_X86_LOCAL_APIC
		timer_setup(&worker->stop_escalation_timer,
			    cpu_accel_stop_escalation, 0);
#endif
#ifdef CONFIG_X86
		INIT_WORK(&worker->owner_death_work, cpu_accel_owner_death_work);
#endif
	}
	cpu_accel_workers[0].shared = cpu_accel.shared;
	cpu_accel.domain_config.cpu_count = 1;
	cpu_accel_reset_shared(&cpu_accel);
#ifdef CONFIG_X86_LOCAL_APIC
	ret = register_nmi_handler(NMI_LOCAL, cpu_accel_user_nmi,
				   NMI_FLAG_FIRST, "cpu_accel");
	if (ret) {
#ifdef CONFIG_X86_LOCAL_APIC
		for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++)
			timer_delete(&cpu_accel_workers[index].stop_escalation_timer);
#endif
		vfree(cpu_accel.shared);
		vfree(cpu_accel.worker_shared);
		return ret;
	}
#endif
	ret = cpu_accel_register_tracepoints();
	if (ret) {
#ifdef CONFIG_X86_LOCAL_APIC
		unregister_nmi_handler(NMI_LOCAL, "cpu_accel");
		for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++)
		timer_delete(&cpu_accel_workers[index].stop_escalation_timer);
#endif
		vfree(cpu_accel.shared);
		vfree(cpu_accel.worker_shared);
		return ret;
	}

	cpu_accel.misc.minor = MISC_DYNAMIC_MINOR;
	cpu_accel.misc.name = "cpu_accel";
	cpu_accel.misc.fops = &cpu_accel_fops;
	cpu_accel.misc.mode = 0600;
	ret = misc_register(&cpu_accel.misc);
	if (ret) {
		cpu_accel_unregister_tracepoints();
#ifdef CONFIG_X86_LOCAL_APIC
		unregister_nmi_handler(NMI_LOCAL, "cpu_accel");
		for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++)
			timer_delete(&cpu_accel_workers[index].stop_escalation_timer);
#endif
		vfree(cpu_accel.shared);
		vfree(cpu_accel.worker_shared);
		return ret;
	}

	pr_info("static SMP accelerator lifecycle prototype loaded\n");
	return 0;
}

static void __exit cpu_accel_exit(void)
{
	unsigned int index;

	/*
	 * Stop the death probe before draining the death work: the work
	 * takes the device lock and must not outlive the module data.
	 */
	cpu_accel_unregister_tracepoints();
#ifdef CONFIG_X86
	for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++)
		flush_work(&cpu_accel_workers[index].owner_death_work);
#endif
	mutex_lock(&cpu_accel.lock);
	if (READ_ONCE(cpu_accel.shared->state) == CPU_ACCEL_STATE_READY ||
	    READ_ONCE(cpu_accel.shared->state) == CPU_ACCEL_STATE_RUNNING) {
		for (index = 0; index < cpu_accel.domain_config.cpu_count;
		     index++) {
			atomic_set(&cpu_accel.workers[index]->stop_requested, 1);
			WRITE_ONCE(cpu_accel.workers[index]->shared->stop_requested, 1);
		}
	}
	cpu_accel_lifecycle_exit(&cpu_accel);
	for (index = 0; index < CPU_ACCEL_MAX_WORKERS; index++) {
		timer_delete_sync(&cpu_accel_workers[index].watchdog_timer);
#ifdef CONFIG_X86_LOCAL_APIC
		timer_delete_sync(&cpu_accel_workers[index].stop_escalation_timer);
#endif
		cpu_accel_free_workload(&cpu_accel_workers[index]);
	}
	cpu_accel_region_detach_all(&cpu_accel);
	cpu_accel_regions_release(&cpu_accel);
	mutex_unlock(&cpu_accel.lock);

	misc_deregister(&cpu_accel.misc);
#ifdef CONFIG_X86_LOCAL_APIC
	unregister_nmi_handler(NMI_LOCAL, "cpu_accel");
#endif
	vfree(cpu_accel.shared);
	vfree(cpu_accel.worker_shared);
	cpu_accel.shared = NULL;
	cpu_accel.worker_shared = NULL;
}

module_init(cpu_accel_init);
module_exit(cpu_accel_exit);

MODULE_IMPORT_NS("IOMMUFD");
MODULE_DESCRIPTION("Single-CPU accelerator lifecycle foundation prototype");
MODULE_LICENSE("GPL");
