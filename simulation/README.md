# ROV simulation files

These are the original files from the [public ROV case study](https://matthewsakhno.com/engineering-a-modular-autonomous-underwater-vehicle/). The studies evaluate specific geometry and loading assumptions. The separate physical evidence is the later powered pool test at 2 m.

| Folder | Contents |
| --- | --- |
| [hydrodynamics](hydrodynamics/) | `analysis.py`, its `geometry.json` input, the calculation output `analysis.json`, and the `speed-sweep.csv` table |
| [viscous](viscous/) | The `viscous-study.zip` public SU2 package and its `assessment.json` and `comparison.csv` summaries |
| [Full viscous simulation release](https://github.com/MatthewSak/underwater-rov/releases/tag/simulation-record-v1) | Original 139 MB study record with volume meshes, full fields, histories, and streamline samples |
| [potential-flow](potential-flow/) | `potential-flow-study.zip` with the panel solver, input envelope, output fields, benchmarks, and instructions |
| [models](models/) | The external mechanical assembly `AUV-full-external-assembly-20261006.glb` |
| [structural](structural/) | The `AUV-structural-study-v4.pdf` report with assumptions, plots, and verification checks |

## Reproduce the calculation and flow studies

- Copy the hydrodynamics folder and run `python3 analysis.py` from that copy. The script reads `geometry.json` and writes `analysis.json` and `speed-sweep.csv`.
- Extract the viscous archive and follow its `REPRODUCE.txt`. It documents SU2 8.5.0, geometry restoration, remeshing, case inputs, and the saved solver iteration counts. Run the solver on a copy of a case to preserve its published outputs. Each vehicle case includes history, surface results, and audit records. The public package supplies inputs for remeshing and sampled fields for inspection.
- Extract the potential-flow archive and follow `README.txt` and `requirements.txt`. Its scripts generate the calculation envelope, benchmark the panel solver, and regenerate the study results and streamline checks under Python 3.12.
- The [structural PDF](structural/AUV-structural-study-v4.pdf) documents the elastic load cases and numerical checks. The [LaTeX source](structural/AUV-structural-study-v4.tex) builds with `tectonic AUV-structural-study-v4.tex` from `simulation/structural/`.

The original hydrodynamics script reproduced the published analysis JSON and all seven CSV rows in a clean working directory. The full viscous release includes the archive's original SHA-256 digest.

The archives are preserved byte for byte, including their original attribution and license notices. The viscous archive retains the SU2 LGPL notice with the small patch. Obtain the solver itself from [SU2's upstream release](https://github.com/su2code/SU2/releases/tag/v8.5.0).
