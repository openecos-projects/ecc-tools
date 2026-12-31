import gzip

import pytest
from ecc_tools_bin import ecc_py


def test_lec_export_uses_only_declared_pg_pins(tmp_path):
    lef = tmp_path / "cells.lef"
    lef.write_text(
        """VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MACRO PAD
  CLASS BLOCK ;
  SIZE 1 BY 1 ;
  PIN P
    DIRECTION INOUT ;
    USE POWER ;
  END P
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
  END VSS
  PIN NC
    DIRECTION OUTPUT ;
    USE SIGNAL ;
  END NC
END PAD
END LIBRARY
""",
        encoding="utf-8",
    )
    source = tmp_path / "top.v"
    source.write_text(
        "module top(inout p, inout g); PAD u(.P(p),.VSS(g),.NC()); endmodule",
        encoding="utf-8",
    )
    lib = tmp_path / "pad.lib"
    lib.write_text(
        """library (pads) {
          delay_model : table_lookup;
          time_unit : "1ns";
          capacitive_load_unit (1,pf);
          cell (PAD) {
            pg_pin (P) { pg_type : primary_power; }
            pin (NC) { direction : output; }
          }
        }""",
        encoding="utf-8",
    )
    try:
        assert ecc_py.tech_lef_init(str(lef))
        assert ecc_py.verilog_init(str(source), "top")
        output = tmp_path / "top.v.gz"
        assert ecc_py.netlist_save(str(output), lec_clean=True, liberty_files=[str(lib)])
        with gzip.open(output, "rt") as stream:
            clean = stream.read()
        assert ".VSS(g)" in clean
        assert ".P(" not in clean and ".NC(" not in clean

        assert ecc_py.netlist_save(str(output))
        with gzip.open(output, "rt") as stream:
            original = stream.read()
        assert ".P(p)" in original and ".NC()" in original

        with pytest.raises(RuntimeError, match="Liberty"):
            ecc_py.netlist_save(str(output), lec_clean=True, liberty_files=[str(tmp_path / "absent.lib")])
        with gzip.open(output, "rt") as stream:
            assert stream.read() == original
    finally:
        ecc_py.reset_data()
