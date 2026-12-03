#!/usr/bin/env python3
"""
Generate publication-grade SVG benchmark and architecture figures for SG-TopK.
Saves SVGs into doc/images/ and PNG previews into /tmp/ for visual verification.
"""

from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as patches
import numpy as np

REPO_ROOT = Path(__file__).resolve().parent.parent
IMG_DIR = REPO_ROOT / "doc" / "images"
IMG_DIR.mkdir(parents=True, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 10,
    "axes.titlesize": 11.5,
    "axes.titleweight": "bold",
    "axes.labelsize": 10,
    "axes.edgecolor": "#cbd5e1",
    "axes.linewidth": 0.9,
    "xtick.labelsize": 9,
    "ytick.labelsize": 9,
    "legend.fontsize": 9,
    "figure.facecolor": "#ffffff",
    "axes.facecolor": "#f8fafc",
    "svg.fonttype": "none",
})

C_SG = "#16a34a"    # Green: SG-TopK
C_M10 = "#2563eb"   # Blue: M10 (CC-16b4)
C_M1 = "#64748b"    # Slate: M1 (CC Heap-Blob)
C_H10 = "#dc2626"   # Red: H10 (HK d=7)


def save_both(fig, stem):
    svg_path = IMG_DIR / f"{stem}.svg"
    png_path = Path("/tmp") / f"{stem}.png"
    fig.savefig(svg_path, format="svg", bbox_inches="tight", facecolor="#ffffff")
    fig.savefig(png_path, format="png", dpi=150, bbox_inches="tight", facecolor="#ffffff")
    plt.close(fig)
    print(f"Generated {svg_path.name}")


def plot_fig1_architecture():
    fig, ax = plt.subplots(figsize=(13.0, 5.5))
    ax.set_xlim(0, 114)
    ax.set_ylim(0, 53)
    ax.axis("off")

    ax.text(57, 50.4, "SG-TopK Architecture: Hot-Heap Guard + Four-Segment RocksDB Layout",
            ha="center", va="center", fontsize=13, fontweight="bold", color="#0f172a")
    ax.text(57, 47.3, "Eliminates hot-path bucket writes, 21 KiB full-heap rewrites, and ~85-95% of cold mouse WAL traffic",
            ha="center", va="center", fontsize=9.5, color="#475569")

    def box(x, y, w, h, title, lines, fc="#ffffff", ec="#334155", tc="#0f172a", lw=1.4):
        rect = patches.FancyBboxPatch((x, y), w, h, boxstyle="round,pad=0.6,rounding_size=1.2",
                                      facecolor=fc, edgecolor=ec, linewidth=lw)
        ax.add_patch(rect)
        ax.text(x + w / 2, y + h - 2.3, title, ha="center", va="center",
                fontsize=9.4, fontweight="bold", color=tc)
        for idx, ln in enumerate(lines):
            ax.text(x + w / 2, y + h - 5.5 - idx * 2.65, ln, ha="center", va="center",
                    fontsize=8.3, color="#334155")

    # Incoming command box
    box(1.2, 24.0, 18.8, 15.0, "TOPK.ADD / INCRBY",
        ["SipHash-2-4(item, seed)", "64-bit non-zero fp64", "Per-command PageCache"],
        fc="#f1f5f9", ec="#475569")

    # Hot Directory 'D'
    box(33.0, 26.2, 27.0, 16.3, "Subkey 'D': Hot Directory",
        ["[occ:4B][min_slot:4B][min_cnt:4B]", "+ fp64[0..span-1] (compact prefix)",
         "Rewritten ONLY on eviction or", "when min_slot itself increments"],
        fc="#ecfdf5", ec=C_SG, tc="#14532d", lw=1.7)

    # Hot Counter Pages 'H'
    box(68.0, 29.3, 44.5, 13.2, "Subkey 'H'+BE32(hp): Hot Counter Pages (512 B)",
        ["128 x uint32_t exact counters per page (k=100 -> 400 B)",
         "Hot hit (~50-75% Zipf): writes ONLY 1 512 B 'H' page",
         "Zero 'B' sketch reads/writes and zero 'V' item reads"],
        fc="#dcfce7", ec=C_SG, tc="#14532d", lw=1.7)

    # Cold Sketch Pages 'B'
    box(25.0, 3.5, 43.5, 17.0, "Subkey 'B'+BE32(bp): Cold 7-Slot Sketch (512 B)",
        ["16 x 32 B buckets; 1 hash -> 1 page Get (no Kickout)",
         "32 B = [fp16 x 7: 14B][cnt16 x 5: 10B][cnt32 x 2: 8B]",
         "Full-bucket miss: pow(decay, min_cnt) check",
         "No decay (~85-95% mice) -> 0 dirty bytes, 0 WAL!"],
        fc="#eff6ff", ec=C_M10, tc="#1e3a8a", lw=1.6)

    # Cold Raw Values 'V'
    box(79.0, 3.5, 33.5, 17.0, "Subkey 'V'+BE32(slot): Raw Strings",
        ["At most k records (slot_id == item_idx)",
         "Untouched on counter increments & QUERY",
         "Written ONLY on Top-k promotion/swap",
         "Read ONLY on eviction reply or TOPK.LIST"],
        fc="#f8fafc", ec="#64748b", tc="#334155", lw=1.4)

    # Arrows
    arrow_kw = dict(arrowstyle="-|>,head_width=0.45,head_length=0.7", lw=1.5, color="#334155")
    ax.annotate("", xy=(32.0, 33.0), xytext=(21.0, 32.0), arrowprops=arrow_kw)
    ax.text(26.5, 34.8, "1. Check 'D'", ha="center", fontsize=8.0, fontweight="bold", color="#0f172a")

    ax.annotate("", xy=(67.0, 35.8), xytext=(61.0, 35.8),
                arrowprops=dict(arrowstyle="-|>,head_width=0.45,head_length=0.7", lw=1.6, color=C_SG))
    ax.text(64.0, 38.0, "Hit!", ha="center", fontsize=8.5, fontweight="bold", color=C_SG)

    ax.annotate("", xy=(46.5, 21.3), xytext=(46.5, 25.4),
                arrowprops=dict(arrowstyle="-|>,head_width=0.45,head_length=0.7", lw=1.5, color=C_M10))
    ax.text(53.2, 23.3, "Miss (occ == k)", ha="center", fontsize=8.3, fontweight="bold", color=C_M10)

    ax.annotate("", xy=(78.0, 11.8), xytext=(69.5, 11.8),
                arrowprops=dict(arrowstyle="<->,head_width=0.4,head_length=0.6", lw=1.5, color="#475569"))
    ax.text(73.75, 14.8, "Guarded\nSwap", ha="center", fontsize=8.0, fontweight="bold", color="#334155")

    save_both(fig, "sg_01_architecture_light")


