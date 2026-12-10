#****************************************************************************
# SPDX-License-Identifier: MIT-0
# Copyright(c) 2019-2021 Intel Corporation.
#****************************************************************************
set_time_format -unit ns -decimal_places 3

# ---------------------------------------------------------------
# Base clocks (nguồn vật lý / refclk)
# ---------------------------------------------------------------
create_clock -name MAIN_CLOCK -period 20 [get_ports CLOCK2_50]
create_clock -name EMIF_REF_CLOCK -period "166.6666MHz" [get_ports DDR4_REFCLK_p]

# ---------------------------------------------------------------
# Derive clock sinh ra từ pll_inst (system_clk_100_internal, 100MHz)
# nuôi aes_xts_top_module. Phải đặt NGAY sau create_clock base,
# TRƯỚC mọi false_path/clock_groups.
# ---------------------------------------------------------------
derive_pll_clocks -create_base_clocks
derive_clock_uncertainty

# ---------------------------------------------------------------
# Reset / async input
# ---------------------------------------------------------------
set_false_path -from [get_ports {CPU_RESET_n}]

source ./jtag.sdc

# ---------------------------------------------------------------
# FPGA IO board demo (giữ nguyên)
# ---------------------------------------------------------------
set_false_path -from [get_ports {KEY[*]}] -to *
set_false_path -from [get_ports {SW[*]}]  -to *
set_false_path -from * -to [get_ports {LED[*]}]

set_false_path -from fpga_reset_n_debounced \
    -to {soc_inst|rst_controller_*|altera_reset_synchronizer_int_chain[1]}

set_false_path -from [get_registers {*bist_state*}] -to [get_registers {*u_aes_tweak_gen*}]

set_clock_groups -asynchronous \
    -group {MAIN_CLOCK} \
    -group {pll_inst|*|outclk_0} \
    -group {EMIF_REF_CLOCK}