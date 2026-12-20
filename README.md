# HFT over 100G UDP on two Alveo U280 cards

Built on top of the Xilinx [Vitis Network Example (VNx)](https://github.com/Xilinx/xup_vitis_network_example), which
provides the 100G Ethernet and UDP/IP network stack (`Ethernet/`, `NetLayers/`, `xrt_host_api/`). See `LICENSE.md` and
`THIRD_PARTY_LIC.md` for its licenses.

Vitis 2023.1, XRT, Alveo U280. In every new shell:

```
source /fpga/Xilinx/Vitis/2023.1/settings64.sh
source /opt/xilinx/xrt/setup.sh
```

## Testbenches

```
./run_testbenches.sh            # C simulation of krnl_hft and krnl_tickgen
make -C HFT_kernel csim         # C simulation + C synthesis of krnl_hft in Vitis HLS
make -C HFT_tickgen csim        # C simulation + C synthesis of krnl_tickgen in Vitis HLS
```

## Compile

```
make -C HFT_kernel host cpu     # HFT_kernel/host/hft_host, HFT_kernel/cpu/hft_cpu
make -C HFT_tickgen host sw     # HFT_tickgen/host/tickgen_host, HFT_tickgen/host/tickgen_sw
./build_both.sh                 # both xclbins and host programs (takes hours, logs in build_logs/)
```

The xclbins end up in `hft.intf0.xilinx_u280_gen3x16_xdma_1_202211_1/vnx_hft_if0.xclbin` and
`tickgen.intf0.xilinx_u280_gen3x16_xdma_1_202211_1/vnx_tickgen_if0.xclbin`.

## Run the FPGA version

Copy the programs, xclbins and `HFT_tickgen/data/AMD_sip_2026-12-10_0930-0945.csv` into one folder and run from
there, on two machines with their U280s.

HFT machine first:

```
./hft_host vnx_hft_if0.xclbin --peer-ip 10.1.212.101
```

Then the tick generator machine:

```
./tickgen_host vnx_tickgen_if0.xclbin --dest-ip 10.1.212.102 --streams 100 --speed 1
```

Writes `fpga_trades.csv` and `fpga_latency.csv`.

## Run the CPU version

`hft_cpu` first, then `tickgen_sw` (use the `hft_cpu` machine's IP if it is on another machine):

```
./hft_cpu
./tickgen_sw --dest-ip 127.0.0.1 --streams 100 --speed 1
```

Writes `cpu_trades.csv` and `cpu_latency.csv`.

## Compare

Run both versions with the same `--streams` and `--speed`. This prints nothing when they made the same trades:

```
diff cpu_trades.csv fpga_trades.csv
```
