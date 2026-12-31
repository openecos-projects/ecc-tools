// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "ieco/design_view.hpp"
#include "ieco/timing_view.hpp"

namespace ieco::test {

// Both timing engines see the same pins, including deliberately misleading
// LEF clock classifications and a receiver sharing a pad with a three-state driver.
inline std::string classificationLef()
{
  std::string lef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO PDBSDU
  CLASS PAD INOUT ; SIZE 1 BY 1 ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN OE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END OE
  PIN PAD DIRECTION INOUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END PAD
  PIN C DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END C
END PDBSDU
MACRO TBUFX1
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END EN
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END TBUFX1
MACRO ARC_ONLY
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END EN
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END ARC_ONLY
MACRO DUAL_TS_Z
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END EN
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.3 0.8 0.4 ; END END Z
END DUAL_TS_Z
MACRO DUAL_TS_Y
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END EN
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.3 0.8 0.4 ; END END Z
END DUAL_TS_Y
MACRO DUAL_EN1
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN EN1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END EN1
  PIN EN2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END EN2
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.3 0.8 0.4 ; END END Z
END DUAL_EN1
MACRO DUAL_EN2
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN EN1 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END EN1
  PIN EN2 DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END EN2
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
  PIN Z DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.3 0.8 0.4 ; END END Z
END DUAL_EN2
MACRO BUF_EN
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END EN
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END BUF_EN
MACRO BUS_ARC_ONLY
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN EN DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END EN
  PIN DATA[0] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END DATA[0]
  PIN DATA[1] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END DATA[1]
  PIN DATA[-1] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.3 0.4 0.4 ; END END DATA[-1]
  PIN DATA\[-1\] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.3 0.6 0.4 ; END END DATA\[-1\]
  PIN DATA_X DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END DATA_X
  PIN DATA[-] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.3 0.8 0.4 ; END END DATA[-]
  PIN DATA_X[0] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.5 0.8 0.6 ; END END DATA_X[0]
END BUS_ARC_ONLY
MACRO BUS_TRI
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A[0] DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A[0]
  PIN A[1] DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END A[1]
  PIN A[2] DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END A[2]
  PIN OE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END OE
  PIN DATA[0] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.3 0.2 0.4 ; END END DATA[0]
  PIN DATA[1] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.3 0.4 0.4 ; END END DATA[1]
  PIN DATA\[2\] DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.3 0.6 0.4 ; END END DATA\[2\]
END BUS_TRI
MACRO EXPR_ONLY
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END EXPR_ONLY
MACRO CORE_MACRO
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END CORE_MACRO
MACRO FF_NOCHK
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END FF_NOCHK
MACRO FF_NOCHK_POS
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END FF_NOCHK_POS
MACRO FF_NOCHK_NEG
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END FF_NOCHK_NEG
MACRO LATCH_NOCHK
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN G DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END G
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END Q
END LATCH_NOCHK
MACRO BUFX1
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END BUFX1
MACRO BUF_MACRO
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END BUF_MACRO
MACRO INVX1
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END INVX1
MACRO DFF_SIGCLK
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END DFF_SIGCLK
MACRO DFF_CLK
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END DFF_CLK
MACRO DFF_HOLD
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END DFF_HOLD
MACRO TIMING_REG_X1
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END TIMING_REG_X1
MACRO TIMING_REG_X2
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END TIMING_REG_X2
MACRO STATETABLE_REG
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END STATETABLE_REG
MACRO CKGT_TABLE
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END E
  PIN ECK DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END ECK
END CKGT_TABLE
MACRO ICG_POS
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN E DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END E
  PIN ECK DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END ECK
END ICG_POS
MACRO MIXED_TIMING_REG
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END Q
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END MIXED_TIMING_REG
)LEF";

  for (const std::string name : {"CHECK_ONLY_X1", "CHECK_ONLY_X2", "OPAQUE_MIN_FF_X1", "OPAQUE_MIN_FF_X2"}) {
    const std::string use = name.starts_with("CHECK_ONLY") ? "CLOCK" : "SIGNAL";
    lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE )LEF" + use + R"LEF( ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END )LEF" + name + "\n";
  }
  for (const std::string name : {"CKBUF_MPW", "ASYM_REG_X1", "ASYM_REG_X2"}) {
    lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END )LEF" + name + "\n";
  }
  return lef + "END LIBRARY\n";
}

inline constexpr char kClassificationDef[] = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN classification ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 0 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 26 ;
  - u_pad PDBSDU + PLACED ( 1000 0 ) N ;
  - u_tri TBUFX1 + PLACED ( 3000 0 ) N ;
  - u_arc ARC_ONLY + PLACED ( 5000 0 ) N ;
  - u_buf BUFX1 + PLACED ( 7000 0 ) N ;
  - u_inv INVX1 + PLACED ( 9000 0 ) N ;
  - u_ff DFF_SIGCLK + PLACED ( 11000 0 ) N ;
  - u_table CKGT_TABLE + PLACED ( 13000 0 ) N ;
  - u_icg ICG_POS + PLACED ( 15000 0 ) N ;
  - u_bus BUS_TRI + PLACED ( 2000 0 ) N ;
  - u_expr EXPR_ONLY + PLACED ( 4000 0 ) N ;
  - u_macro CORE_MACRO + PLACED ( 6000 0 ) N ;
  - u_ff_nochk FF_NOCHK + PLACED ( 8000 0 ) N ;
  - u_latch_nochk LATCH_NOCHK + PLACED ( 10000 0 ) N ;
  - u_buf_en BUF_EN + PLACED ( 12000 0 ) N ;
  - u_bus_arc BUS_ARC_ONLY + PLACED ( 14000 0 ) N ;
  - u_reg STATETABLE_REG + PLACED ( 16000 0 ) N ;
  - u_ff_clk DFF_CLK + PLACED ( 18000 0 ) N ;
  - u_dual_z DUAL_TS_Z + PLACED ( 17000 0 ) N ;
  - u_dual_y DUAL_TS_Y + PLACED ( 19000 0 ) N ;
  - u_timing_reg TIMING_REG_X1 + PLACED ( 0 0 ) N ;
  - u_check CHECK_ONLY_X1 + PLACED ( 0 1000 ) N ;
  - u_mpw CKBUF_MPW + PLACED ( 1000 1000 ) N ;
  - u_asym ASYM_REG_X1 + PLACED ( 2000 1000 ) N ;
  - u_opaque OPAQUE_MIN_FF_X1 + PLACED ( 3000 1000 ) N ;
  - u_mixed MIXED_TIMING_REG + PLACED ( 4000 1000 ) N ;
  - u_buf_macro BUF_MACRO + PLACED ( 5000 1000 ) N ;
