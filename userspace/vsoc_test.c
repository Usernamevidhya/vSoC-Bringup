// SPDX-License-Identifier: MIT
/*
 * vsoc_test -- command-line tool for the vSoC accelerator (/dev/vsoc0)
 *
 *   vsoc_test info                      device detection and driver info
 *   vsoc_test registers                 decoded register snapshot
 *   vsoc_test dma [-n N] [-l LEN]       N synchronous copies, verified
 *   vsoc_test batch [-n N] [-l LEN]     N descriptors with one doorbell
 *   vsoc_test irq [-n N]                completion events via poll()/read()
 *   vsoc_test stats                     driver statistics
 *   vsoc_test ring                      descriptor ring via mmap (read-only)
 *   vsoc_test fault MODE                inject a hardware fault and check
 *                                       its effect: crc | delay | stall |
 *                                       dropirq | clkgate
 *
 * Every command verifies what it can and exits non-zero on failure, so the
 * tool doubles as a test program. CRCs are checked three ways: computed here
 * from the source data, computed by the driver from the data the CPU
 * received, and computed by the hardware.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include "vsoc_regs.h"
#include "vsoc_uapi.h"

_Static_assert(sizeof(struct vsoc_xfer) == 48, "uapi layout");
_Static_assert(sizeof(struct vsoc_event) == 32, "uapi layout");

static const char *dev_path = "/dev/vsoc0";

/* ---------------------------------------------------------------- helpers */
static uint32_t crc_table[256];

static void crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
		crc_table[i] = c;
	}
}

static uint32_t crc32_ieee(const void *buf, size_t n)
{
	const uint8_t *p = buf;
	uint32_t c = 0xFFFFFFFFu;

	while (n--)
		c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

static uint32_t rng_state = 0x12345678;
static uint32_t rnd(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state;
}

static int open_dev(void)
{
	int fd = open(dev_path, O_RDWR);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s (is vsoc_pcie.ko loaded?)\n", dev_path, strerror(errno));
		exit(2);
	}
	return fd;
}

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int r = ioctl(fd, req, arg);

	if (r < 0)
		fprintf(stderr, "ioctl %s: %s\n", what, strerror(errno));
	return r;
}

/* ---------------------------------------------------------------- info */
static int find_pci(char *bdf, size_t n, char *driver, size_t dn)
{
	DIR *d = opendir("/sys/bus/pci/devices");
	struct dirent *e;
	int found = 0;

	if (!d)
		return 0;
	while ((e = readdir(d))) {
		char p[512], v[32] = "", dv[32] = "";
		FILE *f;

		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", e->d_name);
		if ((f = fopen(p, "r"))) {
			if (fscanf(f, "%31s", v) != 1)
				v[0] = 0;
			fclose(f);
		}
		snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", e->d_name);
		if ((f = fopen(p, "r"))) {
			if (fscanf(f, "%31s", dv) != 1)
				dv[0] = 0;
			fclose(f);
		}
		if (strtoul(v, NULL, 0) == VSOC_PCI_VENDOR_ID && strtoul(dv, NULL, 0) == VSOC_PCI_DEVICE_ID) {
			ssize_t l;

			snprintf(bdf, n, "%.63s", e->d_name);      /* BDF is 12 chars */
			snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/driver", e->d_name);
			l = readlink(p, driver, dn - 1);
			if (l > 0) {
				driver[l] = 0;
				char *b = strrchr(driver, '/');
				if (b)
					memmove(driver, b + 1, strlen(b));
			} else {
				snprintf(driver, dn, "(none)");
			}
			found = 1;
			break;
		}
	}
	closedir(d);
	return found;
}

static int cmd_info(void)
{
	char bdf[64] = "", drv[128] = "";
	struct vsoc_info in;
	int fd;

	if (!find_pci(bdf, sizeof(bdf), drv, sizeof(drv))) {
		printf("no PCI device %04x:%04x found\n", VSOC_PCI_VENDOR_ID, VSOC_PCI_DEVICE_ID);
		return 1;
	}
	printf("pci device     %s [%04x:%04x] driver=%s\n", bdf, VSOC_PCI_VENDOR_ID, VSOC_PCI_DEVICE_ID, drv);
	fd = open_dev();
	if (xioctl(fd, VSOC_IOC_INFO, &in, "INFO"))
		return 1;
	printf("id_ver         0x%08x (v%u.%u)%s\n", in.id_ver, (in.id_ver >> 8) & 0xFF, in.id_ver & 0xFF,
	       in.id_ver == VSOC_ID_VER_VALUE ? "" : "  UNEXPECTED");
	printf("bar0           0x%" PRIx64 " size %u\n", (uint64_t)in.bar0_phys, in.bar0_size);
	printf("irq            %s\n", in.irq_mode == 1 ? "MSI" : "INTx");
	printf("dma mask       %u-bit\n", in.dma_mask_bits);
	printf("ring           %u descriptors at bus address 0x%" PRIx64 "\n", in.ring_len, (uint64_t)in.ring_dma);
	printf("max transfer   %u bytes\n", in.max_xfer);
	printf("uapi           v%u\n", in.uapi_version);
	printf("fault_lab      %u%s\n", in.fault_lab, in.fault_lab ? "  (deliberately wrong driver path active)" : "");
	close(fd);
	return in.id_ver == VSOC_ID_VER_VALUE && in.uapi_version == VSOC_UAPI_VERSION ? 0 : 1;
}

