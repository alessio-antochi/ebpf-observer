/* Types shared by observer.bpf.c and main.c. */
#ifndef OBSERVER_H
#define OBSERVER_H

/* <10us, <100us, <1ms, <10ms, >=10ms */
#define SYSCALL_HIST_BUCKETS 5

struct syscall_stats {
	/* Completed syscalls, bucketed by duration. */
	__u64 duration_hist[SYSCALL_HIST_BUCKETS];
	/* Negative return values. */
	__u64 errors;
	/* Exits without a recorded entry. */
	__u64 unmatched_exits;
	/* Entry timestamps that could not be stored. */
	__u64 start_failures;
};

/* Syscall numbers are used as array indexes. */
#define MAX_SYSCALLS 512

/* Syscalls at least this long are sent to user space with their stack. */
#define SLOW_SYSCALL_NS 100000ULL
#define MAX_STACK_DEPTH 8

/* Counters for one syscall number. */
struct syscall_counters {
	__u64 count;
	__u64 errors;
	__u64 total_ns;
};

struct slow_syscall {
	__u64 duration_ns;
	__u32 id;
	__u32 tid;
	/* Bytes written in stack, negative on error. */
	__s64 stack_size;
	__u64 stack[MAX_STACK_DEPTH];
};

#endif /* OBSERVER_H */
