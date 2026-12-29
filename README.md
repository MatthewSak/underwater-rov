# Tethered underwater robot

**Matthew Sakhno · Independent project · 2026**

I designed, built, and pool-tested a modular remotely operated vehicle with live browser video, two ESP32s, and an Ethernet tether. I used a narrow PVC hull and a removable sled so I could service the electronics and ballast plumbing on the bench.

![Assembled tethered underwater vehicle with a transparent camera dome and twin rear thrusters](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/media/assembled-underwater-rov.webp)

| Subsystem | Implementation |
|---|---|
| Hull | 700 mm PVC tube, 94 mm bore, removable electronics sled |
| Drive | Twin thrusters with differential steering |
| Ballast | Reversible pump and nominal 500 mL flexible bag |
| Control link | Ethernet video, commands, and telemetry over a single tether |

## How it works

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

[Build, electronics, and pool-test replay](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/) · [Hydrodynamic study](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#hydrodynamic-analysis)

[All projects](https://github.com/MatthewSak/engineering-portfolio)

## Engineering report and project files

[Engineering report (PDF)](docs/engineering-report.pdf) · [Report source (Markdown)](docs/engineering-report.md)

- [ESP32 firmware, pilot console, and host tests](firmware/README.md)
- [Simulation inputs, outputs, and reproduction notes](simulation/README.md)
- [Full SU2 simulation archive with volume meshes](https://github.com/MatthewSak/underwater-rov/releases/tag/simulation-record-v1)

- [Original project media and mechanical viewer files](media/README.md)
