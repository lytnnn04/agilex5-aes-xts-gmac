# Display format for the top-level self-checking testbench.
delete wave *
foreach sig {clk rst_n check_xts_outputs is_dec_phase} {
    add wave -position end sim:/tb_aes_xts_top/$sig
}
foreach sig {valid_in ready_in data_in} {
    add wave -position end -radix hexadecimal sim:/tb_aes_xts_top/$sig
}
foreach sig {valid_out ready_out data_out} {
    add wave -position end -radix hexadecimal sim:/tb_aes_xts_top/$sig
}
foreach sig {block_out_idx stalled_output_cycles pass_count fail_count} {
    add wave -position end -radix unsigned sim:/tb_aes_xts_top/$sig
}
foreach sig {address read write writedata readdata} {
    add wave -position end -group {CSR transactions} -radix hexadecimal sim:/tb_aes_xts_top/$sig
}
configure wave -signalnamewidth 1
wave zoom full
