# RTL-level targets.
#
#   make lint    Verilator -Wall lint (must be warning-free)
#   make tb      Icarus self-checking testbench -> waveforms/tb_icarus.vcd
#   make synth   Yosys generic synthesis: proves synthesizable, no latches
#   make all     all of the above
#
# The C++ Verilator testbench lives in ../sim (make -C ../sim test).
ROOT := $(abspath ..)
SRC  := vsoc_dma_accel.v
HDR  := vsoc_dma_pkg.vh

.PHONY: all lint tb synth clean
all: lint tb synth

lint: $(SRC) $(HDR)
	verilator --lint-only -Wall -Wno-DECLFILENAME -I. $(SRC)
	verilator --lint-only -Wall -Wno-DECLFILENAME -I. -DVSOC_ASSERTIONS $(SRC)
	@echo "LINT: PASS"

$(ROOT)/sim/build/tb_icarus.vvp: $(SRC) $(HDR) vsoc_dma_accel_tb.v
	mkdir -p $(dir $@)
	iverilog -g2005 -Wall -I. -DVSOC_ASSERTIONS -o $@ vsoc_dma_accel_tb.v $(SRC)

tb: $(ROOT)/sim/build/tb_icarus.vvp
	mkdir -p $(ROOT)/waveforms
	cd $(ROOT) && vvp -n sim/build/tb_icarus.vvp | tee logs/tb_icarus.log
	@grep -q "TB RESULT: PASS" $(ROOT)/logs/tb_icarus.log

synth: $(SRC) $(HDR)
	yosys -q -l $(ROOT)/logs/yosys_synth.log -p "read_verilog -I. $(SRC); \
	    synth -top vsoc_dma_accel -flatten; check -assert; \
	    select -assert-none t:\$$dlatch t:\$$_DLATCH_*; tee -o $(ROOT)/logs/yosys_stat.txt stat"
	@echo "SYNTH: PASS (no latches, check -assert clean)"

clean:
	rm -f $(ROOT)/sim/build/tb_icarus.vvp