END COMPONENTS
PINS 7 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1000 ) N ;
  - en + NET en + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
  - pad_io + NET pad_io + DIRECTION INOUT + USE SIGNAL + PLACED ( 0 3000 ) N ;
  - dout + NET dout + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 0 ) N ;
  - mixed_out + NET mixed_out + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 1000 ) N ;
  - asym_out + NET asym_y + DIRECTION OUTPUT + USE SIGNAL + PLACED ( 20000 2000 ) N ;
END PINS
NETS 37 ;
  - clk ( PIN clk ) ( u_icg CK ) ( u_ff CK ) ( u_ff_nochk CK ) ( u_latch_nochk G )
        ( u_macro CK ) ( u_reg CK ) ( u_ff_clk CK ) ( u_timing_reg CK )
        ( u_check CK ) ( u_opaque CK ) ( u_mixed CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_pad A ) ( u_tri A ) ( u_bus A[0] ) ( u_bus A[1] ) ( u_bus A[2] )
        ( u_expr D ) ( u_ff_nochk D ) ( u_ff D ) ( u_macro D ) ( u_reg D ) ( u_buf A ) ( u_timing_reg D )
        ( u_check D ) ( u_opaque D ) ( u_mpw A ) ( u_asym A ) ( u_mixed A ) ( u_buf_macro A ) ;
  - en ( PIN en ) ( u_pad OE ) ( u_tri EN ) ( u_arc EN ) ( u_bus OE ) ( u_expr CK ) ( u_table E ) ( u_icg E )
       ( u_buf_en EN ) ( u_bus_arc EN ) ( u_dual_z EN ) ( u_dual_y EN ) ;
  - pad_io ( PIN pad_io ) ( u_pad PAD ) ;
  - dout ( PIN dout ) ( u_tri Y ) ;
  - arc_out ( u_arc Y ) ;
  - received ( u_pad C ) ( u_inv A ) ;
  - buffered ( u_buf Y ) ( u_table CK ) ( u_latch_nochk D ) ;
  - macro_buffered ( u_buf_macro Y ) ;
  - inverted ( u_inv Y ) ;
  - q ( u_ff Q ) ;
  - gated_table ( u_table ECK ) ;
  - gated_latch ( u_icg ECK ) ;
  - data0 ( u_bus DATA[0] ) ;
  - data1 ( u_bus DATA[1] ) ;
  - expr_out ( u_expr Q ) ;
  - macro_out ( u_macro Q ) ;
  - ff_nochk_out ( u_ff_nochk Q ) ;
  - latch_nochk_out ( u_latch_nochk Q ) ( u_ff_clk D ) ;
  - buf_en_out ( u_buf_en Y ) ;
  - bus_arc0 ( u_bus_arc DATA[0] ) ;
  - bus_arc1 ( u_bus_arc DATA[1] ) ;
  - bus_arc_neg ( u_bus_arc DATA[-1] ) ;
  - dual_z_y ( u_dual_z Y ) ;
  - dual_z_z ( u_dual_z Z ) ;
  - dual_y_y ( u_dual_y Y ) ;
  - dual_y_z ( u_dual_y Z ) ;
  - bus_other ( u_bus_arc DATA_X ) ;
  - reg_q ( u_reg Q ) ;
  - ff_clk_q ( u_ff_clk Q ) ;
  - timing_reg_q ( u_timing_reg Q ) ;
  - check_q ( u_check Q ) ;
  - mpw_y ( u_mpw Y ) ;
  - asym_y ( u_asym Y ) ( PIN asym_out ) ;
  - opaque_q ( u_opaque Q ) ;
  - mixed_q ( u_mixed Q ) ;
  - mixed_out ( u_mixed Y ) ( PIN mixed_out ) ;
END NETS
END DESIGN
)DEF";

