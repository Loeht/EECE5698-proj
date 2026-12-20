#!/bin/bash
# Builds both xclbins (HFT and tick generator) for the U280 and both host programs.
# Logs go to build_logs/.
set -o pipefail
export XILINXD_LICENSE_FILE=2100@octlm
source /fpga/Xilinx/Vitis/2023.1/settings64.sh
source /opt/xilinx/xrt/setup.sh
cd "$(dirname "$0")"

DEVICE=xilinx_u280_gen3x16_xdma_1_202211_1
XSA=$DEVICE
ARGS="INTERFACE=0 DEVICE=$DEVICE"
mkdir -p build_logs

echo "[$(date '+%F %T')] phase 1: kernel objects"
make DESIGN=hft $ARGS NetLayers/_x.$XSA/networklayer.xo Ethernet/_x.$XSA/cmac_0.xo HFT_kernel/_x.$XSA/krnl_hft.xo \
    > build_logs/phase1_hft.log 2>&1 || { echo "phase 1 (network layer / cmac / krnl_hft) FAILED, see build_logs/phase1_hft.log"; exit 1; }
make DESIGN=tickgen $ARGS HFT_tickgen/_x.$XSA/krnl_tickgen.xo \
    > build_logs/phase1_tickgen.log 2>&1 || { echo "phase 1 (krnl_tickgen / krnl_drain) FAILED, see build_logs/phase1_tickgen.log"; exit 1; }

# one link at a time, two at once runs out of memory
echo "[$(date '+%F %T')] phase 2: linking hft"
make all DESIGN=hft $ARGS > build_logs/link_hft.log 2>&1; HFT_STATUS=$?
echo "[$(date '+%F %T')] phase 2: linking tickgen"
make all DESIGN=tickgen $ARGS > build_logs/link_tickgen.log 2>&1; TICKGEN_STATUS=$?
echo "[$(date '+%F %T')] link hft: exit $HFT_STATUS, link tickgen: exit $TICKGEN_STATUS"

echo "[$(date '+%F %T')] host programs"
make -C HFT_kernel host > build_logs/host_hft.log 2>&1 && echo "host/hft_host built" || echo "hft_host FAILED"
make -C HFT_tickgen host > build_logs/host_tickgen.log 2>&1 && echo "host/tickgen_host built" || echo "tickgen_host FAILED"

ls -la hft.intf0.$XSA/vnx_hft_if0.xclbin tickgen.intf0.$XSA/vnx_tickgen_if0.xclbin 2>&1
[ $HFT_STATUS -eq 0 ] && [ $TICKGEN_STATUS -eq 0 ]
