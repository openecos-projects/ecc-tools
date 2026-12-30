# SDC Capability & Export Inventory (P0)

> **Phase:** P0 of the SDC Compatibility Layer & MCMM Timing Support plan.
> **Scope:** iSTA SDC frontend — command registration, execution, selector resolution,
> internal-model retention, `write_sdc` export, and test coverage.
> **Method:** source inspection only (no code changed). Every cell cites `file:line`.
> **Legend:** ✅ verified present · ⚠️ partial/limited · ❌ absent · ❓ to verify in P1

This inventory fills the plan's Appendix A matrix. It is the contract for what
"supported" means before any fidelity harness is built.

---

## 1. Method & key mechanisms

### 1.1 Registration
`registerSdcCommands()` (`source/module/sdc/SdcCommandRegistry.cpp:111-120`) registers
shell (`:34-47`), compat (`compat/CompatibilityCommands.cpp:8-18`), object-query
(`:49-70`), clock (`:72-81`), environment (`:83-99`), and path-exception (`:101-107`)
commands.

### 1.2 Selector resolution is centralized (P1 feasibility input)
All object-taking commands resolve selectors through the `SdcTclCmd` base class:

- `SdcTclCmd::getOptionObjects(name)` → `SdcObject::collection(option->second)`
  (`source/module/sdc/SdcTclCmd.cpp:212-219`)
- `SdcTclCmd::getOptionObjectNames(name)` (`:229-233`)
- `SdcObject::collection()` — the single resolver (`source/module/sdc/query/SdcObject.hpp:36`)

**Implication for P1:** resolved-selector capture likely needs **one hook**
(at `SdcObject::collection` or the `SdcTclCmd` accessors), not a hook per command
handler. This de-risks the plan's §4.1 feasibility criterion. (A few handlers resolve
directly via `resolveClockTargets` — e.g. `clock/ClockLatency.cpp:56` — so the hook must
also cover `resolveClockTargets`, `query/ObjectQuery.hpp:63`.)

### 1.3 Retention & export
`write_sdc` (`writer/sdc/SdcWriter.cpp:289`) serializes the retained internal model.
A command that is exported here is both **retained** and **exported**. Commands whose
serialization `throw` are **retained but not exportable** in standard SDC.

### 1.4 Partial-application semantics
`SdcCommand::evalScript` **aborts at the first failing command** — `return TCL_ERROR`
(`SdcCommand.cpp:239-245`). Corroborated by `test/sdc_frontend_test.cpp:62` (one error
recorded for a multi-command script). Caveat: `_ignore_unknown_commands` mode
(`SdcCommand.cpp:220-235`, iCTS clock-subset reader) **skips** unknown commands and
continues — different behavior; fidelity harness must pin normal mode.

---

## 2. Capability & Export Matrix

