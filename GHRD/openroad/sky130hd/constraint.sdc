# Exploratory single-clock block constraints. Times are in ns.
create_clock -name core_clk -period 16.0 [get_ports clk]
set_clock_uncertainty 0.10 [get_clocks core_clk]
set data_inputs [get_ports {address* read write writedata* valid_in data_in* ready_out}]
set_input_delay -clock core_clk -max 0.50 $data_inputs
set_input_delay -clock core_clk -min 0.00 $data_inputs
set_output_delay -clock core_clk -max 0.50 [all_outputs]
set_output_delay -clock core_clk -min 0.00 [all_outputs]
# Include the external reset timing in this exploratory interface budget.
set_input_delay -clock core_clk -max 0.50 [get_ports rst_n]
set_input_delay -clock core_clk -min 0.00 [get_ports rst_n]