inline constexpr char kClassificationLib[] = R"LIB(library (classification_lib) {
  delay_model : table_lookup;
  time_unit : "1ps";
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  capacitive_load_unit (1, pf);
  slew_lower_threshold_pct_rise : 20.0;
  slew_upper_threshold_pct_rise : 80.0;
  slew_lower_threshold_pct_fall : 20.0;
  slew_upper_threshold_pct_fall : 80.0;
  input_threshold_pct_rise : 50.0;
  input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0;
  output_threshold_pct_fall : 50.0;
  lu_table_template (delay_lut) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("10, 100");
    index_2 ("0.001, 0.050");
  }
  lu_table_template (check_lut) {
    variable_1 : related_pin_transition;
    variable_2 : constrained_pin_transition;
    index_1 ("10, 100");
    index_2 ("10, 100");
  }
  bus_naming_style : "%s[%d]";
  type (signed_bus) {
    base_type : array;
    data_type : bit;
    bit_width : 3;
    bit_from : 1;
    bit_to : -1;
    downto : true;
  }
  type (bus3) {
    base_type : array;
    data_type : bit;
    bit_width : 3;
    bit_from : 2;
    bit_to : 0;
    downto : true;
  }
  cell (PDBSDU) {
    pin (A) { direction : input; }
    pin (OE) { direction : input; }
    pin (PAD) {
      direction : inout; function : "A"; three_state : "!OE";
      timing () { related_pin : "OE"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
      timing () { related_pin : "OE"; timing_type : three_state_disable; timing_sense : negative_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
    pin (C) { direction : output; function : "PAD"; }
  }
  cell (TBUFX1) {
    dont_use : true;
    pin (A) { direction : input; }
    pin (EN) { direction : input; }
    pin (Y) {
      direction : output; function : "A"; three_state : "!EN";
      timing () { related_pin : "EN"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
      timing () { related_pin : "EN"; timing_type : three_state_disable; timing_sense : negative_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
  }
  cell (ARC_ONLY) {
    pin (EN) { direction : input; }
    pin (Y) {
      direction : output; function : "EN";
      timing () { related_pin : "EN"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
  }
  cell (DUAL_TS_Z) {
    pin (EN) { direction : input; }
    pin (Y) { direction : output; function : "EN"; }
    pin (Z) {
      direction : output; function : "EN";
      timing () { related_pin : "EN"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
  }
  cell (DUAL_TS_Y) {
    pin (EN) { direction : input; }
    pin (Y) {
      direction : output; function : "EN";
      timing () { related_pin : "EN"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
    pin (Z) { direction : output; function : "EN"; }
  }
  cell (DUAL_EN1) {
    pin (A) { direction : input; }
    pin (EN1) { direction : input; }
    pin (EN2) { direction : input; }
    pin (Y) { direction : output; function : "A"; }
    pin (Z) {
      direction : output; function : "A";
      timing () { related_pin : "EN1"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
  }
  cell (DUAL_EN2) {
    pin (A) { direction : input; }
    pin (EN1) { direction : input; }
    pin (EN2) { direction : input; }
    pin (Y) { direction : output; function : "A"; }
    pin (Z) {
      direction : output; function : "A";
      timing () { related_pin : "EN2"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
  }
  cell (BUF_EN) {
    pin (EN) { direction : input; }
    pin (Y) { direction : output; function : "EN"; }
  }
  cell (BUS_ARC_ONLY) {
    pin (EN) { direction : input; }
    bus (DATA) {
      bus_type : signed_bus;
      direction : output;
      pin ("DATA[-1]") { direction : output; function : "EN"; }
      pin (DATA[0]) { direction : output; function : "EN"; }
      pin (DATA[1]) { direction : output; function : "EN"; }
      timing () { related_pin : "EN"; timing_type : three_state_enable; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("5, 10", "10, 15"); }
        fall_transition (delay_lut) { values ("5, 10", "10, 15"); }
      }
    }
    pin (DATA_X) { direction : output; function : "EN"; }
    pin ("DATA[-]") { direction : output; function : "EN"; }
    pin ("DATA_X[0]") { direction : output; function : "EN"; }
  }
  cell (BUS_TRI) {
    bus (A) { bus_type : bus3; direction : input; }
    pin (OE) { direction : input; }
    bus (DATA) { bus_type : bus3; direction : output; function : "A"; three_state : "!OE"; }
  }
  cell (EXPR_ONLY) {
    pin (D) { direction : input; }
    pin (CK) { direction : input; }
    pin (Q) { direction : output; function : "D"; three_state : "!CK"; }
  }
  cell (CORE_MACRO) {
    is_macro_cell : true;
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (FF_NOCHK) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (FF_NOCHK_POS) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (FF_NOCHK_NEG) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQN"; }
  }
  cell (LATCH_NOCHK) {
    latch (IQ, IQN) { enable : "G"; data_in : "D"; }
    pin (G) { direction : input; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQ";
      timing () { related_pin : "D"; timing_type : combinational; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("10, 10", "100, 100"); }
        fall_transition (delay_lut) { values ("10, 10", "100, 100"); }
      }
    }
  }
  cell (BUFX1) {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "A";
      timing () { related_pin : "A"; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("40, 90", "40, 90"); }
        fall_transition (delay_lut) { values ("40, 90", "40, 90"); }
      }
    }
  }
  cell (INVX1) {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "!A"; }
  }
  cell (DFF_SIGCLK) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input;
      timing () { related_pin : "CK"; timing_type : setup_rising;
        rise_constraint (check_lut) { values ("10, 15", "15, 20"); }
        fall_constraint (check_lut) { values ("10, 15", "15, 20"); }
      }
    }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (DFF_CLK) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input;
      timing () { related_pin : "CK"; timing_type : setup_rising;
        rise_constraint (check_lut) { values ("20, 25", "25, 30"); }
        fall_constraint (check_lut) { values ("20, 25", "25, 30"); }
      }
    }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (DFF_HOLD) {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input;
      timing () { related_pin : "CK"; timing_type : hold_rising;
        rise_constraint (check_lut) { values ("10, 15", "15, 20"); }
        fall_constraint (check_lut) { values ("10, 15", "15, 20"); }
      }
    }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (STATETABLE_REG) {
    statetable ("CK D", "IQ") { table : "R L : - : L, R H : - : H, ~R - : - : N"; }
    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input; }
    pin (Q) { direction : output; function : "IQ"; }
  }
  cell (CKGT_TABLE) {
    clock_gating_integrated_cell : latch_posedge_precontrol;
    statetable ("CK E", "IQ") { table : "L L : - : L, L H : - : H, H - : - : N"; }
    pin (CK) { direction : input; clock : true; clock_gate_clock_pin : true; }
    pin (E) { direction : input; clock_gate_enable_pin : true; }
    pin (ECK) { direction : output; clock_gate_out_pin : true; function : "CK & IQ";
      timing () { related_pin : "CK"; timing_sense : positive_unate;
        cell_rise (delay_lut) { values ("10, 20", "15, 25"); }
        cell_fall (delay_lut) { values ("10, 20", "15, 25"); }
        rise_transition (delay_lut) { values ("10, 10", "100, 100"); }
        fall_transition (delay_lut) { values ("10, 10", "100, 100"); }
      }
    }
  }
  cell (ICG_POS) {
    clock_gating_integrated_cell : latch_posedge;
    latch (IQ, IQN) { enable : "!CK"; data_in : "E"; }
    pin (CK) { direction : input; clock : true; clock_gate_clock_pin : true; }
    pin (E) { direction : input; clock_gate_enable_pin : true;
      timing () { related_pin : "CK"; timing_type : setup_rising;
        rise_constraint (check_lut) { values ("10, 15", "15, 20"); }
        fall_constraint (check_lut) { values ("10, 15", "15, 20"); }
      }
    }
    pin (ECK) { direction : output; clock_gate_out_pin : true; function : "CK & IQ"; }
  }
})LIB";

inline constexpr char kCheckCoverageSdc[] = R"SDC(create_clock -period 1000 [get_ports clk]
set_input_delay -clock clk 50 [get_ports din]
)SDC";

inline const std::string kClassificationSdc =
    std::string(kCheckCoverageSdc) + "set_output_delay -clock clk 100 [get_ports mixed_out]\n"
                                    "set_output_delay -clock clk 100 [get_ports asym_out]\n";

using Check = void (*)(bool, const std::string&);

// Keep the pin list and state function identical across all check variants.
inline constexpr const char* kCheckMasters[] = {"DFF_RF_BOTH", "DFF_R_ONLY", "DFF_WHEN", "DFF_MIN_A", "DFF_MIN_B"};

inline std::string checkCoverageLef(const std::string& extra_cells = {})
{
  std::string lef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO LINK_BUF
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Y
END LINK_BUF
)LEF";
  for (const std::string name : kCheckMasters) {
    lef += "MACRO " + name + R"LEF(
  CLASS CORE ; SIZE 1 BY 1 ; SITE core ;
  PIN D DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.1 0.1 0.2 0.2 ; END END D
  PIN CK DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.3 0.1 0.4 0.2 ; END END CK
  PIN SE DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0.1 0.6 0.2 ; END END SE
  PIN Q DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.7 0.1 0.8 0.2 ; END END Q
END )LEF" + name + "\n";
  }
  return lef + extra_cells + "END LIBRARY\n";
}

inline constexpr char kCheckCoverageDef[] = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN checks ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 10000 ) ;
ROW ROW_0 core 0 0 N DO 100 BY 1 STEP 200 0 ;
COMPONENTS 3 ;
  - u_ff_a DFF_MIN_A + PLACED ( 1000 0 ) N ;
  - u_ff_b DFF_MIN_B + PLACED ( 3000 0 ) N ;
  - u_buf LINK_BUF + PLACED ( 5000 0 ) N ;
END COMPONENTS
PINS 3 ;
  - clk + NET clk + DIRECTION INPUT + USE CLOCK + PLACED ( 0 0 ) N ;
  - din + NET din + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 1000 ) N ;
  - ctrl + NET ctrl + DIRECTION INPUT + USE SIGNAL + PLACED ( 0 2000 ) N ;
END PINS
NETS 6 ;
  - clk ( PIN clk ) ( u_ff_a CK ) ( u_ff_b CK ) + USE CLOCK ;
  - din ( PIN din ) ( u_ff_a D ) ( u_ff_b D ) ( u_buf A ) ;
  - ctrl ( PIN ctrl ) ( u_ff_a SE ) ( u_ff_b SE ) ;
  - qa ( u_ff_a Q ) ;
  - qb ( u_ff_b Q ) ;
  - y ( u_buf Y ) ;
END NETS
END DESIGN
)DEF";