| Command | Reg | Exec / options | Selector | Retain | `write_sdc` | Tests |
|---|---|---|---|---|---|---|
| `create_clock` | ✅ `Registry:74` | ✅ period, waveform, -add, -comment | ✅ central | ✅ `get_clock_map` | ✅ `Writer:98-103` | ✅ `sdc_core` |
| `create_generated_clock` | ✅ `:75` | ✅ -source,-name,-master,-divide_by,-multiply_by,-duty_cycle,-edges,-edge_shift,-invert,-preinvert,-combinational,-add (`CreateGeneratedClock.cpp:55-106`) | ✅ central | ✅ `get_clock_map` | ⚠️ `Writer:74-96`; **throws on `-preinvert` (`:77`)** | ✅ `sdc_core` |
| `set_clock_groups` | ✅ `:76` | ✅ one mode + ≥1 -group; -allow_paths,-name,-comment (`SetClockGroups.cpp:54-104`) | ✅ central | ⚠️ relation list | ⚠️ `Writer:416`; **throws on unrepresentable relation (`:428`)** | ❓ |
| `set_clock_latency` | ✅ `:77` | ✅ -source,-early,-late,-rise,-fall,-min,-max,-clock (`ClockLatency.cpp:31-101`) | ✅ `resolveClockTargets`+central | ✅ `get_clock_map`/`clockPinConstraints` | ✅ `Writer:144-151,166-175` | ❓ |
| `set_clock_transition` | ✅ `:78` | ✅ -rise,-fall,-min,-max (`SetClockTransition.cpp:37-57`) | ✅ central | ✅ `get_clock_map` | ✅ `Writer:140-143` | ❓ |
| `set_clock_uncertainty` | ✅ `:79` | ✅ -setup,-hold; inter-clock -from/-to | ✅ central | ✅ `get_clock_uncertainty_list`/clock | ✅ `Writer:157-158,176-179,306-312` | ✅ `sdc_output:293` |
| `set_propagated_clock` | ✅ `:80` | ✅ | ✅ central | ✅ clock flag | ✅ `Writer:153-154,164-165` | ❓ |
| `set_driving_cell` | ✅ `:85` | ✅ -lib_cell,-no_design_rule,-library,-from_pin,-pin,-input_transition_rise/fall | ✅ central | ✅ `get_port_constraint_map` | ✅ `Writer:218-227` | ❓ |
| `set_input_delay` | ✅ `:86` | ✅ -clock,-clock_fall,-reference_pin,-level_sensitive,-network_latency_included,-source_latency_included,-add_delay; requires ≥1 input port (`SetInputDelay.cpp:78-149`) | ✅ central | ✅ `get_port_constraint_map` | ✅ `Writer:184-201` | ✅ `io_constraint` |
| `set_output_delay` | ✅ `:87` | ✅ same family as input delay | ✅ central | ✅ `get_port_constraint_map` | ✅ `Writer:184-201` | ✅ `io_constraint` |
| `set_input_transition` | ✅ `:88` | ✅ -rise,-fall,-min,-max | ✅ central | ✅ `get_port_constraint_map` | ✅ `Writer:215-217` | ❓ |
| `set_load` | ✅ `:89` | ✅ -pin_load,-wire_load,-rise,-fall,-min,-max | ✅ central | ✅ `get_port_constraint_map` | ✅ `Writer:231-234` | ✅ `sdc_output:369` |
| `set_max_area` | ✅ `:90` | ✅ value (`SetMaxArea.cpp:14-23`) | N/A (design) | ✅ `get_max_area` | ✅ `Writer:410` | ❓ |
| `set_max_fanout` | ✅ `:91` | ✅ value + port/design; requires non-empty (`SetMaxFanout.cpp:34-70`) | ✅ central | ✅ `get_max_fanout` | ✅ `Writer:412,414` | ❓ |
| `set_max_transition` | ✅ `:92` | ✅ -force,-clock_path,-data_path,-rise,-fall | ✅ central | ✅ `electricalLimits` | ✅ `Writer:329-354` | ✅ `sdc_limits` |
| `set_max_capacitance` | ✅ `:93` | ✅ same as max_transition | ✅ central | ✅ `electricalLimits` | ✅ `Writer:329-354` | ✅ `sdc_limits` |
| `set_timing_derate` | ✅ `:94` | ✅ -early,-late; non-negative baseline (`SetTimingDerate.cpp:31-47`) | ✅ central | ✅ `timingDerates` | ✅ `Writer:355-359+` | ✅ `sdc_derate_export` |
| `set_case_analysis` | ✅ `:95` | ✅ 0/1/zero/one/rise/rising/fall/falling (`SetCaseAnalysis.cpp:64-77`) | ✅ central | ✅ case list | ⚠️ `Writer:407`; **throws on unrepresentable value (`:405`)** | ❓ |
| `set_dont_touch` | ✅ `:96` | ✅ | ✅ central | ✅ `dontTouchInsts/Nets` | ✅ `Writer:317-324` | ❓ |
| `set_dont_touch_network` | ✅ `:97` | ✅ | ✅ central | ✅ `dontTouchNets` | ⚠️ exported as `set_dont_touch` (`Writer:321-324`) — possible `NORMALIZED`; P1 confirm | ❓ |
| `set_size_only` | ✅ `:98` | ✅ | ✅ central | ✅ `sizeOnlyInsts` | ✅ `Writer:325-328` | ❓ |
| `set_false_path` | ✅ `:103` | ✅ -setup,-hold,-from,-through,-to,-rise,-fall,-comment | ✅ central | ✅ `get_path_exception_list` | ✅ `Writer:261-266` | ❓ |
| `set_max_delay` | ✅ `:104` | ✅ delay,-ignore_clock_latency,-from/-through/-to | ✅ central | ✅ `get_path_exception_list` | ⚠️ `Writer:267-275`; **throws on `-probe` (`:270`)** | ✅ `sdc_limits:270` |
| `set_min_delay` | ✅ `:105` | ✅ same as max_delay | ✅ central | ✅ `get_path_exception_list` | ⚠️ `Writer:267-275`; **throws on `-probe`** | ✅ `sdc_limits:270` |
| `set_multicycle_path` | ✅ `:106` | ✅ -setup,-hold,-start,-end + multipliers | ✅ central | ✅ `get_path_exception_list` | ✅ `Writer:276-283` | ❓ |
| `set_units` | ✅ `:113` | ✅ -time,-capacitance | N/A | ✅ units | ✅ `Writer:295-303` | ❓ |
| `unset_clock_uncertainty` | ✅ `Compat:15` | ✅ | ✅ central | ✅ | ❓ (writer path) | ❓ |
| `unset_clock_latency` | ✅ `Compat:15`* | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `unset_propagated_clock` | ✅ `Compat:17` | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `unset_path_exceptions` (`reset_path`) | ✅ `Registry:45`/`Compat:18` | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `remove_clock_latency` | ✅ `:41` | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `remove_clock_uncertainty` | ✅ `:42` | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `remove_max_area` | ✅ `:43` | ✅ | N/A | ✅ | ❓ | ❓ |
| `remove_propagated_clock` | ✅ `:44` | ✅ | ✅ central | ✅ | ❓ | ❓ |
| `define_scene` / `set_mode` / `read_sdc -mode` | ❌ | — | — | — | — | — |