/* ---------------------------------------------------------------- registers */
static const char *reg_names[VSOC_NUM_REGS] = {
	"ID_VER", "CLK_RST", "CTRL", "STATUS", "IRQ_STATUS", "IRQ_MASK",
	"RING_BASE_LO", "RING_BASE_HI", "RING_LEN", "TAIL_PTR", "HEAD_PTR",
	"CRC_RESULT", "FAULT_INJ", "SCRATCH", "DONE_COUNT", NULL,
};

static void print_regs(const struct vsoc_regs *r)
{
	for (int i = 0; i < VSOC_NUM_REGS && reg_names[i]; i++) {
		uint32_t v = r->r[i];

		printf("  0x%02x %-13s 0x%08x", i * 4, reg_names[i], v);
		if (i * 4 == VSOC_REG_CLK_RST)
			printf("  CLK_EN=%u PLL_LOCK=%u RST_DONE=%u GATED_ACCESS=%u", !!(v & VSOC_CLKRST_CLK_EN),
			       !!(v & VSOC_CLKRST_PLL_LOCK), !!(v & VSOC_CLKRST_RST_DONE), !!(v & VSOC_CLKRST_GATED));
		else if (i * 4 == VSOC_REG_STATUS && v != 0xFFFFFFFF)
			printf("  IDLE=%u BUSY=%u HALTED=%u RUN=%u state=%u last_err=%u", !!(v & 1), !!(v & 2),
			       !!(v & 4), !!(v & 8), VSOC_STATUS_STATE(v), VSOC_STATUS_ERR(v));
		else if (i * 4 == VSOC_REG_CTRL && v != 0xFFFFFFFF)
			printf("  RUN=%u WDOG_EN=%u WDOG_TIMEOUT=%u", v & 1, !!(v & 2), v >> 16);
		else if (v == 0xFFFFFFFF && i * 4 != VSOC_REG_RING_BASE_HI)
			printf("  <all-ones: engine not clocked>");
		printf("\n");
	}
}

static int cmd_registers(void)
{
	struct vsoc_regs r;
	int fd = open_dev(), bad = 0;

	if (xioctl(fd, VSOC_IOC_REGS, &r, "REGS"))
		return 1;
	print_regs(&r);
	if (r.r[0] != VSOC_ID_VER_VALUE)
		bad = 1;
	if (r.r[VSOC_REG_STATUS / 4] == 0xFFFFFFFF) {
		printf("ERROR: engine registers read all-ones (clock gated / not ready)\n");
		bad = 1;
	}
	close(fd);
	return bad;
}

/* ---------------------------------------------------------------- dma */
static int one_xfer(int fd, uint32_t len, int verbose, struct vsoc_xfer *out)
{
	uint8_t *src = malloc(len), *dst = malloc(len);
	struct vsoc_xfer x = {0};
	int ok;

	for (uint32_t i = 0; i < len; i++)
		src[i] = (uint8_t)rnd();
	memset(dst, 0, len);
	x.src = (uintptr_t)src;
	x.dst = (uintptr_t)dst;
	x.len = len;
	if (xioctl(fd, VSOC_IOC_XFER, &x, "XFER")) {
		free(src);
		free(dst);
		return 0;
	}
	uint32_t ref = crc32_ieee(src, len);
	int data_ok = !memcmp(src, dst, len);
	ok = data_ok && x.hw_err == 0 && x.crc == ref && x.sw_crc == ref;
	if (verbose || !ok)
		printf("  len=%-6u hw_crc=0x%08x sw_crc=0x%08x ref_crc=0x%08x data=%s err=%u latency=%" PRIu64 "us %s\n",
		       len, x.crc, x.sw_crc, ref, data_ok ? "match" : "MISMATCH", x.hw_err,
		       (uint64_t)x.latency_ns / 1000, ok ? "OK" : "FAIL");
	if (!data_ok) {
		uint32_t i = 0;
		while (i < len && src[i] == dst[i])
			i++;
		printf("    first difference at byte %u: sent 0x%02x, received 0x%02x\n", i, src[i], dst[i]);
	}
	if (out)
		*out = x;
	free(src);
	free(dst);
	return ok;
}

