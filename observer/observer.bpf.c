#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL

char LICENSE[] SEC("license") = "Dual BSD/GPL";

const volatile __u32 target_tgid;

/* Syscall entry time per thread */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);   /* pid_tgid */
	__type(value, __u64); /* entry time, ns */
} syscall_start SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct syscall_stats);
} stats SEC(".maps");

/* Counters per syscall number */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, MAX_SYSCALLS);
	__type(key, __u32);
	__type(value, struct syscall_counters);
} syscalls SEC(".maps");

/* Slow syscalls, read by user space once per second */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 4 * 1024 * 1024);
} slow_syscalls SEC(".maps");

static __always_inline bool is_target(__u64 pid_tgid)
{
	return (pid_tgid >> 32) == target_tgid;
}

static __always_inline struct syscall_stats *this_cpu_stats(void)
{
	__u32 zero = 0;

	return bpf_map_lookup_elem(&stats, &zero);
}

static __always_inline __u32 duration_bucket(__u64 ns)
{
	/* Map ns to a bucket: <10us, <100us, <1ms, <10ms, >=10ms. */
	if (ns < 10 * NSEC_PER_USEC)
		return 0;
	if (ns < 100 * NSEC_PER_USEC)
		return 1;
	if (ns < NSEC_PER_MSEC)
		return 2;
	if (ns < 10 * NSEC_PER_MSEC)
		return 3;
	// >=10ms
	return 4;
}

static __always_inline void count_syscall(__u32 id, __u64 duration_ns,
					  bool failed)
{
	struct syscall_counters *info = bpf_map_lookup_elem(&syscalls, &id);

	if (!info)
		return;

	/* The map is shared by all CPUs, so the updates must be atomic. */
	__sync_fetch_and_add(&info->count, 1);
	__sync_fetch_and_add(&info->total_ns, duration_ns);
	if (failed)
		__sync_fetch_and_add(&info->errors, 1);
}

static __always_inline void report_slow_syscall(void *ctx, __u32 id, __u32 tid,
						__u64 duration_ns)
{
	struct slow_syscall *slow;

	slow = bpf_ringbuf_reserve(&slow_syscalls, sizeof(*slow), 0);
	if (!slow)
		return;

	slow->duration_ns = duration_ns;
	slow->id = id;
	slow->tid = tid;
	slow->stack_size = bpf_get_stack(ctx, slow->stack, sizeof(slow->stack),
					 BPF_F_USER_STACK);
	bpf_ringbuf_submit(slow, 0);
}

SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	/*
	 * If the current thread belongs to target_tgid, store the
	 * entry timestamp (bpf_ktime_get_ns()) in syscall_start, keyed by
	 * pid_tgid. Increment start_failures if the update fails.
	 */
	__u64 pid_tgid = bpf_get_current_pid_tgid();
	__u64 start_ns;

	if (!is_target(pid_tgid))
		return 0;

	start_ns = bpf_ktime_get_ns();
	if (bpf_map_update_elem(&syscall_start, &pid_tgid, &start_ns, BPF_ANY)) {
		struct syscall_stats *s = this_cpu_stats();

		if (s)
			s->start_failures++;
	}

	return 0;
}

SEC("tracepoint/raw_syscalls/sys_exit")
int on_sys_exit(struct trace_event_raw_sys_exit *ctx)
{
	/*
	 * For target threads:
	 *  - look up the entry timestamp; if missing, increment unmatched_exits
	 *  - compute the duration, delete the entry from syscall_start
	 *  - increment the matching duration_hist bucket
	 *  - increment errors if ctx->ret < 0
	 */
	__u64 pid_tgid = bpf_get_current_pid_tgid();
	struct syscall_stats *s;
	__u64 *start_ns;
	__u64 duration_ns;
	__u32 bucket;

	if (!is_target(pid_tgid))
		return 0;

	start_ns = bpf_map_lookup_elem(&syscall_start, &pid_tgid);
	if (!start_ns) {
		s = this_cpu_stats();
		if (s)
			s->unmatched_exits++;
		return 0;
	}

	duration_ns = bpf_ktime_get_ns() - *start_ns;
	bpf_map_delete_elem(&syscall_start, &pid_tgid);

	count_syscall(ctx->id, duration_ns, ctx->ret < 0);
	if (duration_ns >= SLOW_SYSCALL_NS)
		report_slow_syscall(ctx, ctx->id, (__u32)pid_tgid, duration_ns);

	s = this_cpu_stats();
	if (!s)
		return 0;

	bucket = duration_bucket(duration_ns);
	if (bucket >= SYSCALL_HIST_BUCKETS)
		return 0;

	s->duration_hist[bucket]++;
	if (ctx->ret < 0)
		s->errors++;

	return 0;
}

SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
	/* Remove the exiting target thread's entry from syscall_start. */
	__u64 pid_tgid = bpf_get_current_pid_tgid();

	if (!is_target(pid_tgid))
		return 0;

	/* A terminating syscall can leave an entry without a sys_exit. */
	bpf_map_delete_elem(&syscall_start, &pid_tgid);

	return 0;
}
