"""Rebuild the README's ROV figures from the versioned simulator exports."""

import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parents[2]
FIGURES = ROOT / "media" / "figures"
NAVY = "#122338"
MUTED = "#41576D"
GRID = "#DAE3EC"
BLUE = "#125E8B"
TEAL = "#09786F"
AMBER = "#A04B16"


def rows(relative_path):
    with (ROOT / relative_path).open(newline="", encoding="utf-8") as source:
        return list(csv.DictReader(source))


def style(axis, ylabel):
    axis.set_facecolor("#FBFCFE")
    axis.set_ylabel(ylabel, fontweight="normal", labelpad=8)
    axis.grid(axis="y", color=GRID, linewidth=0.85)
    axis.set_axisbelow(True)
    axis.spines[["top", "right"]].set_visible(False)
    axis.spines[["bottom", "left"]].set_color("#8193A7")
    axis.tick_params(axis="both", colors=NAVY, length=3)


def viscous_comparison(axis):
    cases = rows("simulation/viscous/comparison.csv")
    positions = list(range(len(cases)))
    width = 0.32
    for series, offset, color, label in [
        ("covered_drag_N", -width / 2, BLUE, "Faired light"),
        ("exposed_drag_N", width / 2, TEAL, "Exposed light"),
    ]:
        bars = axis.bar(
            [x + offset for x in positions],
            [float(row[series]) for row in cases],
            width,
            color=color,
            label=label,
        )
        axis.bar_label(bars, fmt="%.3f", padding=4, color=NAVY, fontsize=8)
    labels = [row["trial"].replace(" · ", "\n") for row in cases]
    axis.set_xticks(positions, labels)
    axis.set_ylim(0, 0.50)
    axis.legend(frameon=False, loc="upper right", ncols=2)
    axis.set_title("Light housing CFD comparison", loc="left", fontweight="bold", pad=15)
    style(axis, "Simulated drag (N)")


def speed_sensitivity(axis):
    cases = rows("simulation/hydrodynamics/speed-sweep.csv")
    speed = [float(row["speed_m_s"]) for row in cases]
    low_drag = [float(row["vehicle_drag_Cd03_N"]) for row in cases]
    high_drag = [float(row["vehicle_drag_Cd12_N"]) for row in cases]
    axis.fill_between(speed, low_drag, high_drag, color=BLUE, alpha=0.22, label="Hull scenarios")
    axis.plot(speed, high_drag, color=BLUE, linewidth=1.2)
    axis.plot(speed, low_drag, color=BLUE, linewidth=1.2)
    for field, color, marker, label in [
        ("cable_10m_crossflow_Cd12_N", TEAL, "o", "10 m tether"),
        ("cable_45_72m_crossflow_Cd12_N", AMBER, "s", "45.72 m tether"),
    ]:
        axis.plot(
            speed, [float(row[field]) for row in cases],
            color=color, marker=marker, markersize=4, linewidth=1.9, label=label,
        )
    axis.legend(frameon=False, loc="upper left")
    axis.set_xlim(0.08, 0.82)
    axis.set_ylim(0, 74)
    axis.set_xlabel("Nominal flow speed (m/s)", labelpad=5)
    axis.set_title("Drag sensitivity to flow speed", loc="left", fontweight="bold", pad=15)
    style(axis, "Analytical force (N)")


def main():
    FIGURES.mkdir(parents=True, exist_ok=True)
    with plt.rc_context(
        {
            "font.family": "DejaVu Sans",
            "font.size": 10,
            "axes.titlesize": 13,
            "axes.labelcolor": NAVY,
            "text.color": NAVY,
            "legend.fontsize": 8.5,
        },
    ):
        figure, panels = plt.subplots(1, 2, figsize=(12.2, 5.2), facecolor="white")
        figure.subplots_adjust(left=0.085, right=0.97, bottom=0.23, top=0.71, wspace=0.31)
        figure.text(0.085, 0.92, "Underwater ROV hydrodynamics", fontsize=21, fontweight="bold")
        figure.text(0.085, 0.855, "Simulation and analytical predictions", fontsize=11, color=MUTED)
        viscous_comparison(panels[0])
        speed_sensitivity(panels[1])
        figure.text(0.085, 0.092, "Steady RANS at 0.30 m/s.", fontsize=9, color=MUTED)
        figure.text(0.085, 0.056, "Mesh convergence remains unverified.", fontsize=9, color=MUTED)
        figure.text(0.59, 0.092, "Hull axial flow and straight tether in crossflow.", fontsize=9, color=MUTED)
        figure.text(0.59, 0.056, "Tether traces show separate length assumptions.", fontsize=9, color=MUTED)
        figure.savefig(FIGURES / "hydrodynamics-overview.png", dpi=180, facecolor=figure.get_facecolor())
        plt.close(figure)


if __name__ == "__main__":
    main()
