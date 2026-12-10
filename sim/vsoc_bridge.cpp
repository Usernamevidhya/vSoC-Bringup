// =============================================================================
// vsoc_bridge.cpp -- Verilator co-simulation server for QEMU's vsoc-pci device
//
//   vsoc_bridge --socket /tmp/vsoc.sock [--vcd out.vcd] [--vcd-cycles N]
//               [--log out.log] [--once]
//
// Runs vsoc_dma_accel.v (Verilated) and serves the protocol in
// include/vsoc_bridge_proto.h:
//   * MMIO requests from QEMU become CSR-port transactions on the RTL
//   * memory requests from the RTL become DMA requests to QEMU
//   * msi_req pulses / irq_level changes become interrupt messages
//
// Scheduling: the RTL clock only advances while the design has work
// (VsocModel::busy) and is not waiting for QEMU to answer a DMA request, or
// when an MMIO access arrives. An idle device costs no CPU. Consequently the
// cycle count measures RTL activity, not wall-clock time.
//
// Deadlock rule (see proto header): while a DMA request is outstanding the
// server still answers MMIO, because the vCPU waiting on that MMIO may hold
// the lock QEMU's main loop needs to answer the DMA request.
// =============================================================================
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "vsoc_bridge_proto.h"
#include "vsoc_model.h"
#include "vsoc_regs.h"

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int) { g_stop = 1; }

static bool send_all(int fd, const vsoc_msg &m)
{
    size_t off = 0;
    while (off < sizeof m) {
        ssize_t n = send(fd, reinterpret_cast<const char *>(&m) + off, sizeof m - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += size_t(n);
    }
    return true;
}

static bool recv_all(int fd, vsoc_msg &m)
{
    size_t off = 0;
    while (off < sizeof m) {
        ssize_t n = recv(fd, reinterpret_cast<char *>(&m) + off, sizeof m - off, 0);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop) return false;
                continue;
            }
            return false;
        }
        off += size_t(n);
    }
    return true;
}

static const char *reg_name(uint64_t off)
{
    switch (off) {
    case VSOC_REG_ID_VER: return "ID_VER";
    case VSOC_REG_CLK_RST: return "CLK_RST";
    case VSOC_REG_CTRL: return "CTRL";
    case VSOC_REG_STATUS: return "STATUS";
    case VSOC_REG_IRQ_STATUS: return "IRQ_STATUS";
    case VSOC_REG_IRQ_MASK: return "IRQ_MASK";
    case VSOC_REG_RING_BASE_LO: return "RING_BASE_LO";
    case VSOC_REG_RING_BASE_HI: return "RING_BASE_HI";
    case VSOC_REG_RING_LEN: return "RING_LEN";
    case VSOC_REG_TAIL_PTR: return "TAIL_PTR";
    case VSOC_REG_HEAD_PTR: return "HEAD_PTR";
    case VSOC_REG_CRC_RESULT: return "CRC_RESULT";
    case VSOC_REG_FAULT_INJ: return "FAULT_INJ";
    case VSOC_REG_SCRATCH: return "SCRATCH";
    case VSOC_REG_DONE_COUNT: return "DONE_COUNT";
    default: return "?";
    }
}

struct Options {
    std::string socket_path;
    std::string vcd;
    std::string log;
    uint64_t    vcd_cycles = 2000000;
    bool        once = true;
};

class Bridge {
public:
    explicit Bridge(const Options &o) : opt_(o), model_(o.vcd)
    {
        model_.set_vcd_limit(o.vcd_cycles);
        if (!o.log.empty()) {
            log_ = o.log == "-" ? stdout : fopen(o.log.c_str(), "w");
            if (!log_) perror("log");
        }
        model_.post_tick = [this] { after_tick(); };
        model_.reset();
    }
    ~Bridge()
    {
        if (log_ && log_ != stdout) fclose(log_);
    }

    int run();

private:
    void logf(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (!log_) return;
        va_list ap;
        va_start(ap, fmt);
        fprintf(log_, "[%10" PRIu64 "] ", model_.cycle());
        vfprintf(log_, fmt, ap);
        fputc('\n', log_);
        va_end(ap);
        fflush(log_);
    }

