#!/usr/bin/env python3
"""Draw the charts used in REPORT.md.

Usage: python3 tools/plot_results.py      (from the project directory)

Input:  results/<workload>-<ipc>-<role>.json   (from run.sh)
        results/strace/*.txt                   (from strace-short.sh)
Output: results/plots/*.png
"""
import json
import os

import matplotlib.pyplot as plt

WORKLOADS = ["market-data", "cpu-intensive", "io-intensive"]
IPCS = ["shm", "unix", "net"]
ROLES = ["consumer", "producer"]
BUCKETS = ["<10us", "<100us", "<1ms", "<10ms", ">=10ms"]
BLUES = ["#84b9f3", "#519ced", "#2370cd", "#1757ac", "#0e3d7e"]


def load(workload, ipc, role):
    """Read one results file: a list with one sample (dict) per second."""
    with open(f"results/{workload}-{ipc}-{role}.json") as f:
        return [json.loads(line) for line in f]


def total_per_bucket(samples):
    """Add up the histograms of all samples: 5 numbers, one per bucket."""
    totals = [0] * len(BUCKETS)
    for sample in samples:
        for b in range(len(BUCKETS)):
            totals[b] += sample["syscall_duration_histogram"][b]
    return totals


def strace_total(workload, ipc, role):
    """Read the number of calls from the last line of strace -c."""
    with open(f"results/strace/{workload}-{ipc}-{role}.txt") as f:
        last_line = f.readlines()[-1]
    return int(last_line.split()[3])


def save(name):
    plt.tight_layout()
    plt.savefig(f"results/plots/{name}", dpi=150)
    plt.close()
    print("wrote", name)


def plot_totals():
    """How many syscalls did each process make?"""
    _, axes = plt.subplots(1, 2, figsize=(12, 4.5))
    for ax, role in zip(axes, ROLES):
        for i, ipc in enumerate(IPCS):
            totals = []
            labels = []
            for w in WORKLOADS:
                total = sum(total_per_bucket(load(w, ipc, role)))
                label = str(total)
                if total == 0:  # ended before the observer attached
                    total = strace_total(w, ipc, role)
                    label = f"{total}*"
                totals.append(total)
                labels.append(label)
            # Three bars per workload, next to each other.
            positions = [x + i * 0.27 for x in range(len(WORKLOADS))]
            bars = ax.bar(positions, totals, width=0.25, label=ipc)
            ax.bar_label(bars, labels, fontsize=8)
        ax.set_yscale("log")
        ax.set_ylim(1, 200000)
        ax.set_xlabel("* counted with strace")
        ax.set_xticks([x + 0.27 for x in range(len(WORKLOADS))], WORKLOADS)
        ax.set_title(f"Total syscalls: {role} (log scale)")
        ax.legend()
    save("ipc_syscall_comparison.png")


def plot_histograms():
    """What share of the syscalls falls in each duration bucket?"""
    _, axes = plt.subplots(1, 2, figsize=(12, 4.5))
    for ax, workload in zip(axes, ["cpu-intensive", "io-intensive"]):
        for role in ROLES:
            for ipc in IPCS:
                totals = total_per_bucket(load(workload, ipc, role))
                if sum(totals) == 0:
                    continue  # strace -c does not give durations
                name = f"{ipc} {role}"
                left = 0  # each bucket starts where the previous one ended
                for b in range(len(BUCKETS)):
                    percent = 100 * totals[b] / sum(totals)
                    ax.barh(name, percent, left=left, color=BLUES[b])
                    left += percent
        ax.invert_yaxis()  # first bar at the top
        ax.set_xlim(0, 100)
        ax.set_xlabel("% of syscalls")
        ax.set_title(workload)
    # One colored square per bucket.
    squares = [plt.Rectangle((0, 0), 1, 1, color=c) for c in BLUES]
    axes[0].legend(squares, BUCKETS, ncols=5, loc="upper center",
                   bbox_to_anchor=(0.5, -0.15))
    save("duration_histograms.png")


def plot_over_time():
    """How many syscalls per second did the consumers make?"""
    _, axes = plt.subplots(1, 2, figsize=(12, 4))
    for ax, workload in zip(axes, ["cpu-intensive", "io-intensive"]):
        for ipc in IPCS:
            counts = [s["syscall_count"]
                      for s in load(workload, ipc, "consumer")]
            seconds = range(1, len(counts) + 1)
            ax.plot(seconds, counts, marker="o", label=ipc)
        ax.set_xlabel("seconds since the observer attached")
        ax.set_ylabel("syscalls per second")
        ax.set_title(f"{workload}: consumer")
        ax.legend()
    save("metrics_over_time.png")


def plot_syscall_time():
    """In which syscalls do the io-intensive processes spend their time?"""
    names = ["fsync", "futex", "sendto", "write", "recvfrom"]
    _, ax = plt.subplots(figsize=(10, 4))
    bars = []
    lefts = []  # where the next piece of each bar starts
    times = {name: [] for name in names}
    for role in ROLES:
        for ipc in IPCS:
            samples = load("io-intensive", ipc, role)
            if sum(total_per_bucket(samples)) == 0:
                continue  # ended before the observer attached
            bars.append(f"{ipc} {role}")
            lefts.append(0)
            for name in names:
                total_us = sum(s["syscalls"][name]["total_us"]
                               for s in samples if name in s["syscalls"])
                times[name].append(total_us / 1000000)
    for name in names:
        ax.barh(bars, times[name], left=lefts, label=name)
        lefts = [left + t for left, t in zip(lefts, times[name])]
    ax.invert_yaxis()  # first bar at the top
    ax.set_xlabel("seconds spent in syscalls")
    ax.set_title("io-intensive: time spent in each type of syscall")
    ax.legend(ncols=5, loc="upper center", bbox_to_anchor=(0.5, -0.15))
    save("syscall_time.png")


os.makedirs("results/plots", exist_ok=True)
plot_totals()
plot_histograms()
plot_over_time()
plot_syscall_time()
