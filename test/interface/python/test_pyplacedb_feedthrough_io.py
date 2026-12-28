from pathlib import Path
from textwrap import dedent

from ecc_tools_bin import ecc_py


def _write_feedthrough_design(tmp_path: Path) -> dict[str, Path]:
    tech_lef = tmp_path / "tech.lef"
    tech_lef.write_text(
        dedent(
            """
            VERSION 5.8 ;
            UNITS
              DATABASE MICRONS 1000 ;
            END UNITS
            LAYER METAL1
              TYPE ROUTING ;
              DIRECTION HORIZONTAL ;
              PITCH 0.4 ;
              WIDTH 0.1 ;
              SPACING 0.1 ;
              RESISTANCE RPERSQ 0.1 ;
              CAPACITANCE CPERSQDIST 0.0001 ;
              EDGECAPACITANCE 0.0001 ;
            END METAL1
            LAYER METAL2
              TYPE ROUTING ;
              DIRECTION VERTICAL ;
              PITCH 0.4 ;
              WIDTH 0.1 ;
              SPACING 0.1 ;
              RESISTANCE RPERSQ 0.1 ;
              CAPACITANCE CPERSQDIST 0.0001 ;
              EDGECAPACITANCE 0.0001 ;
            END METAL2
            SITE SC9T_site
              CLASS CORE ;
              SIZE 0.2 BY 1.8 ;
              SYMMETRY X Y ;
            END SC9T_site
            MACRO BUFX1_9TSVT
              CLASS CORE ;
              ORIGIN 0 0 ;
              SIZE 0.8 BY 1.8 ;
              SYMMETRY X Y ;
              SITE SC9T_site ;
              PIN A
                DIRECTION INPUT ;
                USE SIGNAL ;
                PORT
                  LAYER METAL1 ;
                    RECT 0.1 0.1 0.2 0.2 ;
                END
              END A
              PIN Y
                DIRECTION OUTPUT ;
                USE SIGNAL ;
                PORT
                  LAYER METAL1 ;
                    RECT 0.7 0.1 0.8 0.2 ;
                END
              END Y
            END BUFX1_9TSVT
            MACRO DFFQX1_9TSVT
              CLASS CORE ;
              ORIGIN 0 0 ;
              SIZE 4.0 BY 1.8 ;
              SYMMETRY X Y ;
              SITE SC9T_site ;
              PIN CK
                DIRECTION INPUT ;
                USE CLOCK ;
                PORT
                  LAYER METAL1 ;
                    RECT 0.1 0.1 0.2 0.2 ;
                END
              END CK
              PIN D
                DIRECTION INPUT ;
                USE SIGNAL ;
                PORT
                  LAYER METAL1 ;
                    RECT 0.5 0.1 0.6 0.2 ;
                END
              END D
              PIN Q
                DIRECTION OUTPUT ;
                USE SIGNAL ;
                PORT
                  LAYER METAL1 ;
                    RECT 1.6 0.1 1.7 0.2 ;
                END
              END Q
            END DFFQX1_9TSVT
            END LIBRARY
            """
        ),
        encoding="utf-8",
    )

    cells_lib = tmp_path / "cells.lib"
    cells_lib.write_text(
        dedent(
            """
            library (feedthrough_test) {
              delay_model : table_lookup;
              time_unit : "1ns";
              capacitive_load_unit (1,pf);
              voltage_unit : "1V";
              nom_voltage : 1.2;
              slew_lower_threshold_pct_rise : 30.0;
              slew_upper_threshold_pct_rise : 70.0;
              slew_lower_threshold_pct_fall : 30.0;
              slew_upper_threshold_pct_fall : 70.0;
              input_threshold_pct_rise : 50.0;
              output_threshold_pct_rise : 50.0;
              input_threshold_pct_fall : 50.0;
              output_threshold_pct_fall : 50.0;
              cell (BUFX1_9TSVT) {
                area : 1.44;
                pin (A) {
                  direction : input;
                  capacitance : 0.01;
                }
                pin (Y) {
                  direction : output;
                  function : "A";
                  timing () {
                    related_pin : "A";
                    timing_sense : positive_unate;
                    cell_rise (scalar) { values("0.05"); }
                    cell_fall (scalar) { values("0.05"); }
                    rise_transition (scalar) { values("0.02"); }
                    fall_transition (scalar) { values("0.02"); }
                  }
                }
              }
              cell (DFFQX1_9TSVT) {
                area : 7.2;
                ff (IQ, IQN) {
                  clocked_on : "CK";
                  next_state : "D";
                }
                pin (CK) {
                  direction : input;
                  clock : true;
                  capacitance : 0.01;
                }
                pin (D) {
                  direction : input;
                  capacitance : 0.01;
                  timing () {
                    related_pin : "CK";
                    timing_type : setup_rising;
                    rise_constraint (scalar) { values("0.05"); }
                    fall_constraint (scalar) { values("0.05"); }
                  }
                  timing () {
                    related_pin : "CK";
                    timing_type : hold_rising;
                    rise_constraint (scalar) { values("0.02"); }
                    fall_constraint (scalar) { values("0.02"); }
                  }
                }
                pin (Q) {
                  direction : output;
                  function : "IQ";
                  timing () {
                    related_pin : "CK";
                    timing_type : rising_edge;
                    timing_sense : non_unate;
                    cell_rise (scalar) { values("0.10"); }
                    cell_fall (scalar) { values("0.10"); }
                    rise_transition (scalar) { values("0.02"); }
                    fall_transition (scalar) { values("0.02"); }
                  }
                }
              }
            }
            """
        ),
        encoding="utf-8",
    )

    design_def = tmp_path / "feedthrough.def"
    design_def.write_text(
        dedent(
            """
            VERSION 5.8 ;
            DESIGN feedthrough_top ;
            UNITS DISTANCE MICRONS 1000 ;
            DIEAREA ( 0 0 ) ( 10000 3600 ) ;
            ROW R0 SC9T_site 0 0 N DO 50 BY 1 STEP 200 0 ;
            ROW R1 SC9T_site 0 1800 FS DO 50 BY 1 STEP 200 0 ;
            COMPONENTS 2 ;
            - u_buf BUFX1_9TSVT + PLACED ( 2000 0 ) N ;
            - u_ff DFFQX1_9TSVT + PLACED ( 4000 0 ) N ;
            END COMPONENTS
            PINS 6 ;
            - clk + NET clk + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 400 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            - in_a + NET in_a + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 800 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            - out_a + NET out_a + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 9900 800 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            - aux_i + NET aux_i + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1800 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            - aux_o + NET aux_i + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 9900 1800 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            - dangling_o + NET n_dangling + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 9900 2400 ) N + LAYER METAL1 ( -50 -50 ) ( 50 50 ) ;
            END PINS
            NETS 6 ;
            - clk ( PIN clk ) ( u_ff CK ) ;
            - in_a ( PIN in_a ) ( u_buf A ) ;
            - n_buf ( u_buf Y ) ( u_ff D ) ;
            - out_a ( u_ff Q ) ( PIN out_a ) ;
            - aux_i ( PIN aux_i ) ( PIN aux_o ) ;
            - n_dangling ( PIN dangling_o ) ;
            END NETS
            END DESIGN
            """
        ),
        encoding="utf-8",
    )

    design_v = tmp_path / "feedthrough.v"
    design_v.write_text(
        dedent(
            """
            module feedthrough_top (
              input clk,
              input in_a,
              output out_a,
              input aux_i,
              output aux_o,
              output dangling_o
            );
              wire n_buf;
              BUFX1_9TSVT u_buf (.A(in_a), .Y(n_buf));
              DFFQX1_9TSVT u_ff (.CK(clk), .D(n_buf), .Q(out_a));
              assign aux_o = aux_i;
            endmodule
            """
        ),
        encoding="utf-8",
    )

    design_sdc = tmp_path / "feedthrough.sdc"
    design_sdc.write_text(
        dedent(
            """
            create_clock -name core_clk -period 10.0 [get_ports clk]
            set_input_delay -clock core_clk 1.0 [get_ports {in_a aux_i}]
            set_output_delay -clock core_clk 1.5 [get_ports {out_a aux_o}]
            """
        ),
        encoding="utf-8",
    )

    return {
        "tech_lef": tech_lef,
        "lib": cells_lib,
        "def": design_def,
        "verilog": design_v,
        "sdc": design_sdc,
        "sta_dir": tmp_path / "sta_work",
    }


