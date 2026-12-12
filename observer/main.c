#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "observer.h"
#include "observer.skel.h"

#define SAMPLE_INTERVAL_SEC 1
#define TOP_N 5

/* Names for the syscalls we expect; the others are printed as numbers. */
static const char *const syscall_names[MAX_SYSCALLS] = {
	[SYS_read] = "read",
	[SYS_write] = "write",
	[SYS_readv] = "readv",
	[SYS_writev] = "writev",
	[SYS_pread64] = "pread64",
	[SYS_openat] = "openat",
	[SYS_close] = "close",
	[SYS_fstat] = "fstat",
	[SYS_ioctl] = "ioctl",
	[SYS_fsync] = "fsync",
	[SYS_ftruncate] = "ftruncate",
	[SYS_unlinkat] = "unlinkat",
	[SYS_mmap] = "mmap",
	[SYS_munmap] = "munmap",
	[SYS_mprotect] = "mprotect",
	[SYS_brk] = "brk",
	[SYS_futex] = "futex",
	[SYS_nanosleep] = "nanosleep",
	[SYS_clock_nanosleep] = "clock_nanosleep",
	[SYS_socket] = "socket",
	[SYS_bind] = "bind",
	[SYS_listen] = "listen",
	[SYS_accept] = "accept",
	[SYS_connect] = "connect",
	[SYS_sendto] = "sendto",
	[SYS_recvfrom] = "recvfrom",
	[SYS_shutdown] = "shutdown",
#ifdef SYS_unlink /* not available on arm64 */
	[SYS_unlink] = "unlink",
#endif
};

/* The slowest syscalls of the current interval, slowest first. */
static struct slow_syscall slowest[TOP_N];
static int nr_slowest;

static volatile sig_atomic_t stopping;

static void on_signal(int sign)
{
	(void)sign;
	stopping = 1;
}

static int parse_pid(const char *str, pid_t *pid)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(str, &end, 10);
	if (errno || end == str || *end || val <= 0 || val > INT_MAX)
		return -1;

	*pid = (pid_t)val;
	return 0;
}

static void stats_add(struct syscall_stats *dst,
			  const struct syscall_stats *src)
{
	int b;

	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		dst->duration_hist[b] += src->duration_hist[b];

	dst->errors += src->errors;
	dst->unmatched_exits += src->unmatched_exits;
	dst->start_failures += src->start_failures;
}

static void stats_sub(struct syscall_stats *dst,
			  const struct syscall_stats *src)
{
	/*dst -= src, field by field (see stats_add()). */
	int b;
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		dst->duration_hist[b] -= src->duration_hist[b];

	dst->errors -= src->errors;
	dst->unmatched_exits -= src->unmatched_exits;
	dst->start_failures -= src->start_failures;
}

static int read_totals(const struct bpf_map *map, struct syscall_stats *percpu,
			   int ncpus, struct syscall_stats *total)
{
	__u32 zero = 0;
	int cpu;
	int err;

	/*
	 * stats is a PERCPU_ARRAY. Read key 0 into percpu (one entry
	 * per CPU) with bpf_map__lookup_elem() and sum all entries into total.
	 */
	err = bpf_map__lookup_elem(map, &zero, sizeof(zero), percpu,
				   sizeof(*percpu) * ncpus, 0);
	if (err)
		return err;

	memset(total, 0, sizeof(*total));
	for (cpu = 0; cpu < ncpus; cpu++)
		stats_add(total, &percpu[cpu]);

	return 0;
}

/* Called for each entry in the ring buffer; keeps only the TOP_N slowest. */
static int on_slow_syscall(void *ctx, void *data, size_t size)
{
	const struct slow_syscall *slow = data;
	int i;

	(void)ctx;
	(void)size;

	if (nr_slowest < TOP_N)
		nr_slowest++;
	else if (slow->duration_ns <= slowest[TOP_N - 1].duration_ns)
		return 0;

	/* Insert in order, shifting the faster ones to the right. */
	for (i = nr_slowest - 1; i > 0; i--) {
		if (slowest[i - 1].duration_ns >= slow->duration_ns)
			break;
		slowest[i] = slowest[i - 1];
	}
	slowest[i] = *slow;
	return 0;
}

static void print_syscall_name(__u32 id)
{
	if (id < MAX_SYSCALLS && syscall_names[id])
		printf("\"%s\"", syscall_names[id]);
	else
		printf("\"syscall_%u\"", id);
}

/* Print what each syscall did since the previous call of this function. */
static int print_syscalls(const struct bpf_map *map)
{
	static struct syscall_counters prev[MAX_SYSCALLS];
	struct syscall_counters cur;
	const char *sep = "";
	__u64 count;
	__u32 id;
	int err;

	printf(",\"syscalls\":{");
	for (id = 0; id < MAX_SYSCALLS; id++) {
		err = bpf_map__lookup_elem(map, &id, sizeof(id), &cur,
					   sizeof(cur), 0);
		if (err)
			return err;

		count = cur.count - prev[id].count;
		if (!count)
			continue;

		printf("%s", sep);
		print_syscall_name(id);
		printf(":{\"count\":%llu,\"errors\":%llu,\"total_us\":%llu}",
		       (unsigned long long)count,
		       (unsigned long long)(cur.errors - prev[id].errors),
		       (unsigned long long)(cur.total_ns - prev[id].total_ns) /
			       1000);
		prev[id] = cur;
		sep = ",";
	}
	printf("}");
	return 0;
}

