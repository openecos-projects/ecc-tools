import json

from ecc_tools_bin import ecc_py

from support import assert_nonempty_file, run_scenario


def test_ifp_python_api_matches_tcl_commands():
    for command in ("init_fp", "run_simple_fp", "run_fp", "destroy_fp"):
        assert hasattr(ecc_py, command), f"missing Python iFP binding: {command}"


def test_pyplacedb_timing_export_contract(test_roots):
    result = run_scenario(test_roots, "pyplacedb_timing", timeout=180)
    summary = result.output_path("summary")
    payload = json.loads(summary.read_text(encoding="utf-8"))
    assert payload["schema_version"] == 2
    assert payload["num_pins"] > 0
    assert payload["num_start_points"] > 0
    assert payload["num_end_points"] > 0
    assert payload["num_clocks"] > 0
    assert payload["num_clock_info"] == payload["num_clocks"]
    assert payload["num_cell_arcs"] > 0
    assert payload["num_net_arcs"] > 0
    assert payload["num_inst_arcs"] == payload["num_cell_arcs"]
    assert payload["num_constraint_arcs"] > 0
    assert payload["num_timing_check_arcs"] > 0
    assert payload["pin_graph_csr"] == payload["num_pins"] + 1
    assert payload["pin_pred_csr"] == payload["num_pins"] + 1
    assert payload["time_unit_ps"] == 1000.0
    assert payload["capacitance_unit_pf"] == 1.0
    assert payload["resistance_unit_ohm"] == 1000.0
    assert payload["rc_c_unit_pf_per_um"] > 0.0
    assert payload["rc_r_unit_ohm_per_um"] > 0.0
    assert "min analysis AAT/RAT use max-analysis TimingPoint fallback" in payload["diagnostics"]


def test_iemir_python_api_matches_tcl_commands():
    for command in ("init_emir", "run_emir", "destroy_emir"):
        assert hasattr(ecc_py, command), f"missing Python iEMIR binding: {command}"


def test_clock_tree_graph_bindings_are_exposed():
    assert callable(ecc_py.sta_clock_graph)
    assert callable(ecc_py.cts_clock_graph)


def test_geometry_snapshot_accepts_clock_tree_payload():
    signature = ecc_py.geometry_snapshot_save.__doc__.splitlines()[0]

    assert "clock_tree_stage" in signature
    assert "clock_tree_graph" in signature


def test_def_round_trip(test_roots):
    result = run_scenario(test_roots, "def_round_trip", timeout=120)
    output = result.output_path("def")

    assert_nonempty_file(output)
    assert "DESIGN gcd" in output.read_text(encoding="utf-8")
    run_scenario(test_roots, "def_verify", timeout=120, input_overrides={"def": output})


def test_verilog_round_trip(test_roots):
    result = run_scenario(test_roots, "verilog_round_trip", timeout=120)
    output = result.output_path("verilog")

    assert_nonempty_file(output)
    assert "module gcd" in output.read_text(encoding="utf-8")
    run_scenario(
        test_roots, "verilog_verify", timeout=120, input_overrides={"verilog": output}
    )


def test_def_and_verilog_exports(test_roots):
    result = run_scenario(test_roots, "combined_io", timeout=120)
    def_output = result.output_path("def")
    verilog_output = result.output_path("verilog")

    for path in (def_output, verilog_output, result.output_path("gds")):
        assert_nonempty_file(path)
    assert "DESIGN gcd" in def_output.read_text(encoding="utf-8")
    assert "module gcd" in verilog_output.read_text(encoding="utf-8")


def test_native_sizing_round_trip_and_preflight_rollback(test_roots):
    result = run_scenario(test_roots, "sizing_mutation", timeout=180)
    payload = json.loads(result.output_path("summary").read_text(encoding="utf-8"))
    assert payload["rejected"]["ok"] is False
    assert payload["rejected"]["accepted_count"] == 0
    assert payload["rejected"]["rejected_count"] == 1
    assert payload["committed"]["ok"] is True
    assert payload["committed"]["accepted_count"] == 1
    assert payload["committed"]["requires_refresh"] is True
    assert_nonempty_file(result.output_path("def"))
    assert_nonempty_file(result.output_path("verilog"))
    run_scenario(test_roots, "def_verify", timeout=120, input_overrides={"def": result.output_path("def")})
    run_scenario(
        test_roots,
        "verilog_verify",
        timeout=120,
        input_overrides={"verilog": result.output_path("verilog")},
    )


def test_native_full_refresh_and_second_mutation(test_roots):
    result = run_scenario(test_roots, "full_refresh_mutation", timeout=240)
    payload = json.loads(result.output_path("summary").read_text(encoding="utf-8"))
    assert payload["first"]["ok"] is True
    assert payload["second"]["ok"] is True
    assert payload["first_pydb_id"] != payload["second_pydb_id"]
    assert payload["second_pydb_id"] != payload["third_pydb_id"]
    assert payload["timing_schema_version"] == 2
    assert payload["endpoints"] > 0


def test_native_buffer_removal_qualification_without_sta(test_roots):
    result = run_scenario(test_roots, "buffer_removal_qualification", timeout=180)
    payload = json.loads(result.output_path("summary").read_text(encoding="utf-8"))
    assert {key: payload[key] for key in ("native_sta_run", "native_rcx_run")} == {
        "native_sta_run": False, "native_rcx_run": False
    }
    assert payload["inverter_rejection"]["accepted_count"] == 0
    assert payload["removal"]["removed_count"] == 1