static int cmd_dma(int n, uint32_t len)
{
	int fd = open_dev(), pass = 0;
	struct timespec t0, t1;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < n; i++) {
		uint32_t l = len ? len : 4 * (1 + rnd() % 2048);
		pass += one_xfer(fd, l, n <= 16, NULL);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	printf("DMA %d/%d transfers verified (%.2f s wall clock, emulated system)\n", pass, n, s);
	close(fd);
	return pass == n ? 0 : 1;
}

static int cmd_batch(int n, uint32_t len)
{
	struct vsoc_batch b = { .count = n, .len = len ? len : 1024, .seed = 42 };
	int fd = open_dev();

	if (xioctl(fd, VSOC_IOC_BATCH, &b, "BATCH"))
		return 1;
	printf("BATCH count=%u len=%u completed=%u data_ok=%u hw_errors=%u timed_out=%u elapsed=%" PRIu64 "us\n",
	       b.count, b.len, b.completed, b.data_ok, b.hw_errors, b.timed_out, (uint64_t)b.elapsed_ns / 1000);
	close(fd);
	return b.data_ok == b.count ? 0 : 1;
}

/* ---------------------------------------------------------------- irq */
struct worker { int fd, n; uint32_t len; int pass; };

static void *irq_worker(void *p)
{
	struct worker *w = p;

	for (int i = 0; i < w->n; i++)
		w->pass += one_xfer(w->fd, w->len, 0, NULL);
	return NULL;
}

static int cmd_irq(int n)
{
	int fd = open_dev(), evfd = open_dev(), got = 0, errs = 0;
	struct worker w = { .fd = fd, .n = n, .len = 256 };
	struct vsoc_event ev[16];
	struct vsoc_stats s0, s1;
	pthread_t th;

	/* drain stale events */
	fcntl(evfd, F_SETFL, O_NONBLOCK);
	while (read(evfd, ev, sizeof(ev)) > 0)
		;
	fcntl(evfd, F_SETFL, 0);
	xioctl(fd, VSOC_IOC_STATS, &s0, "STATS");
	pthread_create(&th, NULL, irq_worker, &w);
	while (got < n) {
		struct pollfd p = { .fd = evfd, .events = POLLIN };
		int r = poll(&p, 1, 5000);

		if (r == 0) {
			printf("poll: timeout waiting for completion events (%d/%d)\n", got, n);
			break;
		}
		if (r < 0)
			break;
		ssize_t sz = read(evfd, ev, sizeof(ev));
		for (int i = 0; i < (int)(sz / (ssize_t)sizeof(ev[0])); i++, got++) {
			if (got < 8 || got == n - 1)
				printf("  event seq=%-4u len=%-5u crc=0x%08x err=%u latency=%" PRIu64 "us\n",
				       ev[i].seq, ev[i].len, ev[i].crc, ev[i].hw_err,
				       (uint64_t)ev[i].latency_ns / 1000);
			else if (got == 8)
				printf("  ...\n");
			errs += ev[i].hw_err != 0;
		}
	}
	pthread_join(th, NULL);
	xioctl(fd, VSOC_IOC_STATS, &s1, "STATS");
	printf("IRQ events=%d/%d transfers_ok=%d/%d irqs=%" PRIu64 " spurious=%" PRIu64 " (driver counters)\n",
	       got, n, w.pass, n, (uint64_t)(s1.irqs - s0.irqs), (uint64_t)(s1.spurious_irqs - s0.spurious_irqs));
	close(fd);
	close(evfd);
	return got == n && w.pass == n && errs == 0 && s1.irqs > s0.irqs ? 0 : 1;
}