def plot_fig2_single_rocksdb():
    labels = ["P1\n(k=10,13B)", "P2\n(k=100,13B)", "P3\n(k=100,128B)", "P5\n(k=1000,13B)", "P6\n(k=1000,256B)"]
    wal_sg = [76.3, 87.9, 88.0, 105.9, 106.1]
    wal_m10 = [126.2, 273.5, 273.3, 2362.2, 2365.9]
    wal_m1 = [129.9, 332.9, 1185.0, 3216.6, 29216.1]
    wal_h10 = [580.5, 699.5, 699.8, 2172.2, 2172.9]

    p99_sg = [25.9, 49.3, 51.4, 108.3, 118.8]
    p99_m10 = [37.3, 57.5, 58.8, 2382.3, 2693.6]
    p99_m1 = [27.6, 38.0, 65.4, 301.8, 881.5]
    p99_h10 = [70.2, 149.7, 119.6, 2549.5, 2997.9]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12.2, 4.6))
    x = np.arange(len(labels))
    w = 0.20

    for ax in (ax1, ax2):
        ax.grid(axis="y", linestyle="--", alpha=0.45, color="#cbd5e1", zorder=0)
        ax.set_axisbelow(True)

    ax1.bar(x - 1.5 * w, wal_sg, w, label="SG-TopK (Proposed)", color=C_SG, zorder=3)
    ax1.bar(x - 0.5 * w, wal_m10, w, label="M10 (CC-16b4)", color=C_M10, zorder=3)
    ax1.bar(x + 0.5 * w, wal_m1, w, label="M1 (CC Heap-Blob)", color=C_M1, zorder=3)
    ax1.bar(x + 1.5 * w, wal_h10, w, label="H10 (HK d=7)", color=C_H10, zorder=3)

    ax1.set_yscale("log")
    ax1.set_ylim(40, 60000)
    ax1.set_ylabel("Physical WAL Written (MiB, log scale)")
    ax1.set_title("A. Single-Instance Real RocksDB WAL (200K Write-Heavy)")
    ax1.set_xticks(x)
    ax1.set_xticklabels(labels)
    ax1.annotate("22.3x lower vs M10\n275x lower vs M1", xy=(4 - 1.5 * w, 106.1), xytext=(2.55, 6500),
                 arrowprops=dict(arrowstyle="->", color=C_SG, lw=1.3),
                 fontsize=8.5, fontweight="bold", color="#14532d",
                 bbox=dict(boxstyle="round,pad=0.3", fc="#dcfce7", ec=C_SG, lw=0.9))

    ax2.plot(x, p99_sg, marker="o", lw=2.2, ms=6, color=C_SG, label="SG-TopK (Proposed)")
    ax2.plot(x, p99_m10, marker="s", lw=1.9, ms=5.5, color=C_M10, label="M10 (CC-16b4)")
    ax2.plot(x, p99_m1, marker="^", lw=1.7, ms=5.5, linestyle="--", color=C_M1, label="M1 (CC Heap-Blob)")
    ax2.plot(x, p99_h10, marker="D", lw=1.9, ms=5.5, color=C_H10, label="H10 (HK d=7)")

    ax2.set_yscale("log")
    ax2.set_ylim(15, 6000)
    ax2.set_ylabel("P99 Command Latency (us, log scale)")
    ax2.set_title("B. Single-Instance Real RocksDB P99 Latency")
    ax2.set_xticks(x)
    ax2.set_xticklabels(labels)
    ax2.annotate("118.8 us vs 2,693.6 us\n(22.7x lower P99)", xy=(4, 118.8), xytext=(2.1, 28),
                 arrowprops=dict(arrowstyle="->", color=C_SG, lw=1.3),
                 fontsize=8.5, fontweight="bold", color="#14532d",
                 bbox=dict(boxstyle="round,pad=0.3", fc="#dcfce7", ec=C_SG, lw=0.9))

    handles, leg_labels = ax1.get_legend_handles_labels()
    fig.legend(handles, leg_labels, loc="upper center", ncol=4, frameon=True,
               facecolor="#ffffff", edgecolor="#cbd5e1", bbox_to_anchor=(0.5, 1.05))
    fig.tight_layout(rect=[0, 0, 1, 0.95])
    save_both(fig, "sg_02_single_rocksdb_qheap_light")


