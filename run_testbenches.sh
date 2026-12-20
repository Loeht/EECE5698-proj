#!/bin/bash
# Builds and runs the krnl_hft and krnl_tickgen testbenches with g++ (C simulation only, no synthesis).
# Usage: ./run_testbenches.sh
cd "$(dirname "$0")"

HLS_INCLUDE=/fpga/Xilinx/Vitis_HLS/2023.1/include
CSV=$PWD/HFT_tickgen/data/AMD_sip_2026-12-10_0930-0945.csv
FAILED=0

echo "== krnl_hft testbench"
g++ -O2 -std=c++14 -w -I$HLS_INCLUDE HFT_kernel/tb/krnl_hft_tb.cpp HFT_kernel/src/kernel_hft.cpp -o HFT_kernel/tb/hft_tb &&
    (cd HFT_kernel && tb/hft_tb "$CSV") || FAILED=1

echo
echo "== krnl_tickgen testbench"
g++ -O2 -std=c++14 -w -I$HLS_INCLUDE HFT_tickgen/tb/krnl_tickgen_tb.cpp HFT_tickgen/src/krnl_tickgen.cpp -o HFT_tickgen/tb/tickgen_tb &&
    HFT_tickgen/tb/tickgen_tb "$CSV" || FAILED=1

echo
if [ $FAILED -eq 0 ]; then
    echo "both testbenches passed (trades in HFT_kernel/csim_trades.csv)"
else
    echo "a testbench FAILED"
fi
exit $FAILED
