# iRT: Routing

## Background

<img src="../../../docs/resources/flow.png" width="100%" alt="iRT-structure" />

Wiring is an important physical implementation task after layout and clock tree synthesis. Its content is to interconnect the modules, standard cells, and input/output interface units distributed in the chip core according to the logical relationship, and optimize to meet various constraint conditions. iRT is a wire router designed for the wiring stage by the ECC research group, and it integrates global wiring and detailed wiring internally.

## Software Structure

<img src="../../../docs/resources/iRT.jpg" width="80%" alt="iPower-structure" />

### API: iRT interfaces in multiple languages

<img src="../../../docs/resources/iRT_tcl.jpg" width="80%" alt="iPower-structure" />

### Data Manager: Top-level data manager

### Module: Main algorithm modules

- Pin_accessor: Allocates access points for all pins and finds accessible points on the port

- Global_router: Global router, in units of GCell, performs global wiring on a three-dimensional grid

- Track_assigner: Wire track assignment, modeled as a wiring problem for track assignment

- Detailed_router: Detailed router, a DRC-driven detailed router based on a three-dimensional track grid

### Solver: Solvers that can be used during wiring

- Flute: Generates fast Steiner trees in the form of lookup tables

- A*: Three-dimensional path search algorithm

### Utility: Tool modules

- Logger: Log module

- Monitor: Runtime status monitor

- Report: Reporter

- Util: Utility functions

- Plotter: Debug visualization module

## Routing refinement and spacing optimization

Route refinement and spacing optimization are enabled by default in the normal `run_rt` entry point.

- **Pin access** uses stratified planar candidate sampling, selects the default via escape using the configured routing layers, and prepares alternate access points for detailed routing.
- **Global routing** uses tiered supply reservation and layer balancing during base GR. Refinement reduces congestion on committed trees, then tries to shorten nets with excess wire relative to a Steiner reference. Candidate searches may run concurrently, and their results are rechecked against current resource usage before commit. [GR refinement](source/module/global_router/refinement/GRRefinement.cpp) · [GR refinement core](source/module/global_router/refinement/GRRefinementCore.cpp)
- **Track assignment** prioritizes clocks, refines local track assignments and checks further GR shortening against the actual track geometry. The GR resource map stays live until TA finishes. [TA refinement and GR feedback](source/module/ta_router/refinement/TARefinement.cpp)
- **Detailed routing** uses Tier 1 access-point candidates initially and activates the full Tier 2 set from iteration 5 and during final cleanup. Progress within a window can trigger cleanup and scoped repair. Final cleanup compares connected solutions after checking full-design DRC and can restore the previous geometry. [DR scheduling and final cleanup](source/module/detailed_router/refinement/DRRefinement.cpp)
- **Spacing optimization and violation reporting** run after successful detailed routing in a complete run.

GR prints routing overflow statistics without early congestion stop. DR retains zero-violation completion, connectivity checks, and the limits on individual repair passes.

### Stage checkpoints

Set `ECC_RT_CHECKPOINT_DIR` before calling `run_rt` to write checkpoint files as routing stages complete. Set `ECC_RT_STOP_AFTER` to `pa`, `basegr`, `gr`, `ta`, or `dr` to end the run after that stage. The `basegr` stop occurs before GR refinement and requires a checkpoint directory.

Set `ECC_RT_DR_CHECKPOINT` to `1`, `true`, `on`, or `yes` to also save up to seven mid-DR checkpoints, including `dr_middleclean_before.ckpt` and `dr_middleclean_after.ckpt` when a full MiddleClean runs. The flag is case-insensitive. An unset or empty value, `0`, `false`, `off`, and `no` disable these writes. Other values are rejected.

Use each mid-DR checkpoint's name without `.ckpt` as an `ECC_RT_STOP_AFTER` value. An explicit stop saves the requested checkpoint even when the flag is disabled. The checkpoint directory is required for every mid-DR write. A mid-DR stop ends the run before `dr.ckpt`, spacing optimization, and violation reporting.

Use `ECC_RT_STOP_AFTER=dr_middleclean_before` to stop after the normal pass and full violation check but before the first full MiddleClean. Use `ECC_RT_STOP_AFTER=dr_middleclean_after` to stop after acceptance or rollback and scoped repair, before the iteration epilogue. These stops do not force a clean. If no full MiddleClean runs, an explicit MiddleClean stop reports an error instead of writing a checkpoint. Later cleanup and scoped-only passes do not overwrite either file.

To resume routing, point `ECC_RT_CHECKPOINT_DIR` at the existing checkpoints and set `ECC_RT_RESUME_FROM` to the stage to run next.

| Resume from | First stage run | Required checkpoints |
| --- | --- | --- |
| `gr` | Base global routing | `pa.ckpt` |
| `gr_refine` | Global routing refinement | `pa.ckpt`, `basegr.ckpt` |
| `ta` | Track assignment | `pa.ckpt`, `gr.ckpt` |
| `dr` | Detailed routing | `pa.ckpt`, `gr.ckpt`, `ta.ckpt` |
| `dr_iter2` | Fixed-grid DR iteration 2, if iteration 1 left violations | `pa.ckpt`, `gr.ckpt`, `dr_iter1.ckpt` |
| `dr_middleclean` | Full MiddleClean at the saved iteration, without repeating the normal pass | `pa.ckpt`, `gr.ckpt`, `dr_middleclean_before.ckpt` |
| `dr_middleclean_after` | Next fixed-grid DR iteration, if violations remain | `pa.ckpt`, `gr.ckpt`, `dr_middleclean_after.ckpt` |
| `dr_prerepair` | Pre-repair clean | `pa.ckpt`, `gr.ckpt`, `dr_iter.ckpt` |
| `dr_finalclean` | Final clean | `pa.ckpt`, `gr.ckpt`, `dr_prerepair.ckpt` |
| `dr_residual` | Residual micro-window repair | `pa.ckpt`, `gr.ckpt`, `dr_finalclean.ckpt` |
| `dr_postclean` | Conditional post-repair clean and DR completion | `pa.ckpt`, `gr.ckpt`, `dr_residual.ckpt` |
| `so` | Spacing optimization | `pa.ckpt`, `dr.ckpt` |

After an accepted residual repair, saving `dr_residual.ckpt` also writes `dr_residual.nets` with the modified net IDs. Keep the two files together and preserve the checkpoint's modification time when copying them. A `dr_postclean` resume checks the binary file's size and modification time against the net list. If the list is missing or does not match, routing logs a warning and skips the optional post-repair clean.

Resuming leaves earlier checkpoints intact. DR summaries report raw and deduplicated physical violations by rule and layer, grouped by within-net and among-net violations.

To run the focused C++ regression suite in a configured build directory:

```sh
cmake -S . -B build -DIRT_BUILD_REFINEMENT_TESTS=ON
cmake --build build --target irt_refinement_tests
ctest --test-dir build -L irt_refinement --output-on-failure
```
