transcript on
if {[file exists rtl_work]} {
	vdel -lib rtl_work -all
}
vlib rtl_work
vmap work rtl_work

vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/ghash_core.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/gf_mult_128.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/auth_pair_buffer.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_xts_top_module.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_sub_bytes.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_setup_engine.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_sbox_logic.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_round_transforms.v}
vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/rtl/aes_pipeline_cores.v}

vlog  -work work +incdir+C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/tb {C:/Users/Lytn04/Desktop/Agilex_5/XTS_TEST/tb/tb_aes_xts_top.v}

vsim -t 1ps -L altera_ver -L lpm_ver -L sgate_ver -L altera_mf_ver -L altera_lnsim_ver -L cyclonev_ver -L cyclonev_hssi_ver -L cyclonev_pcie_hip_ver -L rtl_work -L work -voptargs="+acc"  tb_aes_xts_top

add wave *
view structure
view signals
run -all
