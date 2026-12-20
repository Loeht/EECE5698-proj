.PHONY: help
help:
	@echo "make all DEVICE=<platform>   builds krnl_tickgen.xo and krnl_drain.xo into _x.<platform>/"
	@echo "make csim                    C simulation + HLS synthesis report (vitis_hls)"
	@echo "make host                    builds host/tickgen_host (needs XRT: source /opt/xilinx/xrt/setup.sh)"
	@echo "make sw                      builds host/tickgen_sw (software sender for the CPU version, no FPGA/XRT)"
	@echo "make clean | distclean"

DEVICE ?= xilinx_u280_gen3x16_xdma_1_202211_1
kernel_list ?= krnl_tickgen krnl_drain

XSA := $(strip $(patsubst %.xpfm, % , $(shell basename $(DEVICE))))
TEMP_DIR := _x.$(XSA)
VPP := $(XILINX_VITIS)/bin/v++
CLFLAGS += -t hw --platform $(DEVICE) --save-temps
BINARY_OBJS = $(addprefix $(TEMP_DIR)/, $(addsuffix .xo, $(kernel_list)))

.PHONY: all clean distclean csim host sw
all: check-vitis check-xrt $(BINARY_OBJS)

$(TEMP_DIR)/krnl_tickgen.xo: src/krnl_tickgen.cpp src/tickgen_params.h ../HFT_kernel/src/mqttsn_tick.h
	$(VPP) $(CLFLAGS) -k krnl_tickgen -c -o $@ src/krnl_tickgen.cpp

$(TEMP_DIR)/krnl_drain.xo: src/krnl_drain.cpp ../HFT_kernel/src/mqttsn_tick.h
	$(VPP) $(CLFLAGS) -k krnl_drain -c -o $@ src/krnl_drain.cpp

csim:
	vitis_hls -f hls.tcl

VNX := ../xrt_host_api
host: host/tickgen_host
host/tickgen_host: host/tickgen_host.cpp host/tob_events.hpp src/tickgen_params.h ../HFT_kernel/src/mqttsn_tick.h $(VNX)/src/cmac.cpp $(VNX)/src/networklayer.cpp
	g++ -O2 -std=c++17 -Wall -I$(VNX)/include -I$(XILINX_XRT)/include -o $@ host/tickgen_host.cpp \
	    $(VNX)/src/cmac.cpp $(VNX)/src/networklayer.cpp -L$(XILINX_XRT)/lib -lxrt_coreutil -pthread

sw: host/tickgen_sw
host/tickgen_sw: host/tickgen_sw.cpp host/tob_events.hpp ../HFT_kernel/src/mqttsn_tick.h
	g++ -O2 -std=c++17 -Wall -o $@ host/tickgen_sw.cpp -pthread

clean:
	rm -rf *v++* *.log *.jou

distclean: clean
	rm -rf _x* .Xil hls_tickgen host/tickgen_host host/tickgen_sw

check-vitis:
ifndef XILINX_VITIS
	$(error XILINX_VITIS variable is not set)
endif
check-xrt:
ifndef XILINX_XRT
	$(error XILINX_XRT variable is not set)
endif
