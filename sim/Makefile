# Verilator build of the RTL + C++ testbench (sim/main.cpp) and the QEMU
# co-simulation bridge (sim/vsoc_bridge.cpp).
#
#   make            build sim/build/vsoc_sim
#   make test       run all standalone RTL tests (VCDs in waveforms/)
#   make bridge     build sim/build/vsoc_bridge
#   make clean
ROOT     := $(abspath ..)
RTL      := $(ROOT)/rtl
INC      := $(ROOT)/include
BUILD    := build
JOBS     ?= $(shell cat $(ROOT)/logs/jobs 2>/dev/null || nproc)

VERILATOR       ?= verilator
VFLAGS          := --cc --exe --build -j $(JOBS) --trace -Wall -Wno-DECLFILENAME \
                   -I$(RTL) --top-module vsoc_dma_accel -O2 -DVSOC_ASSERTIONS \
                   -CFLAGS "-O2 -std=c++17 -I$(INC) -I$(abspath .)"
RTL_SRCS        := $(RTL)/vsoc_dma_accel.v
DEPS            := $(RTL_SRCS) $(RTL)/vsoc_dma_pkg.vh $(INC)/vsoc_regs.h vsoc_model.h

.PHONY: all test bridge clean
all: $(BUILD)/vsoc_sim

$(BUILD)/vsoc_sim: main.cpp $(DEPS)
	mkdir -p $(BUILD)/obj_sim
	$(VERILATOR) $(VFLAGS) --Mdir $(BUILD)/obj_sim -o ../vsoc_sim \
	    -LDFLAGS "-lz" $(RTL_SRCS) $(abspath main.cpp)

# The co-simulation build models a realistic PLL settle time (4096 cycles):
# the bridge free-runs the RTL clock much faster than a guest issues MMIO,
# so a 16-cycle lock would hide clock-sequencing bugs in the driver.
BRIDGE_PLL_LOCK_CYCLES ?= 4096
bridge: $(BUILD)/vsoc_bridge
$(BUILD)/vsoc_bridge: vsoc_bridge.cpp $(INC)/vsoc_bridge_proto.h $(DEPS) Makefile
	mkdir -p $(BUILD)/obj_bridge
	$(VERILATOR) $(VFLAGS) -GPLL_LOCK_CYCLES=$(BRIDGE_PLL_LOCK_CYCLES) \
	    --Mdir $(BUILD)/obj_bridge -o ../vsoc_bridge \
	    $(RTL_SRCS) $(abspath vsoc_bridge.cpp)

test: $(BUILD)/vsoc_sim
	mkdir -p $(ROOT)/waveforms
	cd $(ROOT) && sim/$(BUILD)/vsoc_sim

clean:
	rm -rf $(BUILD)