enum class CheckCoverage { kBoth, kMissingHold, kRiseOnlyHold };

inline std::string checkTimingArc(const std::string& source, const std::string& type, int delay = 20, bool fall = true)
{
  const std::string values = " (delay_lut) { values (\"10, " + std::to_string(delay) + "\", \"15, 35\"); }\n";
  const std::string transition = " (delay_lut) { values (\"10, 20\", \"15, 35\"); }\n";
  std::string arc = "      timing () { related_pin : \"" + source + "\"; timing_type : " + type + ";\n";
  arc += type == "rising_edge" ? "        timing_sense : non_unate;\n" : "        timing_sense : positive_unate;\n";
  arc += "        cell_rise" + values;
  if (fall) arc += "        cell_fall" + values;
  arc += "        rise_transition" + transition;
  if (fall) arc += "        fall_transition" + transition;
  return arc + "      }\n";
}

inline std::string checkConstraints(const std::string& type, bool fall = true, bool conditional = false)
{
  std::string text = "      timing () { related_pin : \"CK\"; timing_type : " + type + ";\n";
  if (conditional) text += "        when : \"SE\";\n";
  text += "        rise_constraint (check_lut) { values (\"10, 15\", \"15, 20\"); }\n";
  if (fall) text += "        fall_constraint (check_lut) { values (\"10, 15\", \"15, 20\"); }\n";
  return text + "      }\n";
}

inline std::string classificationLib(const std::string& library = "classification_lib", bool asymmetric_min = false)
{
  std::string lib = kClassificationLib;
  lib.replace(lib.find("classification_lib"), std::string_view("classification_lib").size(), library);
  lib.resize(lib.rfind('}'));
  for (const std::string name : {"TIMING_REG_X1", "TIMING_REG_X2", "CHECK_ONLY_X1", "CHECK_ONLY_X2",
                                 "OPAQUE_MIN_FF_X1", "OPAQUE_MIN_FF_X2"}) {
    const bool explicit_ff = name.starts_with("OPAQUE_MIN") && !asymmetric_min;
    lib += "  cell (" + name + ") {\n";
    if (explicit_ff) lib += "    ff (IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n";
    lib += R"LIB(    pin (CK) { direction : input; clock : true; }
    pin (D) { direction : input;
)LIB";
    lib += checkConstraints("setup_rising") + checkConstraints("hold_rising");
    lib += "    }\n    pin (Q) { direction : output;\n";
    if (explicit_ff) lib += "      function : \"IQ\";\n";
    if (!name.starts_with("CHECK_ONLY")) lib += checkTimingArc("CK", "rising_edge");
    lib += "    }\n  }\n";
  }
  for (const std::string name : {"ASYM_REG_X1", "ASYM_REG_X2", "CKBUF_MPW", "BUF_MACRO"}) {
    const bool launch = asymmetric_min && name.starts_with("ASYM_REG");
    lib += "  cell (" + name + ") {\n";
    if (name == "BUF_MACRO") lib += "    is_macro_cell : true;\n";
    lib += "    pin (A) { direction : input;\n";
    if (name == "CKBUF_MPW") {
      lib += R"LIB(      timing () { related_pin : "A"; timing_type : min_pulse_width;
        rise_constraint (scalar) { values ("10"); }
        fall_constraint (scalar) { values ("10"); }
      }
)LIB";
    }
    lib += "    }\n    pin (Y) { direction : output;\n";
    if (!launch) lib += "      function : \"A\";\n";
    lib += checkTimingArc("A", launch ? "rising_edge" : "combinational");
    lib += "    }\n  }\n";
  }
  lib += R"LIB(  cell (MIXED_TIMING_REG) {
    pin (CK) { direction : input; clock : true; }
    pin (A) { direction : input; }
    pin (Q) { direction : output;
)LIB";
  lib += checkTimingArc("CK", "rising_edge");
  lib += "    }\n    pin (Y) { direction : output; function : \"A\";\n";
  lib += checkTimingArc("A", "combinational");
  return lib + "    }\n  }\n}\n";
}

