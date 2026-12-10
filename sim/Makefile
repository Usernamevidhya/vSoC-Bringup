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
                   -I$(RTL) --top-module vsoc_dma_accel -O2 \
                   -CFLAGS "-O2 -std=c++17 -I$(INC) -I$(abspath .)"
RTL_SRCS        := $(RTL)/vsoc_dma_accel.v
DEPS            := $(RTL_SRCS) $(RTL)/vsoc_dma_pkg.vh $(INC)/vsoc_regs.h vsoc_model.h

.PHONY: all test bridge clean
all: $(BUILD)/vsoc_sim

$(BUILD)/vsoc_sim: main.cpp $(DEPS)
	mkdir -p $(BUILD)/obj_sim
	$(VERILATOR) $(VFLAGS) --Mdir $(BUILD)/obj_sim -o ../vsoc_sim \
	    -LDFLAGS "-lz" $(RTL_SRCS) $(abspath main.cpp)

bridge: $(BUILD)/vsoc_bridge
$(BUILD)/vsoc_bridge: vsoc_bridge.cpp $(INC)/vsoc_bridge_proto.h $(DEPS)
	mkdir -p $(BUILD)/obj_bridge
	$(VERILATOR) $(VFLAGS) --Mdir $(BUILD)/obj_bridge -o ../vsoc_bridge \
	    $(RTL_SRCS) $(abspath vsoc_bridge.cpp)

test: $(BUILD)/vsoc_sim
	mkdir -p $(ROOT)/waveforms
	cd $(ROOT) && sim/$(BUILD)/vsoc_sim

clean:
	rm -rf $(BUILD)