    // called after every RTL clock edge
    void after_tick()
    {
        if (model_.has_req()) {
            MemReq r = model_.take_req();
            vsoc_msg m{};
            m.type  = r.write ? VB_DMA_WRITE : VB_DMA_READ;
            m.seq   = ++dma_seq_;
            m.addr  = r.addr;
            m.data  = r.wdata;
            m.cycle = model_.cycle();
            dma_wait_seq_ = m.seq;
            dma_waiting_  = true;
            dma_is_write_ = r.write;
            dma_addr_     = r.addr;
            dma_wdata_    = r.wdata;
            if (!send_all(evt_fd_, m)) dead_ = true;
            if (r.write) n_dma_wr_++; else n_dma_rd_++;
        }
        if (model_.msi_now()) {
            vsoc_msg m{};
            m.type  = VB_IRQ_MSI;
            m.data  = 0;
            m.cycle = model_.cycle();
            if (!send_all(evt_fd_, m)) dead_ = true;
            n_msi_++;
            logf("MSI    vector 0");
        }
        bool lvl = model_.irq_level();
        if (lvl != last_level_) {
            last_level_ = lvl;
            vsoc_msg m{};
            m.type  = VB_IRQ_LEVEL;
            m.data  = lvl;
            m.cycle = model_.cycle();
            if (!send_all(evt_fd_, m)) dead_ = true;
            logf("INTx   level %d", int(lvl));
        }
    }

    bool handle_mmio()
    {
        vsoc_msg m;
        if (!recv_all(mmio_fd_, m)) return false;
        vsoc_msg r{};
        r.type = VB_REPLY;
        r.seq  = m.seq;
        switch (m.type) {
        case VB_MMIO_READ:
            r.data = model_.csr_read(uint32_t(m.addr));
            n_mmio_rd_++;
            logf("MMIO R %-12s (0x%03" PRIx64 ") -> 0x%08x", reg_name(m.addr), m.addr, r.data);
            break;
        case VB_MMIO_WRITE:
            logf("MMIO W %-12s (0x%03" PRIx64 ") <- 0x%08x", reg_name(m.addr), m.addr, m.data);
            model_.csr_write(uint32_t(m.addr), m.data);
            n_mmio_wr_++;
            break;
        case VB_RESET:
            logf("RESET  (PCI reset from QEMU)");
            model_.reset();
            dma_waiting_ = false;     // a late reply to a pre-reset request is discarded by seq
            last_level_  = false;
            n_reset_++;
            break;
        default:
            fprintf(stderr, "vsoc_bridge: unexpected MMIO-channel message %u\n", m.type);
            return false;
        }
        r.cycle = model_.cycle();
        return send_all(mmio_fd_, r);
    }

    bool handle_evt()
    {
        vsoc_msg r;
        if (!recv_all(evt_fd_, r)) return false;
        if (r.type != VB_REPLY) {
            fprintf(stderr, "vsoc_bridge: unexpected event-channel message %u\n", r.type);
            return false;
        }
        if (!dma_waiting_ || r.seq != dma_wait_seq_) {
            logf("DMA    discarded stale reply seq=%u", r.seq);
            return true;
        }
        dma_waiting_ = false;
        bool err = r.status != VB_STATUS_OK;
        if (dma_is_write_)
            logf("DMA  W 0x%016" PRIx64 " <- 0x%08x%s", dma_addr_, dma_wdata_, err ? "  BUS ERROR" : "");
        else
            logf("DMA  R 0x%016" PRIx64 " -> 0x%08x%s", dma_addr_, r.data, err ? "  BUS ERROR" : "");
        n_dma_err_ += err;
        model_.give_rsp(r.data, err);
        return true;
    }

    int  accept_channels(int lfd);
    void print_stats();

    Options   opt_;
    VsocModel model_;
    FILE     *log_ = nullptr;
    int       mmio_fd_ = -1, evt_fd_ = -1;
    bool      dead_ = false;
    bool      last_level_ = false;

    bool      dma_waiting_ = false;
    uint32_t  dma_seq_ = 0, dma_wait_seq_ = 0;
    bool      dma_is_write_ = false;
    uint64_t  dma_addr_ = 0;
    uint32_t  dma_wdata_ = 0;

    uint64_t  n_mmio_rd_ = 0, n_mmio_wr_ = 0, n_dma_rd_ = 0, n_dma_wr_ = 0;
    uint64_t  n_dma_err_ = 0, n_msi_ = 0, n_reset_ = 0;
};