inline std::string checkCoverageLib(const std::string& library, bool three_state, CheckCoverage coverage,
                                    int delay = 20, const std::string& extra_cells = {},
                                    const std::string& buffer_arc = {})
{
  // Reuse the classification library's units, thresholds and table templates.
  std::string lib = kClassificationLib;
  lib.resize(lib.find("  bus_naming_style"));
  lib.replace(lib.find("classification_lib"), std::string_view("classification_lib").size(), library);
  lib += R"LIB(  cell (LINK_BUF) {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "A";
)LIB";
  lib += buffer_arc;
  if (three_state) lib += checkTimingArc("A", "three_state_enable", delay);
  lib += "    }\n  }\n";
  for (const std::string name : kCheckMasters) {
    lib += "  cell (" + name + R"LIB() {
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; }
    pin (SE) { direction : input; }
    pin (D) { direction : input;
)LIB";
    lib += checkConstraints("setup_rising", name != "DFF_R_ONLY", name == "DFF_WHEN");
    if (name == "DFF_MIN_A" || (name == "DFF_MIN_B" && coverage != CheckCoverage::kMissingHold))
      lib += checkConstraints("hold_rising", name != "DFF_MIN_B" || coverage != CheckCoverage::kRiseOnlyHold);
    lib += "    }\n    pin (Q) { direction : output; function : \"IQ\"; }\n  }\n";
  }
  return lib + extra_cells + "}\n";
}

inline void checkSequentialPair(const DesignView& dv, const TimingView& tv, Check check,
                                const std::string& a, const std::string& b, bool expected)
{
  const auto first = dv.findMaster(a), second = dv.findMaster(b);
  check(tv.isMasterSequential(first) && tv.isMasterSequential(second), "load " + a + " and " + b);
  auto contains = [&](MasterId from, MasterId to) {
    const auto group = tv.equivMasters(from);
    return std::find(group.begin(), group.end(), to) != group.end();
  };
  check(contains(first, second) == expected && contains(second, first) == expected,
        a + " and " + b + (expected ? " should be equivalent" : " must be isolated"));
}

inline void checkLefClassification(const DesignView& dv, const TimingView& tv, Check check)
{
  for (const auto* name : {"u_ff", "u_ff_nochk", "u_latch_nochk", "u_macro", "u_reg", "u_timing_reg",
                           "u_mixed", "u_asym", "u_opaque"}) {
    const InstId inst = dv.findInst(name);
    check(dv.isInstAlive(inst) && !dv.isInstSequential(inst), std::string(name) + " USE SIGNAL fallback");
  }
  check(!tv.isMasterMacro(dv.findMaster("CORE_MACRO")), "detached macro query");
  check(dv.isInstSequential(dv.findInst("u_ff_clk")), "DFF_CLK USE CLOCK fallback");
  check(dv.isInstSequential(dv.findInst("u_check")), "CHECK_ONLY_X1 USE CLOCK fallback");
  check(dv.isInstSequential(dv.findInst("u_table")) && dv.isInstSequential(dv.findInst("u_icg")), "USE CLOCK fallback");
  const PinId pad = dv.findInstPin(dv.findInst("u_pad"), "PAD");
  check(dv.pinDir(pad) == PinDir::kInout && !tv.isPinThreeState(pad), "detached inout pin query");
}

inline void checkTimingOnlyRegisters(const DesignView& dv, const TimingView& tv, Check check)
{
  check(dv.isInstSequential(dv.findInst("u_timing_reg")), "clock-to-Q arc overrides LEF USE SIGNAL");
  check(dv.isInstSequential(dv.findInst("u_check")), "setup/hold checks preserve LEF USE CLOCK");
  for (const std::string name : {"TIMING_REG_X1", "TIMING_REG_X2", "CHECK_ONLY_X1", "CHECK_ONLY_X2"}) {
    const auto mid = dv.findMaster(name);
    check(tv.isMasterSequential(mid), name + " inferred register");
    check(!tv.isMasterBuffer(mid) && !tv.isMasterInverter(mid), name + " cannot be a repeater");
    check(tv.equivMasters(mid) == std::vector<MasterId>{mid}, name + " lacks an explicit state model");
  }
  const auto mpw = dv.findMaster("CKBUF_MPW");
  check(tv.isMasterBuffer(mpw) && !tv.isMasterSequential(mpw) && !dv.isInstSequential(dv.findInst("u_mpw")),
        "min_pulse_width alone preserves a combinational buffer");
}

