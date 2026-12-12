# eBPF Market Data Observer - Report

The observer attaches to a running process and prints, every second, how many syscalls it made and how long they took.
We used it to compare three workloads, each with three IPC mechanisms: shared memory (`shm`), UNIX sockets (`unix`) and TCP sockets (`net`).

## Setup

| | |
|---|---|
| CPU | AMD Ryzen AI 9 465, 4 cores given to the VM |
| RAM | 7.3 GiB |
| System | Ubuntu 26.04.1, kernel 7.0.0-38-generic |
| Data | one run for each of the 18 combinations, in `report-results/` |

## How the observer works

* **Duration of a syscall:** at `sys_enter` we save the time, at `sys_exit` we subtract it from the current time. The key is `pid_tgid`, so each thread has its own start time.
* **Counters:** they are in a per-CPU map, so the CPUs do not have to wait for each other. `main.c` adds up the values of all the CPUs once per second.
* **Values per second:** the counters in the kernel only grow, so `main.c` prints the difference from the previous second.
* **Cleanup:** syscalls like `exit()` never return. When a thread ends, we delete its start time, so that the map does not fill up.

## Results

Total syscalls of each process, and how long they took:

| Workload | IPC | Role | Syscalls | <10us | <100us | <1ms | <10ms | >=10ms |
|---|---|---|--:|--:|--:|--:|--:|--:|
| market-data | shm | consumer | 40* | - | - | - | - | - |
| market-data | shm | producer | 45* | - | - | - | - | - |
| market-data | unix | consumer | 139* | - | - | - | - | - |
| market-data | unix | producer | 149* | - | - | - | - | - |
| market-data | net | consumer | 139* | - | - | - | - | - |
| market-data | net | producer | 148* | - | - | - | - | - |
| cpu-intensive | shm | consumer | 8 | 4 | 4 | 0 | 0 | 0 |
| cpu-intensive | shm | producer | 7 | 4 | 3 | 0 | 0 | 0 |
| cpu-intensive | unix | consumer | 15 | 4 | 11 | 0 | 0 | 0 |
| cpu-intensive | unix | producer | 15 | 2 | 12 | 1 | 0 | 0 |
| cpu-intensive | net | consumer | 9,979 | 9,945 | 33 | 1 | 0 | 0 |
| cpu-intensive | net | producer | 9,968 | 9,957 | 11 | 0 | 0 | 0 |
| io-intensive | shm | consumer | 29,864 | 15,913 | 3,988 | 9,960 | 3 | 0 |
| io-intensive | shm | producer | 19,808 | 9,936 | 18 | 9,848 | 6 | 0 |
| io-intensive | unix | consumer | 29,987 | 17,171 | 2,842 | 9,965 | 9 | 0 |
| io-intensive | unix | producer | 9,814 | 9,744 | 24 | 0 | 0 | 46 |
| io-intensive | net | consumer | 29,967 | 16,927 | 3,073 | 9,962 | 5 | 0 |
| io-intensive | net | producer | 10,136* | - | - | - | - | - |

\* Counted with `strace -c`. These processes finish before the observer attaches, so it reports 0 for them.
`strace` starts the program itself, so it also counts the startup (about 40 syscalls), but it does not give a histogram.

![Total syscalls](report-results/plots/ipc_syscall_comparison.png)

### Which IPC mechanism makes the most system calls? Why?

It depends on how the program uses it:

* **market-data: the sockets.** They need one `send` and one `recv` for each of the 100 messages. `shm` makes only the startup syscalls.
* **cpu-intensive: `net`**, with almost 10,000 syscalls, one per value. `unix` is also a socket, but it sends up to 1024 values at once with `writev()`, so it needs only 15.
* **io-intensive: `shm`**, with 5 syscalls per message, against 4 for the sockets. The extra ones are `futex()` calls, used for waiting.

### Why does the `shm` variant behave differently from the socket ones?

