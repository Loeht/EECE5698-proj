SHELL=/bin/bash

.PHONY: help
help:
	@echo "make all DESIGN=hft        xclbin with krnl_hft (receiving card)"
	@echo "make all DESIGN=tickgen    xclbin with krnl_tickgen + krnl_drain (sending card)"
	@echo "make clean | distclean | distcleanall"
	@echo "Alveo U280 ($(DEVICE)), CMAC interface 0 only."

DEVICE ?= xilinx_u280_gen3x16_xdma_1_202211_1
DESIGN ?= hft
XCLBIN_NAME = vnx_$(DESIGN)_if0
MAX_SOCKETS = 16

XSA := $(strip $(patsubst %.xpfm, % , $(shell basename $(DEVICE))))
TEMP_DIR := _x.$(XSA)
VPP := $(XILINX_VITIS)/bin/v++
CLFLAGS += -t hw --platform $(DEVICE) --save-temps

BUILD_DIR := ./$(DESIGN).intf0.$(XSA)
BINARY_CONTAINERS = $(BUILD_DIR)/$(XCLBIN_NAME).xclbin

NETLAYERDIR = NetLayers/
CMACDIR     = Ethernet/
HFTDIR      = HFT_kernel/
TICKGENDIR  = HFT_tickgen/

NETLAYERHLS = 100G-fpga-network-stack-core
HLS_IP_FOLDER = $(shell readlink -f ./$(NETLAYERDIR)$(NETLAYERHLS)/synthesis_results_HBM)
POSTSYSLINKTCL = $(shell readlink -f ./Ethernet/post_sys_link.tcl)
CONFIG_FILE = configuration_$(DESIGN)_if0.tmp.ini

LIST_XO = $(NETLAYERDIR)$(TEMP_DIR)/networklayer.xo $(CMACDIR)$(TEMP_DIR)/cmac_0.xo
ifeq (hft,$(DESIGN))
	LIST_XO += $(HFTDIR)$(TEMP_DIR)/krnl_hft.xo
else ifeq (tickgen,$(DESIGN))
	LIST_XO += $(TICKGENDIR)$(TEMP_DIR)/krnl_tickgen.xo
	LIST_XO += $(TICKGENDIR)$(TEMP_DIR)/krnl_drain.xo
endif

.PHONY: all clean distclean distcleanall check-vitis check-xrt check-design create-conf-file
all: check-vitis check-xrt check-design create-conf-file $(BINARY_CONTAINERS)

clean:
	rm -rf *v++* *.log *.jou *.str

distclean: clean
	rm -rf _x* *.tmp.ini .Xil .ipcache/

distcleanall: distclean
	make -C $(NETLAYERDIR) distcleanall
	make -C $(CMACDIR) distclean
	make -C $(HFTDIR) distclean
	make -C $(TICKGENDIR) distclean

$(BINARY_CONTAINERS): $(LIST_XO)
	mkdir -p $(BUILD_DIR)
	$(VPP) $(CLFLAGS) --config $(CONFIG_FILE) --temp_dir $(BUILD_DIR) -l -o'$@' $^ --user_ip_repo_paths $(HLS_IP_FOLDER) -j 8

$(HFTDIR)$(TEMP_DIR)/%.xo: $(HFTDIR)src/*
	make -C $(HFTDIR) all DEVICE=$(DEVICE)

$(TICKGENDIR)$(TEMP_DIR)/%.xo: $(TICKGENDIR)src/*
	make -C $(TICKGENDIR) all DEVICE=$(DEVICE)

$(CMACDIR)$(TEMP_DIR)/%.xo:
	make -C $(CMACDIR) all DEVICE=$(DEVICE) INTERFACE=0

$(NETLAYERDIR)$(TEMP_DIR)/%.xo:
	cd ./$(NETLAYERDIR)$(NETLAYERHLS) && git checkout -- .
	make -C $(NETLAYERDIR) all DEVICE=$(DEVICE) MAX_SOCKETS=$(MAX_SOCKETS)

check-vitis:
ifndef XILINX_VITIS
	$(error XILINX_VITIS is not set, source the Vitis settings64.sh)
endif

check-xrt:
ifndef XILINX_XRT
	$(error XILINX_XRT is not set, source /opt/xilinx/xrt/setup.sh)
endif

check-design:
	@if [[ ($(DESIGN) != "hft") && ($(DESIGN) != "tickgen") ]]; then\
		echo "DESIGN must be hft or tickgen";\
		exit 1;\
	fi

# connectivity from config_files/ plus the post-link Tcl and Vivado strategy
create-conf-file:
	cp config_files/connectivity_$(DESIGN)_if0.ini $(CONFIG_FILE)
	echo "" >> $(CONFIG_FILE)
	echo "[advanced]" >> $(CONFIG_FILE)
	echo "param=compiler.userPostSysLinkOverlayTcl=$(POSTSYSLINKTCL)" >> $(CONFIG_FILE)
	echo "[vivado]" >> $(CONFIG_FILE)
	echo "prop=run.impl_1.strategy=Performance_NetDelay_low" >> $(CONFIG_FILE)