inline void checkAsymmetricCorners(const DesignView& dv, const TimingView& tv, Check check)
{
  check(tv.hasDualCorner(), "asymmetric models require two corners");
  check(dv.isInstSequential(dv.findInst("u_asym")) && dv.isInstSequential(dv.findInst("u_opaque")),
        "early register models retain sequential instance boundaries");
  const auto buffers = tv.equivMasters(dv.findMaster("BUFX1"));
  for (const std::string name : {"ASYM_REG_X1", "ASYM_REG_X2", "OPAQUE_MIN_FF_X1", "OPAQUE_MIN_FF_X2"}) {
    const auto mid = dv.findMaster(name);
    check(tv.isMasterSequential(mid) && !tv.isMasterBuffer(mid) && !tv.isMasterInverter(mid),
          name + " must preserve the register boundary across corners");
    check(tv.equivMasters(mid) == std::vector<MasterId>{mid}, name + " must be isolated across corners");
    check(std::find(buffers.begin(), buffers.end(), mid) == buffers.end(), "BUFX1 cannot resize to " + name);
  }

  const auto inst = dv.findInst("u_asym");
  const auto a = dv.findInstPin(inst, "A"), y = dv.findInstPin(inst, "Y");
  PinId out = kInvalidId;
  for (auto pin : dv.netPins(dv.findNet("asym_y"))) {
    if (dv.pinIsIoPort(pin) && dv.pinName(pin) == "asym_out") out = pin;
  }
  check(dv.isPinAlive(out), "asym_y drives asym_out");
  constexpr auto late = CornerMode::kLate;
  for (auto rf : {RiseFall::kRise, RiseFall::kFall}) {
    const float input = tv.pinArrival(a, late, rf);
    check(std::isfinite(input), "asymmetric A receives input delay");
    for (auto pin : {y, out}) {
      const float arrival = tv.pinArrival(pin, late, rf);
      check(std::isfinite(arrival) && arrival > 50e-12f && arrival > input,
            "early launch must preserve late A -> Y -> asym_out arrival");
      check(std::isfinite(tv.pinSlew(pin, late, rf)), "finite late slew on asymmetric data path");
      check(std::abs(tv.pinSlack(pin, late, rf) - (900e-12f - arrival)) < 1e-12f,
            "asym_out setup requirement reaches the late data path");
    }
  }
}

inline void checkMixedTimingRegister(const DesignView& dv, const TimingView& tv, Check check)
{
  const auto inst = dv.findInst("u_mixed");
  const auto ck = dv.findInstPin(inst, "CK"), q = dv.findInstPin(inst, "Q");
  const auto a = dv.findInstPin(inst, "A"), y = dv.findInstPin(inst, "Y");
  PinId out = kInvalidId;
  for (auto pin : dv.netPins(dv.findNet("mixed_out"))) {
    if (dv.pinIsIoPort(pin)) out = pin;
  }
  check(dv.isPinAlive(out) && tv.isMasterSequential(dv.instMaster(inst)) && dv.isInstSequential(inst),
        "mixed macro has a clocked output and a connected bypass");
  check(tv.isStartpointPin(q) && !tv.isStartpointPin(y), "only mixed Q launches data");
  auto check_arc = [&](PinId from, PinId to, bool comb) {
    const auto arcs = tv.pinFaninArcs(to);
    check(arcs.size() == 1 && arcs.front().from_pin == from && !arcs.front().is_wire &&
              arcs.front().is_combinational == comb, comb ? "mixed A -> Y data arc" : "mixed CK -> Q launch arc");
  };
  check_arc(ck, q, false);
  check_arc(a, y, true);
  constexpr auto late = CornerMode::kLate;
  for (auto rf : {RiseFall::kRise, RiseFall::kFall}) {
    const float launch = tv.pinArrival(q, late, rf);
    check(std::isfinite(launch) && launch > 0, "mixed CK -> Q has a launch delay");
    const float arrival = tv.pinArrival(y, late, rf);
    check(std::isfinite(arrival) && arrival > 50e-12f && arrival > tv.pinArrival(a, late, rf) &&
              std::abs(tv.pinArrival(out, late, rf) - arrival) < 1e-12f, "mixed A -> Y reaches mixed_out");
    check(std::isfinite(tv.pinSlew(y, late, rf)) && tv.pinSlew(y, late, rf) > 0, "mixed Y has propagated slew");
    // 1000 ps period less the 100 ps output delay, with no wire delay on mixed_out.
    for (auto pin : {a, y, out}) {
      check(std::abs(tv.pinSlack(pin, late, rf) - (900e-12f - arrival)) < 1e-12f,
            "mixed_out setup requirement propagates through Y back to A");
    }
  }
}

