# Tethered Underwater ROV

**Matthew Sakhno · Independent project · 2026**

I designed, built, and pool-tested a modular remotely operated vehicle with live browser video, two ESP32s, and an Ethernet tether. I used a narrow PVC hull and a removable sled so I could service the electronics and ballast plumbing on the bench.

[Watch the shallow-water test](https://matthewsakhno.com/rov-pool-test-video/) · [3D assembly](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#full-auv-model) · [Firmware and pilot console](firmware/README.md) · [Mechanical CAD](mechanical/README.md) · [Engineering report](docs/engineering-report.pdf)

[ESP32/W5500 tether recovery guide](https://matthewsakhno.com/esp32-w5500-rov-tether-recovery/) · Stop acknowledgement, idle reconnect, and reproducible host tests.

![Assembled tethered underwater vehicle with a transparent camera dome and twin rear thrusters](media/assembled-underwater-rov.webp)

| Subsystem | Implementation |
|---|---|
| Hull | 700 mm PVC tube, 94 mm bore, removable electronics sled |
| Drive | Twin thrusters with differential steering |
| Ballast | Reversible pump and nominal 500 mL flexible bag |
| Control link | Ethernet video, commands, and telemetry over a single tether |

## Run the host checks

From the repository root, use a C++17 compiler, Python 3, and Node.js. The checks exercise tether packet framing, command safety logic, and browser controls with a simulated controller.

```sh
sh firmware/tests/run.sh
```

[Pilot console setup](firmware/README.md#run-the-console-and-host-tests) · [Simulation reproduction](simulation/README.md#reproduce-the-calculation-and-flow-studies) · [GitHub Actions results](https://github.com/MatthewSak/underwater-rov/actions/workflows/host-tests.yml)

## How it works

```mermaid
flowchart LR
    Camera["ESP32-CAM<br/>JPEG capture"] -->|"SPI frames"| Control["ESP32<br/>Control and telemetry"]
    Sensors["Depth, heading,<br/>battery and leak inputs"] --> Control
    Control -->|"Actuator commands"| Motion["Twin thrusters<br/>and ballast pump"]
    Control <-->|"W5500 Ethernet tether"| Browser["Pilot laptop<br/>Browser console"]
```

An ESP32-CAM captures JPEG frames and sends them over SPI to the main ESP32. That controller drives the thrusters and ballast pump, reads the sensors, and uses a W5500 Ethernet interface to communicate with a laptop. The browser combines the camera feed, controls, and telemetry.

A console outage test recovered video and brought the controller back to idle without rebooting either ESP32. I designed link recovery to clear old commands and wait for fresh pilot input. Repeated recovery tests with battery power and actuator loads are still ahead.

![Twin ducted thrusters on the removable printed tail](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/media/twin-thrusters.webp)

## What I measured

| Test | Result |
|---|---|
| Camera frame reception on the bench | 500 JPEG frames across two runs at 800 × 600 and 7.42–7.56 fps |
| Largest bench frame-arrival gap | Below 153 ms |
| Powered pool trials | Operated at 2 m and saw no water ingress in those trials |
| Control modes | Exercised depth and heading hold with video and telemetry running |

The frame figures describe the bench receiver. In-water video latency, endurance, calibrated hold accuracy, and deeper seal performance remain next tests.

## Simulation plots

![Two plots showing simulated drag for faired and exposed light housings, and analytical hull and tether force versus flow speed](media/figures/hydrodynamics-overview.png)

The left plot compares four viscous CFD cases at **0.30 m/s**. The right plot shows separate analytical scenarios for the hull and for two straight tether lengths in crossflow. The chart values are model predictions. The powered pool trials at **2 m** are documented in the test table above.

[CFD comparison data](simulation/viscous/comparison.csv) · [Analytical speed sweep](simulation/hydrodynamics/speed-sweep.csv) · [Plot source](simulation/plots/render_readme_plots.py) · [Full SU2 archive](https://github.com/MatthewSak/underwater-rov/releases/tag/simulation-record-v1)

[Build, electronics, and pool-test replay](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/) · [Hydrodynamic study](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#hydrodynamic-analysis)

[All projects](https://github.com/MatthewSak/engineering-portfolio)

## Engineering report and project files

[Engineering report (PDF)](docs/engineering-report.pdf) · [LaTeX source](docs/engineering-report.tex)

- [ESP32 firmware, pilot console, and host tests](firmware/README.md)
- [Simulation inputs, outputs, and reproduction notes](simulation/README.md)
- [Full SU2 simulation archive with volume meshes](https://github.com/MatthewSak/underwater-rov/releases/tag/simulation-record-v1)

- [Mechanical CAD assembly and print parts](mechanical/README.md)
- [Project photos and test replay](media/README.md)