def plot_fig3_multi_instance():
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12.2, 4.6))
    for ax in (ax1, ax2):
        ax.grid(axis="y", linestyle="--", alpha=0.45, color="#cbd5e1", zorder=0)
        ax.set_axisbelow(True)

    # Panel A: Deep Cache Penetration (Suite 4, Q_cache = 4.0)
    cats1 = ["WAL\n(MiB)", "MemTable Flush\n(MiB)", "Compaction Write\n(MiB)"]
    x1 = np.arange(len(cats1))
    w = 0.20
    sg_p = [147.4, 96.1, 362.8]
    m10_p = [323.6, 224.8, 808.5]
    m1_p = [858.3, 648.9, 1619.3]
    h10_p = [995.7, 861.9, 3296.0]

    ax1.bar(x1 - 1.5 * w, sg_p, w, label="SG-TopK (Hit 92.3%)", color=C_SG, zorder=3)
    ax1.bar(x1 - 0.5 * w, m10_p, w, label="M10 (Hit 88.0%)", color=C_M10, zorder=3)
    ax1.bar(x1 + 0.5 * w, m1_p, w, label="M1 (Hit 85.5%)", color=C_M1, zorder=3)
    ax1.bar(x1 + 1.5 * w, h10_p, w, label="H10 (Hit 67.4%)", color=C_H10, zorder=3)
    ax1.set_ylabel("Physical Write Volume (MiB, lower is better)")
    ax1.set_title("A. Cache Penetration (500 Keys on 8 MiB Cache, 250K Cmds)")
    ax1.set_xticks(x1)
    ax1.set_xticklabels(cats1)
    ax1.set_ylim(0, 3750)
    ax1.legend(loc="upper left", frameon=True, facecolor="#ffffff")
    ax1.text(2 - 1.5 * w, 440, "363\n(1/2.2x)", ha="center", fontsize=8, fontweight="bold", color="#14532d")
    ax1.text(2 + 1.5 * w, 3360, "3,296", ha="center", fontsize=8, fontweight="bold", color="#991b1b")

    # Panel B: 2,000 Sparse Cold Keys (Suite 5, 50 cmds/key, 0 warmup)
    cats2 = ["WAL\n(MiB)", "Flush\n(MiB)", "Compacted SST\n(MiB)"]
    x2 = np.arange(len(cats2))
    sg_s = [63.9, 10.6, 7.5]
    m10_s = [99.7, 50.6, 37.6]
    m1_s = [198.8, 92.3, 36.0]
    h10_s = [381.1, 316.8, 122.0]

    ax2.bar(x2 - 1.5 * w, sg_s, w, label="SG-TopK (0 'B' pages)", color=C_SG, zorder=3)
    ax2.bar(x2 - 0.5 * w, m10_s, w, label="M10 (59K 'B' pages)", color=C_M10, zorder=3)
    ax2.bar(x2 + 0.5 * w, m1_s, w, label="M1 (59K 'B' pages)", color=C_M1, zorder=3)
    ax2.bar(x2 + 1.5 * w, h10_s, w, label="H10 (226K 'B' pages)", color=C_H10, zorder=3)
    ax2.set_ylabel("Volume / Disk Size (MiB, lower is better)")
    ax2.set_title("B. 2,000 Sparse Cold Keys (100K Cmds = 50/Key, 0 Warmup)")
    ax2.set_xticks(x2)
    ax2.set_xticklabels(cats2)
    ax2.set_ylim(0, 430)
    ax2.legend(loc="upper right", frameon=True, facecolor="#ffffff")
    ax2.text(2 - 1.5 * w, 16, "7.5 MiB\n(5.0x smaller)", ha="center", fontsize=8, fontweight="bold", color="#14532d")

    fig.tight_layout()
    save_both(fig, "sg_03_multi_instance_rocksdb_light")


