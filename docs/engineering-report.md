# Tethered underwater ROV engineering report

**Matthew Sakhno · Independent project · 2026**

## Design objective

I designed and built a tethered vehicle that I could pilot from a laptop while watching its onboard camera and telemetry. The 700 mm PVC hull has a 94 mm bore, so the battery, controllers and ballast plumbing all had to pass through the same end opening. I built a removable sled around that constraint and kept the tail fairing separate from the sealed cable penetrations so I could revise the motor supports without rebuilding the pressure boundary.

![Assembled tethered underwater vehicle](../media/assembled-underwater-rov.webp)

| Design area | Implementation |
| --- | --- |
| Pressure boundary | PVC tube, end plugs, acrylic camera dome, O-rings and sealed penetrations |
| Drive | Two independently driven thrusters for differential steering |
| Ballast | Reversible pump and flexible bag with a nominal capacity of 500 mL |
| Camera and control | ESP32-CAM for capture and a second ESP32 for control and sensing |
| Pilot connection | W5500 Ethernet interface carrying camera frames, telemetry and commands over the tether |

The flexible bag changes the vehicle’s mass while the hull’s external volume stays fixed. Early tests moved less water than expected. Installed fill volume depends on pump output, hose losses and how much the expanding bag compresses the trapped hull air. The bag capacity is a component rating. Measuring the amount of water actually transferred requires a test with the hull closed.

## Electronics and fault handling

```mermaid
flowchart LR
    Camera["ESP32-CAM"] -->|JPEG frames over SPI| Control["Main ESP32"]
    Sensors["Pressure, battery and leak inputs"] --> Control
    Control -->|Commands to ESCs and pump| Actuators["Twin thrusters and ballast"]
    Control <-->|Ethernet tether over W5500| Pilot["Pilot browser"]
```

The camera controller sends JPEG frames over a dedicated SPI link, leaving the other ESP32 to handle sensor reads and actuator control. The browser combines the camera feed, attitude display and pilot commands. The pressure probe's current output is conditioned for the ADC. I calibrated the battery voltage reading against a multimeter and saved an atmospheric zero for the pressure input.

The console clears motion on control release or loss of fresh communication. On reconnect, the firmware discards stale commands, rebuilds Ethernet services and waits at idle for a new pilot input. A separate leak input latches a software stop for the thrusters and pump and displays a warning. The battery connection remains energized during that state.

Both published sketches compiled with Arduino-ESP32 3.3.11 using their recorded operating configurations. Host checks passed for packet framing, pilot-console behavior, sensor handling, network recovery, and the SPI camera link. The [firmware index](../firmware/README.md) records the exact build commands and memory use.

## Physical tests

| Test | Published result | Next measurement |
| --- | --- | --- |
| Bench camera receiver | Two runs totaling 500 JPEG frames at 800 × 600 and 7.42–7.56 fps. The largest frame-arrival gap was below 153 ms. | Browser display latency and in-water endurance |
| Controlled console outage | Recovered the video and idle controller state without rebooting either ESP32 | Repeat on battery with the actuators loaded |
| Early shallow-water integration | The [silent replay](../media/AUV-dive-synchronized-v9.mp4) pairs the vehicle with the live pilot console. It shows the ballast emptying at about 0:21 and the hull pivot by 0:50. | Closed-hull ballast fill, trim and pump repeatability |
| Later powered pool operation at 2 m | Observed no water ingress in those trials and exercised prototype depth and heading hold with video and telemetry running | Repeated seal checks, pressure calibration at known depths and measured hold error |

The [shallow-water watch page](https://matthewsakhno.com/rov-pool-test-video/) describes the early clip. The subsequent 2 m pool tests are covered in the [full build log](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#pool-testing).

## Numerical studies

### Viscous flow and the light housing

I compared the faired light housing with the same torch mounted on simple supports using steady incompressible RANS in SU2 8.5.0. Both variants used 0.30 m/s flow at zero incidence. The model uses open thruster ducts and an untethered exterior assembly.

| Trial | Faired light | Exposed light |
| --- | ---: | ---: |
| 10.67 mm nominal near-body spacing | 0.433 N | 0.423 N |
| 8 mm nominal near-body spacing | 0.406 N | 0.372 N |
| 6 mm nominal near-body spacing | 0.405 N | 0.372 N |
| Larger domain, 8 mm nominal near-body spacing | 0.410 N | 0.366 N |

The force estimates in the table are computational screening results. They motivated further testing of the housing geometry. The case histories preserve the residuals and force drift. The near-wall treatment still needs validation, and the mesh sequence has yet to establish asymptotic convergence. A paired tow test with matched speed, immersion and trim would help resolve the effect of the housing.

### Potential flow and the external envelope

The source-panel calculation uses a simplified external envelope in steady, inviscid flow at 0.30 m/s. I used an analytical sphere check and compared the 3,000-, 5,000- and 10,000-panel vehicle calculations using the same fixed probes. The published sphere check reported an RMS velocity error of 1.16% of freestream velocity. Refining the vehicle calculation from 5,000 to 10,000 panels changed the probe velocities by 0.78% RMS of freestream velocity. That comparison measures numerical sensitivity for the chosen envelope. Local pressure peaks remain resolution-sensitive.

### Structural load paths

The structural report studies a 147.1 kPa freshwater pressure differential, equivalent to a 15 m analysis case, and a separate illustrative 20 N load per motor mount. It follows the load through the PVC tube and covers idealized models of the front closure, acrylic dome, rear plug and tail supports. The modeled tube midspan had 2.19 MPa von Mises stress and 0.028 mm inward radial movement under the stated assumptions. The front closure was sensitive to mesh refinement.

The physical operating evidence in the build log comes from powered pool trials at 2 m. Pressure capacity, sealing, buckling, printed-layer behavior and retention require additional validation before assigning an operating-depth limit.

## Repository files and reproduction

- [Simulation index](../simulation/README.md) lists the original public calculation data, solver packages, external assembly and structural report.
- [Firmware and pilot console](../firmware/README.md) includes the recorded ESP32 controller and ESP32-CAM sketches, browser interface, local server, and host tests. The firmware README records the build targets and flags.
- [Hydrodynamic calculations](../simulation/hydrodynamics/) run with `python3 analysis.py` in a working copy containing `geometry.json`. This regenerates the JSON and CSV outputs.
- [Viscous study archive](../simulation/viscous/viscous-study.zip) includes the case files and `REPRODUCE.txt` for SU2. It documents the frozen iteration limits, saved audits and geometry restoration steps. Copy a case before a rerun to preserve the published outputs.
- [Full viscous simulation release](https://github.com/MatthewSak/underwater-rov/releases/tag/simulation-record-v1) preserves the complete archive with volume meshes, volume fields, and streamline samples.
- [Potential-flow archive](../simulation/potential-flow/potential-flow-study.zip) includes the solver, mesh study, `requirements.txt` and commands in `README.txt`. The verification includes the sphere benchmark and streamline clearance checks.
- [External assembly model](../simulation/models/AUV-full-external-assembly-20261006.glb) shows the published design packaging. Its CAD proxies are used for visual context and, where documented, as input for the computational envelope.
- [Structural study](../simulation/structural/AUV-structural-study-v4.pdf) records the cases, material assumptions, verification and elastic outputs.
- [Media index](../media/README.md) identifies the original assembly image, early silent video and its poster.

The downloadable archives retain their original software notices and references, including the SU2 LGPL notice accompanying the disclosed solver patch.