With sockets, the data goes through the kernel, so sending and receiving are syscalls.
With shared memory, the data is written directly in memory, and the kernel is needed only when a process has to wait (`futex`):

* In **market-data** nobody waits, because all the messages fit in the buffer.
* In **cpu-intensive** the consumer checks for data in a loop, without sleeping. It makes only 8 syscalls in over 40 seconds, but it keeps a CPU busy all the time. Few syscalls do not mean an efficient program.
* In **io-intensive** the consumer is slow, so the buffer is full and the producer sleeps at almost every message. These are the 9,848 calls between 100us and 1ms.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

![Duration histograms](report-results/plots/duration_histograms.png)

* **cpu-intensive:** the calls are short. For the `net` consumer, 99.7% take less than 10us. The time is spent on computation, not in the kernel.
* **io-intensive:** one third of the consumer's calls take more than 100us. They are `fsync()` calls, one per message, which wait for the disk.

The three io-intensive consumers run at the same speed, because the disk is the limit, not the IPC mechanism:

![Syscalls per second](report-results/plots/metrics_over_time.png)

## Bonus: better syscall statistics

We added two fields to the output of the observer:

* **`syscalls`**: number of calls, errors and total time for each type of syscall. The kernel counts them in an array indexed by the syscall number.
* **`slowest`**: the 5 slowest calls of each second, with their stack trace. The kernel sends every call of at least 100us through a ring buffer, with the stack from `bpf_get_stack()`, and `main.c` keeps the slowest 5.

One second of the io-intensive `unix` consumer (`./run.sh io-intensive unix consumer`), showing only the slowest call:

```text
"syscalls": {"write":    {"count": 2559, "errors": 0, "total_us": 27757},
             "recvfrom": {"count": 2543, "errors": 0, "total_us": 5096},
             "fsync":    {"count": 2543, "errors": 0, "total_us": 960347}}
"slowest": [{"syscall": "fsync", "tid": 91432, "duration_us": 2161,
             "stack": ["libc.so.6+0xa03e6", "libc.so.6+0x12c462",
                       "io-unix-consumer+0x2ac9", ...]}, ...]
```

**What it shows:** the three syscalls are called equally often, but `fsync` takes 97% of the syscall time.
The stack shows where it comes from: `addr2line -f -e bazel-bin/io-intensive/io-unix-consumer 0x2ac9` prints `main`.

The chart shows the same thing for all the io-intensive processes measured by the observer:

![Time spent in each type of syscall](report-results/plots/syscall_time.png)

* The **consumers** spend almost all their syscall time in `fsync`, whatever the IPC mechanism.
* The **producers** spend it waiting for the consumer: in `futex` for `shm`, and in `sendto` for `unix`, when the socket buffer is full.

**Limits:** the stack has at most 8 addresses. If the process has already ended, they are printed as plain numbers, because we need `/proc/PID/maps` to translate them.

## Bonus: plotting script

`tools/plot_results.py` reads the files in `results/` and draws the four charts in this report.

## Limitations

* The observer attaches after the process has started, so it misses the first syscalls.
* A syscall already in progress when it attaches is counted only in `unmatched_exits`. This is why the long wait of the cpu-intensive `unix` consumer is not in its histogram.
* The cpu-intensive variants do not do the same amount of work (50,000 values for `shm`, 10,000 for the sockets), so their run times cannot be compared.

## How to build and run

Make sure that everything from the Setup section of [README.md](README.md) is installed, plus `strace` and `python3-matplotlib`. Then run:

```console
./run-all.sh
```

The script builds the project, asks for the `sudo` password (needed to load eBPF programs), runs the 18 combinations with the observer, counts the short processes with `tools/strace-short.sh` and draws the charts. It takes about 5 minutes.

The output is in `results/*.json`, `results/strace/` and `results/plots/`.

To build only, or to run a single combination:

```console
bazel build //...
./run.sh io-intensive unix consumer
```

The scripts overwrite `results/`. The files used in this report are kept separately, in `report-results/`.
