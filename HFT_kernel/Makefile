.PHONY: help
help:
	@echo "make all DEVICE=<platform>   builds src/kernel_hft.cpp into _x.<platform>/krnl_hft.xo"
	@echo "make csim                    C simulation vs. reference model + HLS synthesis report"
	@echo "make host                    builds host/hft_host (needs XRT: source /opt/xilinx/xrt/setup.sh)"
	@echo "make cpu                     builds cpu/hft_cpu (CPU version, UDP socket)"
	@echo "make clean | distclean"

DEVICE ?= xilinx_u280_xdma_201920_3
kernel_list ?= krnl_hft

XSA := $(strip $(patsubst %.xpfm, % , $(shell basename $(DEVICE))))
TEMP_DIR := _x.$(XSA)
VPP := $(XILINX_VITIS)/bin/v++
CLFLAGS += -t hw --platform $(DEVICE) --save-temps
BINARY_OBJS = $(addprefix $(TEMP_DIR)/, $(addsuffix .xo, $(kernel_list)))

.PHONY: all clean distclean
all: check-vitis check-xrt $(BINARY_OBJS)

clean:
	rm -rf *v++* *.log *.jou

distclean: clean
	rm -rf _x* .Xil hls_hft host/hft_host cpu/hft_cpu

$(TEMP_DIR)/krnl_hft.xo: src/kernel_hft.cpp src/hft_order.h src/mqttsn_tick.h src/alma_weights.h src/strategy_params.h
	$(VPP) $(CLFLAGS) -k krnl_hft -c -o $@ src/kernel_hft.cpp

.PHONY: csim host cpu
csim:
	vitis_hls -f hls.tcl
VNX := ../xrt_host_api
host: host/hft_host
host/hft_host: host/hft_host.cpp $(VNX)/src/cmac.cpp $(VNX)/src/networklayer.cpp
	g++ -O2 -std=c++17 -Wall -I$(VNX)/include -I$(XILINX_XRT)/include -o $@ host/hft_host.cpp \
	    $(VNX)/src/cmac.cpp $(VNX)/src/networklayer.cpp -L$(XILINX_XRT)/lib -lxrt_coreutil -pthread

cpu: cpu/hft_cpu
cpu/hft_cpu: cpu/hft_cpu.c src/alma_weights.h src/mqttsn_tick.h src/strategy_params.h
	gcc -O2 -Wall -o $@ cpu/hft_cpu.c -lm

check-vitis:
ifndef XILINX_VITIS
	$(error XILINX_VITIS variable is not set)
endif
check-xrt:
ifndef XILINX_XRT
	$(error XILINX_XRT variable is not set)
endif
