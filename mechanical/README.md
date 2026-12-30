# Underwater ROV mechanical CAD

This directory contains original mechanical CAD for the ROV I built from a PVC pressure hull, a removable electronics sled, a reversible ballast system and two thrusters. The [build log and interactive assembly](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#hull-design) show how the parts fit together. The [engineering report](../docs/engineering-report.pdf) covers system design and validation.

## Reference assembly

[Download the seated external assembly (STEP)](reference/AUV_external_assembly_SEATED_v2_2026-09-28.step)

The September 28 assembly shows the external geometry and component seating for the 700 mm tube with 100 mm outside diameter and 94 mm bore. It uses simplified dimensional stand-ins for purchased components. It omits internal plumbing, wiring and several fastening and sealing details. Use this file for layout and fit reference.

The assembly-viewer STLs below are separate reference meshes in assembly coordinates. Use the individual STEP parts in the print table when preparing a part for fabrication.

- [Hull tube](reference/meshes/hull.stl)
- [Front plug](reference/meshes/front_plug.stl)
- [Nose fairing](reference/meshes/nose_fairing.stl)
- [Rear plug](reference/meshes/rear_plug.stl)
- [Rear spacer](reference/meshes/spacer.stl)
- [Tail fairing](reference/meshes/tail.stl)

## Individual parts for printing

All STEP dimensions are in millimeters. The individual STEP files preserve the original part geometry for CAD import, fit inspection and mesh export to a slicer.

| Part | Download | Purpose |
| --- | --- | --- |
| Straight-cone tail, v8 | [STEP](print-parts/FINAL_v8_STRAIGHT_CONE_direct_access_tail.step) | Removable rear fairing with direct access to the twin-thruster installation. |
| 80 mm dome flange fairing | [STEP](print-parts/FRONT_DOME_80mm_FLANGE_FAIRING_PRINT_READY.step) | Floodable outer fairing around the clear front dome and front-plug rim. |
| Rear pressure plug, v3 | [STEP](print-parts/01_pressure_plug_v3_PRINT_READY.step) | Rear plug with cable and hose openings and blind mounting pockets. The fairing mount uses a separate spacer. |

Check part dimensions against the actual tube, dome and hardware before fabrication. The [powered pool trials](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/#pool-testing) exercised the assembled prototype at 2 m. The trials establish performance for that prototype under those test conditions. Deeper operation and reproduced builds require their own fit, sealing and pressure tests.

See the [firmware and pilot console](../firmware/README.md) and [simulation archive](../simulation/README.md) for the corresponding embedded and analysis work.
