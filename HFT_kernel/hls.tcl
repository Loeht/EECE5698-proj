# vitis_hls -f hls.tcl : C simulation + synthesis of krnl_hft (baseline numbers for comparing optimizations)
open_project -reset hls_hft
set_top krnl_hft
add_files src/kernel_hft.cpp -cflags "-std=c++14"
add_files -tb tb/krnl_hft_tb.cpp -cflags "-std=c++17"
add_files -tb ../HFT_tickgen/data/AMD_sip_2026-12-10_0930-0945.csv
open_solution -reset sol -flow_target vitis
set_part xcu280-fsvh2892-2L-e
create_clock -period 300MHz
csim_design
csynth_design
exit
