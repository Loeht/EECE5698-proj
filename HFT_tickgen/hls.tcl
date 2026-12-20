# vitis_hls -f hls.tcl : C simulation + synthesis of krnl_tickgen (checks the II=1 pacer at 300 MHz)
open_project -reset hls_tickgen
set_top krnl_tickgen
add_files src/krnl_tickgen.cpp -cflags "-std=c++14"
add_files -tb tb/krnl_tickgen_tb.cpp -cflags "-std=c++17"
open_solution -reset sol -flow_target vitis
set_part xcu280-fsvh2892-2L-e
create_clock -period 300MHz
csim_design
csynth_design
exit
