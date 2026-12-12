# eBPF Market Data Observer - Report

## Setup

| | |
|---|---|
| VM | Ubuntu 26.04.1, kernel 7.0.0-38-generic, 4 vCPUs (AMD Ryzen AI 9 465), 7.3 GiB RAM |
| Data | `./run.sh <workload> <ipc> <role>` for all 18 combinations, one run each, in `results/` |
| Charts | `python3 tools/plot_results.py` |

The two `io-intensive` runs `shm producer` and `unix consumer` were made with the extended observer, which also reports the syscalls by name (see [Better syscall statistics](#bonus-better-syscall-statistics)).
For the other runs, the syscall names in the text come from a separate `strace -c` run of the same binaries.

## Analysis

Totals over each run, as captured by the observer:

| Workload | IPC | Role | Syscalls | <10us | <100us | <1ms | <10ms | >=10ms |
|---|---|---|--:|--:|--:|--:|--:|--:|
| cpu-intensive | shm | consumer | 8 | 5 | 3 | 0 | 0 | 0 |
| cpu-intensive | shm | producer | 7 | 4 | 3 | 0 | 0 | 0 |
| cpu-intensive | unix | consumer | 15 | 3 | 12 | 0 | 0 | 0 |
| cpu-intensive | unix | producer | 15 | 2 | 13 | 0 | 0 | 0 |
| cpu-intensive | net | consumer | 9,976 | 9,922 | 43 | 11 | 0 | 0 |
| cpu-intensive | net | producer | 9,958 | 9,945 | 13 | 0 | 0 | 0 |
| io-intensive | shm | consumer | 29,884 | 15,597 | 4,324 | 9,952 | 11 | 0 |
| io-intensive | shm | producer | 19,858 | 9,988 | 15 | 9,795 | 60 | 0 |
| io-intensive | unix | consumer | 29,864 | 17,000 | 2,924 | 9,920 | 20 | 0 |
| io-intensive | unix | producer | 9,815 | 9,736 | 33 | 0 | 0 | 46 |
| io-intensive | net | consumer | 30,004 | 16,142 | 3,878 | 9,978 | 6 | 0 |
| io-intensive | net | producer | missed | | | | | |
| market-data | all | both | missed | | | | | |

"Missed" means that the process had already finished its work when the observer attached, not that it made no syscalls (see [Limitations](#limitations)).

![Syscalls by workload and IPC](results/plots/ipc_syscall_comparison.png)

### Which IPC mechanism makes the most system calls? Why?

It depends on how the application uses the mechanism, not only on the mechanism:

* **cpu-intensive: `net`**, with about 10,000 syscalls per process, against 15 for `unix` and 8 for `shm`.
  The `net` variant calls `send()` / `recv()` once for each of its 10,000 values.
  The `unix` variant is also a socket, but it passes up to 1024 values to each `writev()` / `readv()`, so 10 calls are enough.
  Batching matters more here than the type of socket.
* **io-intensive: `shm`**, with about 5.0 syscalls per message (29,884 + 19,858 for 10,000 messages), against 4.0 for `unix` (29,864 + 9,815).
  `net` should match `unix`: its consumer made the same calls, and `strace` counted 10,000 `sendto()` in its producer.
* **market-data: the sockets**, according to `strace`, since the observer missed these runs.
  For 100 messages, the `unix` and `net` processes made 139-149 syscalls each, of which about 100 were `sendto()` or `recvfrom()`.
  The `shm` processes made 40-45, all of them outside the message loop: no `futex()` at all.

### Why does the `shm` variant behave differently from the socket ones?

With sockets, every message is copied into the kernel and out again, so it costs at least one syscall on each side unless messages are batched.
With shared memory, the data is never passed through the kernel.
The kernel is needed only for **synchronization**: a `pthread` mutex or condition variable stays in user space until a thread has to sleep or to wake another one, and only then calls `futex()`.

The three workloads show three different outcomes:

* **market-data/shm: no waiting.** All 100 messages fit in the 100-slot ring, so the producer never blocks. By the time the consumer starts, the data is there.
* **cpu-intensive/shm: busy waiting.** The consumer never sleeps. When there is no data it locks, checks and unlocks again. It made 8 syscalls in 37 seconds, but kept a CPU busy the whole time. A low syscall count does not mean an efficient program.
* **io-intensive/shm: constant waiting.** The consumer is slowed down by `fsync()`, so the 100-slot ring fills up and the producer has to sleep for almost every message. This is visible in the producer histogram: 9,795 calls between 100us and 1ms (waiting for a free slot) and 9,988 under 10us (mostly waking the consumer). The per-syscall counters confirm it: 19,765 of its 19,858 calls are `futex()`.

The `unix` producer faces the same slow consumer but has a larger buffer, in the kernel.
It blocks rarely and for longer: only 46 calls, all over 10ms.
The `net` producer did not block long enough to be seen at all. All its messages most likely fit in the TCP buffers.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

![Duration histograms](results/plots/duration_histograms.png)

* **cpu-intensive** has almost only fast calls. For the `net` consumer, 99.5% are under 10us: the computation between two `recv()` calls is long enough for the next value to be already in the socket buffer. The time is spent in user space, where this histogram cannot see it.
* **io-intensive** has two groups in every consumer, whatever the IPC. Two thirds of the calls are under 100us, and one third (about 9,960 of 30,000, one per message) are over 100us. The second group is `fsync()`, which waits for the disk after every message; `strace` counted 10,001 calls.

The three io-intensive consumers also run at the same speed, about 7,200 syscalls/s or 2,400 messages/s.
The disk is the bottleneck, so changing the IPC mechanism would not make this workload faster.

![Consumer syscalls over time](results/plots/metrics_over_time.png)

### Limitations

* **Short processes are missed.** `run.sh` attaches the observer after the target has started. `market-data` sends only 100 messages and the `io-intensive/net` producer fills the socket buffers at once, so both finish first. The first calls of the other runs are lost for the same reason.
* **A syscall already in progress is not measured.** The `cpu-intensive/unix` consumer was blocked in `readv()` when the observer attached. Its wait of several seconds shows up as one `unmatched_exits`, not in the `>=10ms` bucket.
* **The cpu-intensive variants do different amounts of work.** `shm` processes 50,000 values with 5,000 Collatz runs each, the sockets 10,000 values with 3,000 runs. Their run times must not be compared directly.
* **`syscall_errors` is not always a failure.** The single error in most runs is consistent with `printf()` checking whether `/dev/null` is a terminal.
* **One run per combination**, so small differences, such as 29,884 against 29,864, are not significant.

## Bonus: better syscall statistics

**What it does.** The observer adds two fields to every JSON line:

* `syscalls`: calls, errors and total time for each syscall, by name;
* `slowest`: the 5 slowest calls of the interval, each with the user-space stack that made it.

**How it works:**

* The BPF map `syscalls` is an array indexed by syscall number. `sys_exit` updates it, and user space prints the difference from the previous second.
* Calls of at least 100us are sent to user space through a ring buffer, with the stack captured by `bpf_get_stack()`. Once per second, `main.c` reads the buffer and keeps the 5 slowest.
* Stack addresses are printed as `file+0xoffset`, using `/proc/PID/maps`. This file is used only to translate addresses; all the metrics come from eBPF.

**How it was measured.** With `./run.sh io-intensive unix consumer` and `./run.sh io-intensive shm producer`.
One second of the consumer, with only the first of the 5 slowest calls:

```text
"syscalls": {"write": {"count": 2437, "errors": 0, "total_us": 28607},
              "recvfrom": {"count": 2421, "errors": 0, "total_us": 4971},
              "fsync": {"count": 2421, "errors": 0, "total_us": 959442}},
"slowest": [{"syscall": "fsync", "tid": 82531, "duration_us": 2896,
             "stack": ["libc.so.6+0xa03e6", "libc.so.6+0x12c462",
                       "io-unix-consumer+0x2ac9", "libc.so.6+0x2a601", "libc.so.6+0x2a718", "io-unix-consumer+0x1e65"]}, ...]
```

Totals over the whole runs:

| Process | Syscall | Calls | Total time | Average |
|---|---|--:|--:|--:|
| unix consumer | `fsync` | 9,933 | 3.72 s | 375 us |
| unix consumer | `write` | 9,997 | 0.10 s | 10 us |
| unix consumer | `recvfrom` | 9,932 | 0.02 s | 2 us |
| shm producer | `futex` | 19,765 | 3.82 s | 193 us |
| shm producer | all others | 93 | < 0.001 s | 3 us |

**What it shows:**

* **The counters are consistent.** Added up by name, the calls give exactly `syscall_count`: 29,864 and 19,858.
* **The count alone is misleading.** In the consumer, `fsync`, `write` and `recvfrom` are called equally often, but `fsync` takes 97% of the syscall time. The disk is what limits this program, not the socket.
* **The `shm` producer spends its time waiting.** Almost all of its syscall time is in `futex`, waiting for the consumer to free a slot.
* **The stacks lead to the code.** `addr2line -f` translates `io-unix-consumer+0x2ac9` to `main`, which calls `fsync()` after every message. All the calls listed in `slowest` during a run have the same stack, so they come from a single place in the code.

**Limits.** Calls under 100us never appear in `slowest`. After the process exits, its addresses can no longer be translated, so the last sample shows them as plain numbers. The programs are built without debug information, so `addr2line` gives the function but not the line. Stacks are limited to 8 frames.

## Bonus: plotting script

**What it does.** `tools/plot_results.py` reads the 18 JSON files written by `run.sh` and draws the three charts of the [Analysis](#analysis) section:

| Chart | Shows |
|---|---|
| `ipc_syscall_comparison.png` | total syscalls of each process |
| `duration_histograms.png` | share of the syscalls in each duration bucket |
| `metrics_over_time.png` | syscalls per second of the consumers |

**How to run it**, from the project directory:

```console
$ sudo apt install python3-matplotlib
$ python3 tools/plot_results.py
wrote ipc_syscall_comparison.png
wrote duration_histograms.png
wrote metrics_over_time.png
```

Runs in which the observer captured nothing are marked "missed", so that they are not read as zero syscalls.