\* `unset_clock_latency`/`unset_clock_uncertainty` are registered in both the shell block
(`Registry:41-42`, as `remove_*`) and the compat block (`Compat:15-16`, as `unset_*`).

---

## 3. Export throws — retained but not representable in standard SDC

These are **retained in the model** but `write_sdc` raises (a fidelity `NOT_EXPORTED`
candidate, and a reason to classify rather than silently drop):

| Feature | `write_sdc` throw | Writer line |
|---|---|---|
| `create_generated_clock -preinvert` | `"cannot preserve -preinvert"` | `:77` |
| `set_max_delay`/`set_min_delay -probe` | `"cannot be represented"` | `:270` |
| `set_clock_groups` unrepresentable relation | `"clock group relationship cannot be represented"` | `:428` |
| transition-dependent net load | `"cannot be represented in SDC"` | `:384` |
| `set_case_analysis` non-standard value | `"cannot be represented"` | `:405` |

---

## 4. Test coverage map

Existing iSTA SDC tests (avoid duplication when adding fidelity tests):

`sdc_frontend_test.cpp` (abort semantics, `:62`), `sdc_core_test.cpp`,
`sdc_semantics_test.cpp`, `sdc_identity_test.cpp`, `sdc_limits_test.cpp` (round-trip,
`:153-165`), `sdc_output_test.cpp` (export, `:293,369`), `sdc_derate_export_test.cpp`,
`sdc_edit_test.cpp`, `sdc_rebuild_test.cpp`, `sdc_query_test.cpp`,
`sdc_compatibility_test.cpp`, `upstream_sdc_compatibility_test.cpp`,
`hierarchy_sdc_test.cpp`, `shared_sdc_test.cpp`, `io_constraint_test.cpp`,
`io_boundary_test.cpp`, `min_qualification_test.cpp`, `three_state_test.cpp`,
`sta_interface_test.cpp` (partial-application, `:157`), `path_io_exception_test.cpp`.

Commands with **no dedicated test found** in this pass (❓ in the matrix) are P1
candidates: `set_clock_groups`, `set_clock_latency`, `set_clock_transition`,
`set_propagated_clock`, `set_driving_cell`, `set_input_transition`, `set_max_area`,
`set_max_fanout`, `set_case_analysis`, `set_dont_touch*`, `set_size_only`,
`set_false_path`, `set_multicycle_path`, `set_units`, and the `remove_*`/`unset_*` family.

---

## 5. Findings feeding P1

1. **Selector capture is centralized** — one hook at `SdcObject::collection` /
   `SdcTclCmd::getOptionObjects|getOptionObjectNames` (plus `resolveClockTargets`)
   covers resolved-selector capture for all commands. **P1 feasibility likely satisfied
   without per-handler instrumentation** (plan §4.1).
2. **Export coverage is near-complete** — every registered constraint command is
   serialized by `write_sdc` except the five throw-cases in §3.
3. **Partial-application semantics are abort-on-first-error** in normal mode; the
   `_ignore_unknown_commands` mode behaves differently and must be pinned for fidelity.
4. **Candidate `NORMALIZED` case:** `set_dont_touch_network` may export as `set_dont_touch`
   — confirm in P1 (a normalization, not a loss).
5. **No native MCMM:** `define_scene`/`set_mode`/`read_sdc -mode` are absent;
   `all_delay_corners` returns a single delay corner — one iSTA session = one corner.

---

*P0 complete. Next: **P1** — Structured Execution Trace hook + Golden Fixtures
(F1–F5), starting with the resolved-selector capture spike.*
