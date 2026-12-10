# vSoC-Bringup top-level build and test.
#
#   make setup        check/install the toolchain (asks before sudo)
#   make sources      fetch pinned QEMU, Linux, U-Boot, TF-A, BusyBox, pciutils
#   make all          build everything (RTL sim, bridge, QEMU, boot chain, driver, tool)
#   make test         full regression (pytest) + logs/test_report.{md,html}
#   make test-quick   RTL + QEMU device tests only (no guest boots)
#   make test-slow    also run the RTL mutation check
#   make run          boot the guest interactively (TF-A -> U-Boot -> Linux)
#   make waveforms    re-render docs/img/*.png from the fault-lab VCDs
#   make clean        remove build products (keeps fetched sources)
#
# Builds are incremental; make -j values come from logs/jobs (setup script).

PYTEST := python3 -m pytest -c tests/pytest.ini --rootdir=tests

.PHONY: setup sources rtl sim bridge qemu boot driver all test test-quick test-slow run waveforms clean

setup:
	scripts/setup_environment.sh

sources:
	scripts/fetch_sources.sh

rtl:
	$(MAKE) -C rtl all

sim:
	$(MAKE) -C sim

bridge:
	$(MAKE) -C sim bridge

qemu: sources
	scripts/build_qemu.sh

boot: sources
	scripts/build_boot_chain.sh

driver: boot
	scripts/build_driver.sh

all: rtl sim bridge qemu boot driver

test:
	$(PYTEST) -v -m "not slow" --junitxml=logs/test_results.xml tests ; \
	python3 tests/report.py logs/test_results.xml logs/test_report.md logs/test_report.html

test-quick:
	$(PYTEST) -v tests/rtl tests/qemu -m "not slow"

test-slow:
	$(PYTEST) -v --junitxml=logs/test_results.xml tests ; \
	python3 tests/report.py logs/test_results.xml logs/test_report.md logs/test_report.html

run:
	scripts/run_qemu.sh --mode tfa

waveforms:
	scripts/render_waveforms.sh

clean:
	$(MAKE) -C sim clean
	$(MAKE) -C rtl clean
	-$(MAKE) -C driver clean
	$(MAKE) -C userspace clean
	rm -rf boot/build boot/out