/*
 * Print an address as "file+0xoffset", which addr2line can translate to a
 * source line. Print the plain address if the process is already gone.
 */
static void print_frame(pid_t pid, unsigned long long addr)
{
	unsigned long long start, end, base = 0;
	char line[512], file[256], prev_file[256] = "";
	const char *name;
	FILE *maps;

	snprintf(line, sizeof(line), "/proc/%d/maps", pid);
	maps = fopen(line, "r");
	while (maps && fgets(line, sizeof(line), maps)) {
		if (sscanf(line, "%llx-%llx %*s %*s %*s %*s %255s", &start,
			   &end, file) != 3)
			continue;
		/* A file is mapped in several pieces; base is the first one. */
		if (strcmp(file, prev_file)) {
			base = start;
			strcpy(prev_file, file);
		}
		if (addr >= start && addr < end) {
			name = strrchr(file, '/');
			printf("\"%s+0x%llx\"", name ? name + 1 : file,
			       addr - base);
			fclose(maps);
			return;
		}
	}
	if (maps)
		fclose(maps);
	printf("\"0x%llx\"", addr);
}

static void print_slowest(pid_t pid)
{
	const struct slow_syscall *slow;
	int i, j;

	printf(",\"slowest\":[");
	for (i = 0; i < nr_slowest; i++) {
		slow = &slowest[i];
		printf("%s{\"syscall\":", i ? "," : "");
		print_syscall_name(slow->id);
		printf(",\"tid\":%u,\"duration_us\":%llu,\"stack\":[", slow->tid,
		       (unsigned long long)slow->duration_ns / 1000);
		for (j = 0; j < slow->stack_size / (int)sizeof(__u64); j++) {
			printf("%s", j ? "," : "");
			print_frame(pid, slow->stack[j]);
		}
		printf("]}");
	}
	printf("]");
	nr_slowest = 0;
}

static void print_sample(pid_t pid, const struct syscall_stats *s)
{
	unsigned long long calls = 0;
	int b;

	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		calls += s->duration_hist[b];

	printf("{\"timestamp\":%lld,\"pid\":%d", (long long)time(NULL), pid);
	printf(",\"syscall_count\":%llu", calls);
	printf(",\"syscall_errors\":%llu", (unsigned long long)s->errors);
	printf(",\"unmatched_exits\":%llu",
		   (unsigned long long)s->unmatched_exits);
	printf(",\"start_failures\":%llu",
		   (unsigned long long)s->start_failures);
	printf(",\"syscall_duration_histogram\":[");
	for (b = 0; b < SYSCALL_HIST_BUCKETS; b++)
		printf("%s%llu", b ? "," : "",
			   (unsigned long long)s->duration_hist[b]);
	printf("]");
}

int main(int argc, char **argv)
{
	struct syscall_stats prev = {0}, cur, delta;
	struct syscall_stats *percpu = NULL;
	struct observer_bpf *skel = NULL;
	struct ring_buffer *slow_syscalls = NULL;
	int ret = 1;
	int ncpus;
	pid_t pid;
	int err;

	if (argc != 2 || parse_pid(argv[1], &pid)) {
		fprintf(stderr, "Usage: %s PID\n", argv[0]);
		return 1;
	}

	ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0) {
		fprintf(stderr, "Cannot determine CPU count: %s\n",
			strerror(-ncpus));
		return 1;
	}

	percpu = calloc(ncpus, sizeof(*percpu));
	if (!percpu) {
		perror("calloc");
		goto out;
	}

	skel = observer_bpf__open();
	if (!skel) {
		fprintf(stderr, "Failed to open BPF object\n");
		goto out;
	}
	skel->rodata->target_tgid = pid;

	err = observer_bpf__load(skel);
	if (!err)
		err = observer_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "Failed to load/attach BPF programs: %s\n",
			strerror(-err));
		goto out;
	}

	slow_syscalls = ring_buffer__new(bpf_map__fd(skel->maps.slow_syscalls),
					 on_slow_syscall, NULL, NULL);
	if (!slow_syscalls) {
		perror("ring_buffer__new");
		goto out;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "Watching PID %d; Ctrl-C to stop.\n", pid);

	while (!stopping) {
		sleep(SAMPLE_INTERVAL_SEC);
		if (stopping)
			break; /* don't emit a partial interval */

		err = read_totals(skel->maps.stats, percpu, ncpus, &cur);
		if (err) {
			fprintf(stderr, "Failed to read stats: %s\n",
				strerror(-err));
			goto out;
		}
		delta = cur;
		stats_sub(&delta, &prev);
		prev = cur;
		print_sample(pid, &delta);

		err = print_syscalls(skel->maps.syscalls);
		if (err) {
			fprintf(stderr, "Failed to read syscalls: %s\n",
				strerror(-err));
			goto out;
		}
		ring_buffer__consume(slow_syscalls);
		print_slowest(pid);
		printf("}\n");
		fflush(stdout);
	}
	ret = 0;

out:
	ring_buffer__free(slow_syscalls);
	observer_bpf__destroy(skel);
	free(percpu);
	return ret;
}