/* ---------------------------------------------------------------- stats */
static int cmd_stats(void)
{
	struct vsoc_stats s;
	int fd = open_dev();

	if (xioctl(fd, VSOC_IOC_STATS, &s, "STATS"))
		return 1;
	printf("transfers        %" PRIu64 "\n", (uint64_t)s.transfers);
	printf("bytes            %" PRIu64 "\n", (uint64_t)s.bytes);
	printf("irqs             %" PRIu64 "\n", (uint64_t)s.irqs);
	printf("spurious_irqs    %" PRIu64 "\n", (uint64_t)s.spurious_irqs);
	printf("errors           %" PRIu64 "\n", (uint64_t)s.errors);
	printf("timeouts         %" PRIu64 "\n", (uint64_t)s.timeouts);
	printf("recoveries       %" PRIu64 "\n", (uint64_t)s.recoveries);
	printf("runtime_suspends %" PRIu64 "\n", (uint64_t)s.runtime_suspends);
	printf("runtime_resumes  %" PRIu64 "\n", (uint64_t)s.runtime_resumes);
	printf("gated_accesses   %" PRIu64 "\n", (uint64_t)s.gated_accesses);
	printf("irq latency      min %" PRIu64 " / avg %" PRIu64 " / max %" PRIu64 " us over %" PRIu64
	       " samples (emulated system)\n",
	       (uint64_t)s.lat_min_ns / 1000, (uint64_t)s.lat_avg_ns / 1000, (uint64_t)s.lat_max_ns / 1000,
	       (uint64_t)s.lat_samples);
	close(fd);
	return 0;
}

/* ---------------------------------------------------------------- ring */
static int cmd_ring(void)
{
	struct vsoc_info in;
	int fd = open_dev(), shown = 0;
	long pg = sysconf(_SC_PAGESIZE);

	if (xioctl(fd, VSOC_IOC_INFO, &in, "INFO"))
		return 1;
	size_t bytes = (in.ring_len * VSOC_DESC_SIZE + pg - 1) & ~(pg - 1);
	const uint32_t *ring = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);

	if (ring == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	/* a writable mapping must be refused: the ring belongs to driver + device */
	void *w = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	int wr_refused = w == MAP_FAILED;
	if (!wr_refused)
		munmap(w, bytes);

	printf("ring: %u descriptors, bus address 0x%" PRIx64 " (read-only mmap via dma_mmap_coherent)\n",
	       in.ring_len, (uint64_t)in.ring_dma);
	printf("  slot  src                 dst                 len     flags       crc\n");
	for (uint32_t i = 0; i < in.ring_len; i++) {
		const uint32_t *d = ring + i * 8;

		if (!d[4] && !d[5])
			continue;
		printf("  %4u  0x%08x%08x  0x%08x%08x  %6u  0x%08x  0x%08x  %s%s%s err=%u\n", i, d[1], d[0], d[3], d[2],
		       d[4], d[5], d[6], d[5] & VSOC_DFLAG_OWN ? "OWN " : "", d[5] & VSOC_DFLAG_IOC ? "IOC " : "",
		       d[5] & VSOC_DFLAG_DONE ? "DONE" : "", VSOC_DFLAG_ERR(d[5]));
		shown++;
	}
	printf("ring: %d used descriptor(s) shown; writable mmap %s\n", shown, wr_refused ? "refused (correct)" : "ALLOWED (wrong)");
	munmap((void *)ring, bytes);
	close(fd);
	return wr_refused ? 0 : 1;
}

/* ---------------------------------------------------------------- fault */
static int set_fault(int fd, uint32_t v)
{
	return xioctl(fd, VSOC_IOC_SET_FAULT, &v, "SET_FAULT");
}