inline void checkLibertyClassification(const DesignView& dv, const TimingView& tv, Check check)
{
  checkTimingOnlyRegisters(dv, tv, check);
  for (const auto* name : {"u_ff", "u_ff_clk", "u_ff_nochk", "u_latch_nochk", "u_macro", "u_reg"}) {
    const InstId inst = dv.findInst(name);
    check(dv.isInstSequential(inst) && tv.isMasterSequential(dv.instMaster(inst)), std::string(name) + " Liberty sequential");
  }
  check(!tv.isMasterClockGating(dv.findMaster("STATETABLE_REG")), "statetable register is not a clock gate");
  const MasterId m_macro = dv.findMaster("CORE_MACRO");
  const MasterId m_buf = dv.findMaster("BUFX1");
  const MasterId m_buf_en = dv.findMaster("BUF_EN");
  const MasterId m_arc = dv.findMaster("ARC_ONLY");
  check(dv.isMasterCore(m_macro) && tv.isMasterMacro(m_macro), "Liberty macro with LEF CLASS CORE");
  check(tv.isMasterBuffer(m_buf) && !tv.isMasterMacro(m_buf), "ordinary buffer is not a macro");
  const auto buf_macro = dv.findMaster("BUF_MACRO");
  const auto inst = dv.findInst("u_buf_macro");
  check(dv.isInstAlive(inst) && dv.instMaster(inst) == buf_macro && dv.isMasterCore(buf_macro) && tv.isMasterMacro(buf_macro),
        "BUF_MACRO is a Liberty macro with LEF CLASS CORE");
  check(!tv.isMasterBuffer(buf_macro) && !tv.isMasterInverter(buf_macro), "BUF_MACRO cannot act as a repeater");
  check(!tv.isMasterSequential(buf_macro) && !dv.isInstSequential(inst), "BUF_MACRO remains combinational");
  check(tv.equivMasters(buf_macro) == std::vector<MasterId>{buf_macro}, "BUF_MACRO cannot be resized");
  const auto buffers = tv.equivMasters(m_buf);
  check(std::find(buffers.begin(), buffers.end(), buf_macro) == buffers.end(), "BUFX1 cannot resize to BUF_MACRO");
  check(!tv.isMasterMacro(kInvalidId), "invalid macro query");
  check(!tv.isMasterBuffer(m_arc) && !tv.isMasterInverter(m_arc), "three-state arcs preclude a repeater");
  check(tv.isMasterBuffer(m_buf_en) && !tv.isMasterThreeState(m_buf_en), "ordinary EN-to-Y buffer");
  const auto buf_equiv = tv.equivMasters(m_buf_en);
  const auto arc_equiv = tv.equivMasters(m_arc);
  check(std::find(buf_equiv.begin(), buf_equiv.end(), m_arc) == buf_equiv.end(), "BUF_EN cannot resize to ARC_ONLY");
  check(std::find(arc_equiv.begin(), arc_equiv.end(), m_buf_en) == arc_equiv.end(), "ARC_ONLY cannot resize to BUF_EN");
  check(tv.isMasterSequential(dv.findMaster("ICG_POS")), "latch ICG has a sequential Liberty model");
  check(tv.isMasterSequential(dv.findMaster("CKGT_TABLE")), "statetable ICG has a sequential Liberty model");
  for (const auto* name : {"u_table", "u_icg"}) {
    const InstId icg = dv.findInst(name);
    check(tv.isMasterClockGating(dv.instMaster(icg)), std::string(name) + " clock gate");
    check(!dv.isInstSequential(icg), std::string(name) + " must be excluded from sequential instances");
  }

  auto check_pin = [&](const char* inst, const char* term, bool expected) {
    const PinId pin = dv.findInstPin(dv.findInst(inst), term);
    check(dv.isPinAlive(pin) && tv.isPinThreeState(pin) == expected, std::string("three-state classification of ") + inst + "/" + term);
  };
  for (const auto* master : {"PDBSDU", "TBUFX1", "ARC_ONLY", "BUS_ARC_ONLY", "BUS_TRI", "EXPR_ONLY"}) {
    check(tv.isMasterThreeState(dv.findMaster(master)), std::string(master) + " three-state master");
  }
  check_pin("u_pad", "PAD", true);
  check_pin("u_pad", "A", false);
  check_pin("u_pad", "OE", false);
  check_pin("u_pad", "C", false);
  check_pin("u_tri", "Y", true);
  check_pin("u_tri", "A", false);
  check_pin("u_tri", "EN", false);
  check_pin("u_arc", "Y", true);
  check_pin("u_arc", "EN", false);
  check_pin("u_dual_z", "Y", false);
  check_pin("u_dual_z", "Z", true);
  check_pin("u_dual_y", "Y", true);
  check_pin("u_dual_y", "Z", false);
  check_pin("u_bus_arc", "DATA[-1]", true);
  check_pin("u_bus_arc", R"(DATA\[-1\])", true);
  check_pin("u_bus_arc", "DATA[0]", true);
  check_pin("u_bus_arc", "DATA[1]", true);
  check_pin("u_bus_arc", "EN", false);
  check_pin("u_bus_arc", "DATA_X", false);
  check_pin("u_bus_arc", "DATA[-]", false);
  check_pin("u_bus_arc", "DATA_X[0]", false);
  check_pin("u_bus", "DATA[0]", true);
  check_pin("u_bus", "DATA[1]", true);
  // Leave this LEF terminal unconnected because DEF strips its escapes.
  check_pin("u_bus", R"(DATA\[2\])", true);
  check_pin("u_bus", "OE", false);
  check_pin("u_bus", "A[0]", false);
  check_pin("u_expr", "Q", true);
  check_pin("u_expr", "D", false);
  check_pin("u_expr", "CK", false);
  for (const auto* name : {"u_buf", "u_inv"}) {
    check_pin(name, "A", false);
    check_pin(name, "Y", false);
  }
  for (const auto* name : {"pad_io", "din", "dout"}) {
    PinId port = kInvalidId;
    for (PinId pin : dv.netPins(dv.findNet(name))) {
      if (dv.pinIsIoPort(pin))
        port = pin;
    }
    check(dv.isPinAlive(port) && tv.isPinThreeState(port) == (std::string_view(name) == "pad_io"),
          std::string("three-state classification of top-level ") + name);
  }
  check(!tv.isPinThreeState(kInvalidId), "invalid pin query");
}

inline void checkSurvivingTimingView(const DesignView& dv, TimingView& tv, Check check)
{
  // Check before an incremental update could republish the surviving view's models.
  check(dv.isInstSequential(dv.findInst("u_ff")), "DFF_SIGCLK lost its Liberty override");
  check(!dv.isInstSequential(dv.findInst("u_icg")), "ICG_POS reverted to USE CLOCK");
  tv.updateIncremental();
  checkLibertyClassification(dv, tv, check);
}

inline void checkResizeEquivalence(const DesignView& dv, const TimingView& tv, Check check)
{
  const auto positive = dv.findMaster("FF_NOCHK_POS");
  const auto negative = dv.findMaster("FF_NOCHK_NEG");
  const auto tri_y = dv.findMaster("DUAL_TS_Y");
  const auto tri_z = dv.findMaster("DUAL_TS_Z");
  check(tv.isMasterSequential(positive) && tv.isMasterSequential(negative), "both unchecked FF models loaded");
  check(tv.isMasterThreeState(tri_y) && tv.isMasterThreeState(tri_z), "both dual-output three-state models loaded");
  auto equivalent = [&](MasterId from, MasterId to) {
    const auto candidates = tv.equivMasters(from);
    return std::find(candidates.begin(), candidates.end(), to) != candidates.end();
  };
  for (const auto* name : {"DUAL_EN1", "DUAL_EN2"}) {
    const auto master = dv.findMaster(name);
    check(tv.isMasterThreeState(master) && tv.equivMasters(master) == std::vector<MasterId>{master},
          std::string(name) + " cannot resize across different enables on Z");
  }
  const auto checked = dv.findMaster("DFF_SIGCLK");
  const auto unchecked = dv.findMaster("FF_NOCHK");
  const auto hold = dv.findMaster("DFF_HOLD");
  check(!equivalent(checked, unchecked), "a setup check must not disappear during resize");
  check(tv.equivMasters(unchecked) == std::vector<MasterId>{unchecked} && !equivalent(positive, unchecked),
        "unchecked FFs remain isolated even with identical functions");
  check(tv.isMasterSequential(hold) && !equivalent(checked, hold) && !equivalent(hold, checked),
        "setup and hold coverage are not interchangeable");
  check(equivalent(checked, dv.findMaster("DFF_CLK")), "matching setup coverage permits resizing");
  check(!equivalent(positive, negative) && !equivalent(negative, positive), "FF resize must preserve Q polarity");
  check(!equivalent(tri_y, tri_z) && !equivalent(tri_z, tri_y), "resize must preserve three-state destinations");
}

