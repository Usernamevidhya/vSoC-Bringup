# Out-of-tree build of vsoc_pcie.ko against the cross-compiled kernel.
#
#   make -C driver                    (or scripts/build_driver.sh)
#   make -C driver KDIR=/path/to/kernel/build
ifneq ($(KERNELRELEASE),)
# --- Kbuild part
obj-m := vsoc_pcie.o
ccflags-y := -I$(src)/../include -I$(src)
else
# --- normal make part
ROOT  := $(abspath $(CURDIR)/..)
KDIR  ?= $(ROOT)/boot/build/linux
ARCH  ?= arm64
CROSS_COMPILE ?= aarch64-linux-gnu-
JOBS  ?= $(shell cat $(ROOT)/logs/jobs 2>/dev/null || nproc)

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) -j$(JOBS) W=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) clean

.PHONY: all clean
endif
