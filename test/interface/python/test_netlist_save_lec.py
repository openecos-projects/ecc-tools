import gzip

from ecc_tools_bin import ecc_py


def test_lec_export_uses_lef_pin_types(tmp_path):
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
  PIN VDD
    DIRECTION INPUT ;
    USE SIGNAL ;
  END VDD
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
        "module top(inout p, inout g); PAD u(.P(p),.VSS(g),.VDD(p),.NC()); endmodule",
        encoding="utf-8",
    )
    try:
        assert ecc_py.tech_lef_init(str(lef))
        assert ecc_py.verilog_init(str(source), "top")
        output = tmp_path / "top.v.gz"
        assert ecc_py.netlist_save(str(output), lec_clean=True)
        with gzip.open(output, "rt") as stream:
            clean = stream.read()
        assert ".VDD(p)" in clean and ".VSS(" not in clean
        assert ".P(" not in clean and ".NC(" not in clean

        assert ecc_py.netlist_save(str(output))
        with gzip.open(output, "rt") as stream:
            original = stream.read()
        assert ".VSS(g)" in original and ".P(p)" in original and ".NC()" in original
    finally:
        ecc_py.reset_data()