inline void checkResizeEndpoints(DesignView& dv, TimingView& tv, Check check)
{
  const auto ff = dv.findInst("u_ff");
  const auto data = dv.findInstPin(ff, "D");
  const auto unchecked = dv.findInstPin(dv.findInst("u_ff_nochk"), "D");
  // OpenSTA can also report an unconstrained sink with no fanout as an endpoint.
  const bool unchecked_endpoint = tv.isEndpointPin(unchecked);
  auto setup_slack = [&]() {
    check(tv.isEndpointPin(data) && tv.isEndpointPin(unchecked) == unchecked_endpoint,
          "resize must preserve checked and unchecked endpoint classification");
    const float slack = tv.pinSlack(data, CornerMode::kLate, RiseFall::kRise);
    check(std::isfinite(slack), "u_ff/D must retain a finite setup slack");
    return slack;
  };
  const float original = setup_slack();
  check(dv.replaceMaster(ff, dv.findMaster("DFF_CLK")), "resize to a compatible checked FF");
  tv.updateIncremental();
  const float incremental = setup_slack();
  check(incremental < original - 5e-12f, "resize must apply the larger setup constraint");
  tv.syncFromAuthoritativeSta();
  check(std::abs(setup_slack() - incremental) < 1e-12f, "full and incremental setup slack must agree");
  check(dv.replaceMaster(ff, dv.findMaster("DFF_SIGCLK")), "restore original checked FF");
  tv.updateIncremental();
  check(std::abs(setup_slack() - original) < 1e-12f, "restoring the FF must restore setup slack");
}

inline void checkClassificationEdits(DesignView& dv, const TimingView& tv, Check check)
{
  // Both masters have the same terminals, so Q keeps its identity across swaps.
  const MasterId expr = dv.findMaster("EXPR_ONLY");
  const InstId inst = dv.createInst("u_swap", expr, {17000, 0});
  const PinId q = dv.findInstPin(inst, "Q");
  check(!dv.isInstSequential(inst) && tv.isPinThreeState(q), "initial three-state driver");
  check(dv.replaceMaster(inst, dv.findMaster("FF_NOCHK")), "swap driver to flip-flop");
  check(dv.isInstSequential(inst) && dv.isPinAlive(q) && !tv.isPinThreeState(q), "flip-flop after master swap");
  check(dv.replaceMaster(inst, expr), "swap flip-flop back to driver");
  check(!dv.isInstSequential(inst) && tv.isPinThreeState(q), "three-state driver after master swap");
  check(dv.destroyInst(inst) && !dv.isPinAlive(q) && !tv.isPinThreeState(q), "destroyed three-state pin");

  // Liberty classifies both as sequential. Their opposite LEF fallbacks become
  // observable when the models go missing or timing detaches.
  check(dv.replaceMaster(dv.findInst("u_ff"), dv.findMaster("DFF_CLK")), "replace signal CK with clock CK");
  check(dv.replaceMaster(dv.findInst("u_ff_clk"), dv.findMaster("DFF_SIGCLK")), "replace clock CK with signal CK");
  check(dv.isInstSequential(dv.findInst("u_ff")) && dv.isInstSequential(dv.findInst("u_ff_clk")), "Liberty after DFF swaps");
}

inline void checkSwappedFallback(const DesignView& dv, Check check)
{
  const InstId ff = dv.findInst("u_ff");
  const InstId ff_clk = dv.findInst("u_ff_clk");
  check(dv.instMaster(ff) == dv.findMaster("DFF_CLK") && dv.isInstSequential(ff), "replacement DFF_CLK uses CLOCK fallback");
  check(dv.instMaster(ff_clk) == dv.findMaster("DFF_SIGCLK") && !dv.isInstSequential(ff_clk),
        "replacement DFF_SIGCLK uses SIGNAL fallback");
}

inline void checkMissingMaster(const DesignView& dv, const TimingView& tv, Check check)
{
  check(!tv.isMasterSequential(dv.findMaster("DFF_CLK")) && !tv.isMasterSequential(dv.findMaster("DFF_SIGCLK")),
        "both swapped Liberty models are missing");
  checkSwappedFallback(dv, check);
  check(dv.isInstSequential(dv.findInst("u_ff_nochk")), "remaining Liberty model still overrides LEF");
}

inline void checkDetachedEdits(DesignView& dv, const TimingView& tv, Check check)
{
  checkSwappedFallback(dv, check);
  const MasterId signal = dv.findMaster("DFF_SIGCLK");
  const MasterId clock = dv.findMaster("DFF_CLK");
  const auto tx = dv.beginTransaction();
  const InstId created = dv.createInst("u_created_clk", clock, {17000, 0});
  check(dv.isInstAlive(created) && dv.isInstSequential(created), "created DFF_CLK uses CLOCK fallback");
  check(dv.replaceMaster(dv.findInst("u_ff"), signal), "detached swap to DFF_SIGCLK");
  check(dv.replaceMaster(dv.findInst("u_ff_clk"), clock), "detached swap to DFF_CLK");
  checkLefClassification(dv, tv, check);
  dv.rollbackTransaction(tx);
  check(!dv.isInstAlive(created), "rollback removes created DFF_CLK");
  checkSwappedFallback(dv, check);
}

}  // namespace ieco::test