def test_native_buffer_topology_round_trip_and_digest_rejection(test_roots):
    result = run_scenario(test_roots, "buffer_mutation", timeout=180)
    payload = json.loads(result.output_path("summary").read_text(encoding="utf-8"))
    assert payload["invalid"]["ok"] is False
    assert payload["invalid"]["failed_count"] == 1
    assert payload["rollback"]["ok"] is False
    assert payload["rollback"]["failed_count"] == 1
    assert payload["committed"]["ok"] is True
    assert payload["committed"]["accepted_count"] == 1
    assert payload["committed"]["topology_mutated"] is True
    assert payload["committed"]["requires_refresh"] is True
    assert payload["removal"]["ok"] is True
    assert payload["removal"]["removed_count"] == 1
    assert payload["removal"]["topology_mutated"] is True
    assert payload["removal"]["requires_refresh"] is True
    assert_nonempty_file(result.output_path("def"))
    assert_nonempty_file(result.output_path("verilog"))
    run_scenario(test_roots, "def_verify", timeout=120, input_overrides={"def": result.output_path("def")})
    run_scenario(
        test_roots,
        "verilog_verify",
        timeout=120,
        input_overrides={"verilog": result.output_path("verilog")},
    )


def _write_netlist_eco_design(root):
    (root / "tech.lef").write_text(
        "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n"
        "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
        "MANUFACTURINGGRID 0.005 ;\nLAYER Metal1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n"
        "  PITCH 0.2 ;\n  WIDTH 0.1 ;\nEND Metal1\n",
        encoding="utf-8",
    )
    cell = (
        "MACRO {name}\n  CLASS CORE ;\n  SIZE 1.0 BY 1.0 ;\n"
        "  PIN A\n    DIRECTION INPUT ;\n    PORT\n      LAYER Metal1 ;\n"
        "        RECT 0.1 0.1 0.2 0.2 ;\n    END\n  END A\n"
        "  PIN Y\n    DIRECTION OUTPUT ;\n    PORT\n      LAYER Metal1 ;\n"
        "        RECT 0.8 0.1 0.9 0.2 ;\n    END\n  END Y\nEND {name}\n"
    )
    (root / "cells.lef").write_text(
        "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n"
        "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
        + cell.format(name="INV2")
        + cell.format(name="BUF2")
        + "END LIBRARY\n",
        encoding="utf-8",
    )
    (root / "top.def").write_text(
        "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN top ;\n"
        "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 10000 10000 ) ;\n"
        "PINS 2 ;\n- a + NET a + DIRECTION INPUT + USE SIGNAL ;\n"
        "- y + NET y + DIRECTION OUTPUT + USE SIGNAL ;\nEND PINS\n"
        "COMPONENTS 2 ;\n- u0 INV2 + PLACED ( 0 0 ) N ;\n"
        "- u1 BUF2 + PLACED ( 2000 0 ) N ;\nEND COMPONENTS\n"
        "NETS 3 ;\n- a ( PIN a ) ( u0 A ) ;\n- n1 ( u0 Y ) ( u1 A ) ;\n"
        "- y ( u1 Y ) ( PIN y ) ;\nEND NETS\nEND DESIGN\n",
        encoding="utf-8",
    )
    (root / "db_ecc.json").write_text(
        json.dumps(
            {
                "INPUT": {
                    "tech_lef_path": "tech.lef",
                    "lef_paths": ["cells.lef"],
                    "def_path": "top.def",
                    "verilog_path": "",
                    "lib_path": [],
                    "sdc_path": "",
                    "spef": "",
                },
                "OUTPUT": {"output_dir_path": "./output"},
            }
        ),
        encoding="utf-8",
    )


def test_netlist_eco_primitives_move_and_query_pins(tmp_path, monkeypatch):
    """The ECO netlist primitives: read net pins, rewire one pin, detach one pin."""
    _write_netlist_eco_design(tmp_path)
    monkeypatch.chdir(tmp_path)
    ecc_py.reset_data()
    try:
        assert ecc_py.idb_init("db_ecc.json")
        assert sorted(ecc_py.net_pin_names("n1")) == ["u0/Y", "u1/A"]
        assert sorted(ecc_py.net_pin_names("a")) == ["PIN/a", "u0/A"]

        # Cut u1/A off n1 onto a new net: one call moves the pin.
        assert ecc_py.create_net("n1_eco")
        assert ecc_py.connect_pin_to_net("u1", "A", "n1_eco")
        assert ecc_py.net_pin_names("n1") == ["u0/Y"]
        assert ecc_py.net_pin_names("n1_eco") == ["u1/A"]

        # Reconnecting moves it back; a second detach fails closed.
        assert ecc_py.connect_pin_to_net("u1", "A", "n1")
        assert sorted(ecc_py.net_pin_names("n1")) == ["u0/Y", "u1/A"]
        assert ecc_py.disconnect_pin_from_net("u1", "A")
        assert ecc_py.net_pin_names("n1") == ["u0/Y"]
        assert not ecc_py.disconnect_pin_from_net("u1", "A")
        assert not ecc_py.connect_pin_to_net("missing", "A", "n1")

        # IO pins move like instance pins; net_pin_names spells them PIN/<pin>.
        assert ecc_py.connect_pin_to_net("PIN", "y", "n1")
        assert sorted(ecc_py.net_pin_names("n1")) == ["PIN/y", "u0/Y"]
        assert ecc_py.net_pin_names("y") == ["u1/Y"]
        assert ecc_py.disconnect_pin_from_net("PIN", "y")
    finally:
        ecc_py.reset_data()