def test_pyplacedb_omits_feedthrough_io_net_without_sta(tmp_path: Path):
    design = _write_feedthrough_design(tmp_path)
    try:
        assert ecc_py.tech_lef_init(str(design["tech_lef"]))
        assert ecc_py.def_init(str(design["def"]))
        place_db = ecc_py.pydb(
            db=ecc_py.get_dmInst(),
            numRoutingGridsX=2,
            numRoutingGridsY=2,
            with_routability=False,
            with_sta=False,
            include_m2_pg_rail_blockage=False,
            include_m2_pg_rail_density=False,
        )
        net_names = {str(name) for name in place_db.net_names}
        assert "in_a" in net_names
        assert "aux_i" not in net_names
        assert "n_dangling" not in net_names
    finally:
        ecc_py.reset_data()


def test_pyplacedb_retains_feedthrough_io_net_with_sta(tmp_path: Path):
    design = _write_feedthrough_design(tmp_path)
    design["sta_dir"].mkdir(parents=True, exist_ok=True)
    sta_started = False
    try:
        assert ecc_py.tech_lef_init(str(design["tech_lef"]))
        assert ecc_py.def_init(str(design["def"]))
        assert ecc_py.verilog_init(str(design["verilog"]), "feedthrough_top")
        assert ecc_py.lib_init([str(design["lib"])])
        assert ecc_py.sdc_init(str(design["sdc"]))
        assert ecc_py.init_sta(
            "",
            {
                "-max_paths": "20",
                "-output_timing_features": "0",
                "-output_timing_reports": "0",
                "-temp_directory_path": str(design["sta_dir"]),
                "-thread_number": "1",
                "-timing_path_limit": "20",
            },
        )
        sta_started = True
        assert ecc_py.prepare_timing_model()
        assert ecc_py.run_sta()

        place_db = ecc_py.pydb(
            db=ecc_py.get_dmInst(),
            numRoutingGridsX=2,
            numRoutingGridsY=2,
            with_routability=False,
            with_sta=True,
            include_m2_pg_rail_blockage=False,
            include_m2_pg_rail_density=False,
            timing_model_only=True,
        )

        net_names = [str(name) for name in place_db.net_names]
        pin_names = [str(name) for name in place_db.pin_names]
        assert "aux_i" in net_names
        assert "n_dangling" not in net_names
        assert "aux_i" in pin_names
        assert "aux_o" in pin_names
        assert "dangling_o" not in pin_names

        aux_net_id = net_names.index("aux_i")
        aux_in_id = pin_names.index("aux_i")
        aux_out_id = pin_names.index("aux_o")
        assert set(place_db.net2pin_map[aux_net_id]) == {aux_in_id, aux_out_id}
        assert aux_out_id in set(place_db.end_points)
        sparse_arrays = place_db.timing_sparse["arrays"]
        assert len(sparse_arrays["check_index"]) >= 2
        checked_pins = {
            int(sparse_arrays["state_pin"][int(row[0])])
            for row in sparse_arrays["check_index"]
        }
        assert aux_out_id in checked_pins
    finally:
        if sta_started:
            ecc_py.destroy_sta()
        ecc_py.reset_data()
