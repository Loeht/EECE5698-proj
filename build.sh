#!/bin/bash
export XILINXD_LICENSE_FILE=2100@octlm
source /fpga/Xilinx/Vitis/2023.1/settings64.sh
source /opt/xilinx/xrt/setup.sh
cd "$(dirname "$0")"
make all DESIGN=hft INTERFACE=0 DEVICE=xilinx_u280_gen3x16_xdma_1_202211_1
