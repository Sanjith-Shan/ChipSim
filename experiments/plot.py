"""Charts for RESULTS.md from the experiment JSONs (matplotlib; run on the Mac).

    python3 -m experiments.plot exp2 experiments/data/exp2_speed_accuracy.json
    python3 -m experiments.plot exp3 experiments/data/exp3_architecture.json
    python3 -m experiments.plot exp4 experiments/data/exp4_ladder.json
    python3 -m experiments.plot exp5 experiments/data/exp5_software.json

Writes PNGs into docs/img/ at 150 dpi on a white background (readable in light and dark
GitHub themes).
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
IMG = REPO / "docs" / "img"
SERIES = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100", "#e87ba4", "#008300", "#6250d6", "#e34948"]
INK, INK2, GRID = "#0b0b0b", "#52514e", "#e4e3df"
BLUES = ["#cde2fb", "#9ec5f4", "#6da7ec", "#3987e5", "#256abf", "#184f95", "#0d366b"]

plt.rcParams.update({
    "figure.facecolor": "white", "axes.facecolor": "white", "savefig.facecolor": "white",
    "axes.edgecolor": INK2, "axes.labelcolor": INK, "text.color": INK, "xtick.color": INK2,
    "ytick.color": INK2, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8,
    "axes.spines.top": False, "axes.spines.right": False, "font.size": 9,
    "axes.titlesize": 10, "legend.frameon": False, "lines.linewidth": 2,
})


def save(fig, name: str) -> None:
    IMG.mkdir(parents=True, exist_ok=True)
    p = IMG / name
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {p} ({p.stat().st_size // 1024} KB)")


def exp3(d: dict) -> None:
    pts = d["points"]
    lats = d["sweep"]["lats"]
    bursts = d["sweep"]["burst_fields"]
    for shape, label in (("4k", "48 x 4 KiB descriptors (192 KiB)"),
                         ("256b", "192 x 256 B descriptors (48 KiB)")):
        fig, axes = plt.subplots(1, len(lats), figsize=(13, 3.4), sharey=True)
        for ax, lat in zip(axes, lats):
            for k, b in enumerate(bursts):
                rows = sorted((p for p in pts if p["shape"] == shape and p["lat"] == lat
                               and p["burst_field"] == b), key=lambda p: p["channels"])
                ax.plot([p["channels"] for p in rows], [p["at"]["throughput_MBps"] for p in rows],
                        marker="o", markersize=5, color=SERIES[k], label=f"{1 << b} beats")
            ax.set_title(f"LAT_RD = LAT_WR = {lat}")
            ax.set_xticks([1, 2, 3, 4])
            ax.set_xlabel("active channels")
            ax.set_ylim(0, 420)
            ax.axhline(400, color=INK2, linewidth=0.8, linestyle=":")
        axes[0].set_ylabel("aggregate copy throughput (MB/s, simulated)")
        h, l = axes[0].get_legend_handles_labels()
        fig.suptitle(f"sc-at: throughput vs active channels, {label}; dotted = 400 MB/s "
                     "(8 B/cycle at 100 MHz, each byte read and written)", fontsize=10)
        fig.tight_layout(rect=(0, 0, 0.92, 1))
        fig.legend(h, l, title="max burst", loc="center right", fontsize=8, title_fontsize=8)
        save(fig, f"exp3_throughput_{shape}.png")
    # Heatmap: burst x latency, 1 channel vs 4 channels gain is ~0, so show 4 channels.
    fig, axes = plt.subplots(1, 2, figsize=(10, 3.6))
    for ax, shape, title in ((axes[0], "4k", "4 KiB descriptors"), (axes[1], "256b", "256 B descriptors")):
        grid = [[next(p["at"]["throughput_MBps"] for p in pts if p["shape"] == shape and p["channels"] == 4
                      and p["burst_field"] == b and p["lat"] == lat) for lat in lats] for b in bursts]
        from matplotlib.colors import LinearSegmentedColormap
        cmap = LinearSegmentedColormap.from_list("blues", BLUES)
        im = ax.imshow(grid, cmap=cmap, vmin=0, vmax=400, origin="lower", aspect="auto")
        for i, row in enumerate(grid):
            for j, v in enumerate(row):
                ax.text(j, i, f"{v:.0f}", ha="center", va="center", fontsize=8,
                        color="white" if v > 220 else INK)
        ax.set_xticks(range(len(lats)), [str(x) for x in lats])
        ax.set_yticks(range(len(bursts)), [str(1 << b) for b in bursts])
        ax.set_xlabel("bus latency LAT_RD = LAT_WR (cycles)")
        ax.set_ylabel("max burst (beats)")
        ax.set_title(f"4 channels, {title}")
        ax.grid(False)
    fig.colorbar(im, ax=axes, label="throughput (MB/s, simulated)", shrink=0.9)
    save(fig, "exp3_heatmap.png")


def exp2(d: dict) -> None:
    fig, axes = plt.subplots(1, 2, figsize=(11, 4.2))
    for ax, wname, title in ((axes[0], "large", "uncontended (1 channel, 14 x 1 MiB)"),
                             (axes[1], "contended", "contended (4 channels x 64 x 16 KiB)")):
        w = d["workloads"][wname]
        fam = {"spec-py": 0, "qemu": 1, "sc-lt": 2, "sc-at": 3, "rtl": 4}
        seen = set()
        for label, c in w["configs"].items():
            speed = c.get("transfers_per_wall_s_minus_startup") or c.get("transfers_per_wall_s")
            if not speed:
                continue
            err = c["err_vs_rtl"]["max_abs_pct"]
            model = c["model"]
            col = SERIES[fam[model]]
            mk = "s" if "no-dmi" in label else "o"
            lab = model if model not in seen else None
            seen.add(model)
            ax.scatter(speed, err, s=40, color=col, marker=mk, label=lab,
                       edgecolor="white", linewidth=1.5, zorder=3)
        ax.set_xscale("log")
        ax.set_ylim(-5, 85)
        ax.set_xlabel("speed (descriptors completed per wall-clock second, log)")
        ax.set_ylabel("max per-channel completion-time error vs rtl (%)")
        ax.set_title(title)
        ax.legend(fontsize=8, loc="center left")
    fig.suptitle("Speed vs timing accuracy (build host; squares = sc-lt without DMI; "
                 "qemu with its 45 ms start-up subtracted; sc-lt cluster = quanta 10 ns .. 1 ms)", fontsize=10)
    fig.tight_layout()
    save(fig, "exp2_speed_vs_error.png")


def exp4(d: dict) -> None:
    rows = [r for r in d["aggregate"] if r["mean_s"] is not None]
    fig, ax = plt.subplots(figsize=(7, 3.2))
    names = [r["stage"] for r in rows]
    y = range(len(rows))
    ax.barh(list(y), [r["mean_s"] for r in rows], color=SERIES[0], height=0.6)
    ax.errorbar([r["mean_s"] for r in rows], list(y),
                xerr=[[r["mean_s"] - r["min_s"] for r in rows], [r["max_s"] - r["mean_s"] for r in rows]],
                fmt="none", ecolor=INK, elinewidth=1, capsize=3)
    ax.set_yticks(list(y), names)
    ax.invert_yaxis()
    ax.set_xlabel("wall time per stage (s): mean, whiskers min..max")
    ax.set_title(f"Bring-up ladder, {d['runs']} runs on the build host: "
                 f"{d['passed_end_to_end']}/{d['runs']} passed end to end")
    fig.tight_layout()
    save(fig, "exp4_ladder_stages.png")


def exp5(d: dict) -> None:
    st = [s for s in d["boot"]["stages"] if s["duration_ms_median"] is not None]
    fig, ax = plt.subplots(figsize=(8, 3.2))
    left = 0.0
    for k, s in enumerate(st):
        ax.barh([0], [s["duration_ms_median"]], left=left, color=SERIES[k % len(SERIES)],
                height=0.5, edgecolor="white", linewidth=2, label=s["stage"])
        left += s["duration_ms_median"]
    ax.set_yticks([])
    ax.set_xlabel("host monotonic time since QEMU start (ms), median per stage")
    ax.legend(loc="upper center", bbox_to_anchor=(0.5, -0.3), ncol=2, fontsize=8)
    ax.set_title(f"Boot to shell, median of {len(d['boot']['logs'])} boots (build host, not guest time)")
    ax.grid(axis="y", visible=False)
    fig.tight_layout()
    save(fig, "exp5_boot_timeline.png")


if __name__ == "__main__":
    which, path = sys.argv[1], sys.argv[2]
    globals()[which](json.loads(Path(path).read_text()))