int Bridge::accept_channels(int lfd)
{
    while ((mmio_fd_ < 0 || evt_fd_ < 0) && !g_stop) {
        int fd = accept(lfd, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            return -1;
        }
        vsoc_msg h;
        if (!recv_all(fd, h) || h.type != VB_HELLO || h.addr != VSOC_BRIDGE_MAGIC) {
            fprintf(stderr, "vsoc_bridge: bad hello\n");
            close(fd);
            continue;
        }
        vsoc_msg r{};
        r.type   = VB_REPLY;
        r.addr   = VSOC_BRIDGE_MAGIC;
        r.status = VSOC_BRIDGE_VERSION;
        if (h.status != VSOC_BRIDGE_VERSION) {
            fprintf(stderr, "vsoc_bridge: protocol version %u, expected %u\n", h.status, VSOC_BRIDGE_VERSION);
        }
        send_all(fd, r);
        if (h.data == VB_ROLE_MMIO) mmio_fd_ = fd;
        else if (h.data == VB_ROLE_EVENT) evt_fd_ = fd;
        else close(fd);
    }
    return g_stop ? -1 : 0;
}

int Bridge::run()
{
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (opt_.socket_path.size() >= sizeof sa.sun_path) {
        fprintf(stderr, "socket path too long\n");
        return 1;
    }
    strcpy(sa.sun_path, opt_.socket_path.c_str());
    unlink(sa.sun_path);
    if (bind(lfd, reinterpret_cast<sockaddr *>(&sa), sizeof sa) < 0 || listen(lfd, 4) < 0) {
        perror("bind/listen");
        return 1;
    }
    printf("vsoc_bridge: listening on %s\n", opt_.socket_path.c_str());
    fflush(stdout);

    if (accept_channels(lfd) < 0) {
        close(lfd);
        unlink(sa.sun_path);
        return g_stop ? 0 : 1;
    }
    printf("vsoc_bridge: QEMU connected (mmio+event channels)\n");
    fflush(stdout);

    while (!g_stop && !dead_) {
        const bool can_tick = model_.busy() && !dma_waiting_;
        pollfd p[2] = {{mmio_fd_, POLLIN, 0}, {evt_fd_, POLLIN, 0}};
        int n = poll(p, 2, can_tick ? 0 : 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (!handle_evt()) break;
        }
        if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (!handle_mmio()) break;
        }
        // advance the clock in short bursts while there is work
        for (int i = 0; i < 256 && model_.busy() && !dma_waiting_ && !dead_; i++) model_.tick();
    }
    print_stats();
    close(lfd);
    unlink(sa.sun_path);
    return 0;
}

void Bridge::print_stats()
{
    model_.flush_vcd();
    printf("vsoc_bridge: stats cycles=%" PRIu64 " mmio_rd=%" PRIu64 " mmio_wr=%" PRIu64
           " dma_rd=%" PRIu64 " dma_wr=%" PRIu64 " dma_err=%" PRIu64 " msi=%" PRIu64 " resets=%" PRIu64 "\n",
           model_.cycle(), n_mmio_rd_, n_mmio_wr_, n_dma_rd_, n_dma_wr_, n_dma_err_, n_msi_, n_reset_);
    fflush(stdout);
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s --socket PATH [--vcd FILE] [--vcd-cycles N] [--log FILE|-]\n"
            "  --socket PATH     UNIX socket QEMU's vsoc-pci connects to\n"
            "  --vcd FILE        dump an RTL waveform\n"
            "  --vcd-cycles N    stop dumping after N cycles (default 2000000)\n"
            "  --log FILE|-      log every MMIO, DMA and interrupt with RTL cycle stamps\n",
            p);
}

int main(int argc, char **argv)
{
    Options o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&](const char *what) -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", what); exit(2); }
            return argv[++i];
        };
        if (a == "--socket") o.socket_path = next("--socket");
        else if (a == "--vcd") o.vcd = next("--vcd");
        else if (a == "--vcd-cycles") o.vcd_cycles = strtoull(next("--vcd-cycles").c_str(), nullptr, 0);
        else if (a == "--log") o.log = next("--log");
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }
    if (o.socket_path.empty()) { usage(argv[0]); return 2; }

    struct sigaction sa{};
    sa.sa_handler = on_signal;          // no SA_RESTART: blocking calls return EINTR
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    Verilated::commandArgs(1, argv);
    Bridge b(o);
    return b.run();
}
