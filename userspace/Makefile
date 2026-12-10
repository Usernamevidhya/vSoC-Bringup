# Static aarch64 build of vsoc_test (runs in the BusyBox initramfs).
CROSS_COMPILE ?= aarch64-linux-gnu-
CC      := $(CROSS_COMPILE)gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -Werror=implicit-function-declaration
CFLAGS  += -std=gnu11 -I../include -pthread
LDFLAGS += -static -pthread

vsoc_test: vsoc_test.c ../include/vsoc_regs.h ../include/vsoc_uapi.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f vsoc_test
.PHONY: clean