def plot_fig4_replication_throughput():
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12.2, 4.6))
    for ax in (ax1, ax2):
        ax.grid(axis="y", linestyle="--", alpha=0.45, color="#cbd5e1", zorder=0)
        ax.set_axisbelow(True)

    cats = ["k=100\nBatch=1", "k=100\nBatch=50", "k=1000\nBatch=1", "k=1000\nBatch=50"]
    x = np.arange(len(cats))
    w = 0.25

    # Panel A: 16 GiB WAL Retention Survival Window at 20,000 items/sec (minutes, higher is better)
    win_sg = [27.6, 48.5, 18.4, 37.8]
    win_m10 = [9.2, 29.0, 1.1, 16.4]
    win_h10 = [5.5, 15.2, 1.3, 11.1]

    ax1.bar(x - w, win_sg, w, label="SG-TopK (Proposed)", color=C_SG, zorder=3)
    ax1.bar(x, win_m10, w, label="M10 (CC-16b4)", color=C_M10, zorder=3)
    ax1.bar(x + w, win_h10, w, label="H10 (HK d=7)", color=C_H10, zorder=3)
    ax1.axhline(5.0, color="#dc2626", linestyle=":", lw=1.2, label="5-min Replica Jitter Danger Zone")
    ax1.set_ylabel("16 GiB WAL Retention Survival (Minutes, higher is better)")
    ax1.set_title("A. Master-Replica 16 GiB WAL Window @ 20K items/s")
    ax1.set_xticks(x)
    ax1.set_xticklabels(cats)
    ax1.set_ylim(0, 56)
    ax1.legend(loc="upper right", fontsize=8.3, frameon=True, facecolor="#ffffff")
    ax1.annotate("1.1 min (Full-Sync risk!)\nvs 18.4 min on SG-TopK",
                 xy=(2, 1.5), xytext=(1.55, 23),
                 arrowprops=dict(arrowstyle="->", color="#991b1b", lw=1.2),
                 fontsize=8.2, fontweight="bold", color="#991b1b",
                 bbox=dict(boxstyle="round,pad=0.3", fc="#fef2f2", ec=C_H10, lw=0.8))

    # Panel B: Real RocksDB Throughput (K items/s, higher is better)
    tput_sg = [86.7, 265.2, 70.4, 229.2]
    tput_m10 = [47.1, 117.7, 13.0, 60.7]
    tput_h10 = [24.7, 61.3, 10.4, 29.0]

    ax2.bar(x - w, tput_sg, w, label="SG-TopK (Proposed)", color=C_SG, zorder=3)
    ax2.bar(x, tput_m10, w, label="M10 (CC-16b4)", color=C_M10, zorder=3)
    ax2.bar(x + w, tput_h10, w, label="H10 (HK d=7)", color=C_H10, zorder=3)
    ax2.set_ylabel("Write Throughput (K items/sec, higher is better)")
    ax2.set_title("B. Real RocksDB Mixed ADD/INCRBY Throughput")
    ax2.set_xticks(x)
    ax2.set_xticklabels(cats)
    ax2.set_ylim(0, 305)
    for i, v in enumerate(tput_sg):
        ax2.text(i - w, v + 5, f"{v:.0f}K", ha="center", fontsize=8, fontweight="bold", color="#14532d")

    fig.tight_layout()
    save_both(fig, "sg_04_replication_and_throughput_light")


if __name__ == "__main__":
    plot_fig1_architecture()
    plot_fig2_single_rocksdb()
    plot_fig3_multi_instance()
    plot_fig4_replication_throughput()