static int cmd_fault(const char *mode)
{
	int fd = open_dev(), ok = 0;
	struct vsoc_xfer x, base;
	struct vsoc_stats s0, s1;

	if (!strcmp(mode, "off")) {
		ok = !set_fault(fd, 0);
	} else if (!strcmp(mode, "crc")) {
		set_fault(fd, VSOC_FI_CRC_CORRUPT);
		one_xfer(fd, 1024, 1, &x);
		set_fault(fd, 0);
		ok = x.crc != x.sw_crc && x.crc == (x.sw_crc ^ 1);
		printf("FAULT crc: hardware CRC 0x%08x vs data CRC 0x%08x -> corruption %s\n", x.crc, x.sw_crc,
		       ok ? "detected" : "NOT detected");
		ok = ok && one_xfer(fd, 1024, 1, NULL);
	} else if (!strcmp(mode, "delay")) {
		one_xfer(fd, 256, 1, &base);
		set_fault(fd, VSOC_FI_DELAY_DONE | (0xFFu << VSOC_FI_DELAY_SHIFT));
		ok = one_xfer(fd, 256, 1, &x);
		set_fault(fd, 0);
		printf("FAULT delay: completion delayed by 4080 engine cycles; data still correct: %s\n",
		       ok ? "yes" : "NO");
	} else if (!strcmp(mode, "stall")) {
		set_fault(fd, VSOC_FI_BUS_STALL | (0xFFu << VSOC_FI_STALL_SHIFT));
		ok = one_xfer(fd, 256, 1, &x);
		set_fault(fd, 0);
		printf("FAULT stall: every memory request stalled 255 cycles; transfer %s\n", ok ? "survived" : "FAILED");
	} else if (!strcmp(mode, "dropirq")) {
		xioctl(fd, VSOC_IOC_STATS, &s0, "STATS");
		set_fault(fd, VSOC_FI_DROP_IRQ);
		one_xfer(fd, 256, 1, &x);       /* no MSI -> driver times out and recovers */
		set_fault(fd, 0);
		xioctl(fd, VSOC_IOC_STATS, &s1, "STATS");
		printf("FAULT dropirq: timeouts +%" PRIu64 ", recoveries +%" PRIu64 "; the lost-interrupt "
		       "completion was found by recovery (crc 0x%08x)\n",
		       (uint64_t)(s1.timeouts - s0.timeouts), (uint64_t)(s1.recoveries - s0.recoveries), x.crc);
		ok = s1.recoveries > s0.recoveries;
		ok = ok && one_xfer(fd, 256, 1, NULL);
		printf("FAULT dropirq: device usable after recovery: %s\n", ok ? "yes" : "NO");
	} else if (!strcmp(mode, "clkgate")) {
		struct vsoc_regs r;

		set_fault(fd, VSOC_FI_CLKGATE_FORCE);
		xioctl(fd, VSOC_IOC_REGS, &r, "REGS");
		print_regs(&r);
		set_fault(fd, 0);
		ok = r.r[VSOC_REG_STATUS / 4] == 0xFFFFFFFF && (r.r[1] & VSOC_CLKRST_GATED) && r.r[0] == VSOC_ID_VER_VALUE;
		printf("FAULT clkgate: engine registers all-ones, GATED_ACCESS set, always-on ID readable: %s\n",
		       ok ? "yes" : "NO");
		ok = ok && one_xfer(fd, 256, 1, NULL);
	} else {
		fprintf(stderr, "unknown fault mode '%s' (crc|delay|stall|dropirq|clkgate|off)\n", mode);
		return 2;
	}
	close(fd);
	printf("FAULT %s: %s\n", mode, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

/* ---------------------------------------------------------------- main */
static void usage(void)
{
	fprintf(stderr,
		"usage: vsoc_test [-d /dev/vsocN] COMMAND [options]\n"
		"  info                      device detection, driver and DMA configuration\n"
		"  registers                 decoded register snapshot\n"
		"  dma   [-n N] [-l LEN]     N verified copies (LEN bytes, default random)\n"
		"  batch [-n N] [-l LEN]     N descriptors submitted with one doorbell\n"
		"  irq   [-n N]              completion events through poll()/read()\n"
		"  stats                     driver statistics\n"
		"  ring                      dump the descriptor ring (read-only mmap)\n"
		"  fault crc|delay|stall|dropirq|clkgate|off\n");
}

int main(int argc, char **argv)
{
	int ai = 1, n = 8;
	uint32_t len = 0;

	crc_init();
	rng_state ^= (uint32_t)getpid() * 2654435761u;
	if (ai + 1 < argc && !strcmp(argv[ai], "-d")) {
		dev_path = argv[ai + 1];
		ai += 2;
	}
	if (ai >= argc) {
		usage();
		return 2;
	}
	const char *cmd = argv[ai++];
	for (int i = ai; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc)
			n = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-l") && i + 1 < argc)
			len = strtoul(argv[++i], NULL, 0);
	}
	if (n <= 0 || n > 100000 || (len && (len < 4 || len > VSOC_MAX_XFER || len % 4))) {
		fprintf(stderr, "invalid -n/-l\n");
		return 2;
	}

	if (!strcmp(cmd, "info"))
		return cmd_info();
	if (!strcmp(cmd, "registers"))
		return cmd_registers();
	if (!strcmp(cmd, "dma"))
		return cmd_dma(n, len);
	if (!strcmp(cmd, "batch"))
		return cmd_batch(n, len);
	if (!strcmp(cmd, "irq"))
		return cmd_irq(n);
	if (!strcmp(cmd, "stats"))
		return cmd_stats();
	if (!strcmp(cmd, "ring"))
		return cmd_ring();
	if (!strcmp(cmd, "fault") && ai < argc)
		return cmd_fault(argv[ai]);
	usage();
	return 2;
}
