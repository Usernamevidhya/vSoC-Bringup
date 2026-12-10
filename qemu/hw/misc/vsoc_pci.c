/*
 * vsoc_pci.c -- vSoC-Bringup virtual PCIe endpoint for QEMU
 *
 * This device has no register logic of its own. Every BAR0 access is
 * forwarded to a Verilator simulation of rtl/vsoc_dma_accel.v running in a
 * separate process (sim/vsoc_bridge.cpp), and every memory request the RTL
 * makes is performed here on guest memory through the PCI bus-master
 * address space. Interrupts raised by the RTL are delivered as MSI (or INTx
 * when the guest has not enabled MSI).
 *
 *   -device pcie-root-port,id=rp0,chassis=1
 *   -device vsoc-pci,bus=rp0,socket=/tmp/vsoc.sock
 *
 * What this is NOT: a PCIe link model. QEMU delivers config and memory
 * transactions as function calls; there are no TLPs, credits or link
 * training. The PCIe capability exists so that the guest sees an Express
 * endpoint and the usual Linux code paths run.
 *
 * Copyright (c) 2026 Vidhyashree K Shetty
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/sockets.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "hw/pci/msi.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"
#include "trace.h"

#include "vsoc_regs.h"
#include "vsoc_bridge_proto.h"

#define TYPE_VSOC_PCI "vsoc-pci"
OBJECT_DECLARE_SIMPLE_TYPE(VsocPciState, VSOC_PCI)

#define VSOC_PCIE_CAP_OFFSET 0x80

struct VsocPciState {
    PCIDevice parent_obj;

    MemoryRegion mmio;
    char *socket_path;
    uint32_t connect_timeout_ms;

    int mmio_fd;
    int evt_fd;
    uint32_t seq;
    bool link_up;
    bool intx_level;

    /* statistics, readable with QMP qom-get (stat-*) */
    uint64_t stat_mmio_rd;
    uint64_t stat_mmio_wr;
    uint64_t stat_dma_rd;
    uint64_t stat_dma_wr;
    uint64_t stat_dma_err;
    uint64_t stat_msi;
    uint64_t stat_msi_suppressed;
};

/* ------------------------------------------------------------------------ */
/* socket helpers                                                           */
/* ------------------------------------------------------------------------ */

static bool vsoc_send(int fd, const struct vsoc_msg *m)
{
    size_t off = 0;

    while (off < sizeof(*m)) {
        ssize_t n = send(fd, (const char *)m + off, sizeof(*m) - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        off += n;
    }
    return true;
}

static bool vsoc_recv(int fd, struct vsoc_msg *m)
{
    size_t off = 0;

    while (off < sizeof(*m)) {
        ssize_t n = recv(fd, (char *)m + off, sizeof(*m) - off, 0);
        if (n == 0) {
            return false;               /* peer closed */
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        off += n;
    }
    return true;
}

static void vsoc_link_down(VsocPciState *s, const char *why)
{
    if (!s->link_up) {
        return;
    }
    error_report("vsoc-pci: lost connection to RTL simulator (%s); "
                 "MMIO reads now return all-ones", why);
    s->link_up = false;
    if (s->evt_fd >= 0) {
        qemu_set_fd_handler(s->evt_fd, NULL, NULL, NULL);
    }
}

/* one request/reply exchange on the MMIO channel */
static bool vsoc_mmio_xfer(VsocPciState *s, uint32_t type, uint64_t addr,
                           uint32_t data, uint32_t *rdata)
{
    struct vsoc_msg m = {
        .type = type, .seq = ++s->seq, .addr = addr, .data = data,
    };
    struct vsoc_msg r;

    if (!s->link_up) {
        return false;
    }
    if (!vsoc_send(s->mmio_fd, &m) || !vsoc_recv(s->mmio_fd, &r)) {
        vsoc_link_down(s, "mmio channel I/O error");
        return false;
    }
    if (r.type != VB_REPLY || r.seq != m.seq) {
        vsoc_link_down(s, "mmio channel protocol error");
        return false;
    }
    if (rdata) {
        *rdata = r.data;
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* BAR0                                                                     */
/* ------------------------------------------------------------------------ */

static uint64_t vsoc_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    VsocPciState *s = opaque;
    uint32_t v = 0xFFFFFFFF;    /* what a PCIe read to a dead endpoint returns */

    vsoc_mmio_xfer(s, VB_MMIO_READ, addr, 0, &v);
    s->stat_mmio_rd++;
    trace_vsoc_mmio_read(addr, v);
    return v;
}

static void vsoc_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    VsocPciState *s = opaque;

    trace_vsoc_mmio_write(addr, (uint32_t)val);
    s->stat_mmio_wr++;
    vsoc_mmio_xfer(s, VB_MMIO_WRITE, addr, (uint32_t)val, NULL);
}

static const MemoryRegionOps vsoc_mmio_ops = {
    .read = vsoc_mmio_read,
    .write = vsoc_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* registers are 32-bit only; other sizes are rejected (bus error) */
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl  = { .min_access_size = 4, .max_access_size = 4 },
};

/* ------------------------------------------------------------------------ */
/* event channel: DMA and interrupts requested by the RTL                   */
/* ------------------------------------------------------------------------ */

static void vsoc_handle_event(VsocPciState *s, const struct vsoc_msg *m)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    struct vsoc_msg r = { .type = VB_REPLY, .seq = m->seq };
    uint8_t buf[4];
    MemTxResult res;

    switch (m->type) {
    case VB_DMA_READ:
        res = pci_dma_read(pdev, m->addr, buf, sizeof(buf));
        r.data = res == MEMTX_OK ? (uint32_t)ldl_le_p(buf) : 0;
        r.status = res == MEMTX_OK ? VB_STATUS_OK : VB_STATUS_BUS_ERR;
        s->stat_dma_rd++;
        s->stat_dma_err += res != MEMTX_OK;
        trace_vsoc_dma_read(m->addr, r.data, res);
        if (!vsoc_send(s->evt_fd, &r)) {
            vsoc_link_down(s, "event channel write error");
        }
        break;
    case VB_DMA_WRITE:
        stl_le_p(buf, m->data);
        res = pci_dma_write(pdev, m->addr, buf, sizeof(buf));
        r.status = res == MEMTX_OK ? VB_STATUS_OK : VB_STATUS_BUS_ERR;
        s->stat_dma_wr++;
        s->stat_dma_err += res != MEMTX_OK;
        trace_vsoc_dma_write(m->addr, m->data, res);
        if (!vsoc_send(s->evt_fd, &r)) {
            vsoc_link_down(s, "event channel write error");
        }
        break;
    case VB_IRQ_MSI:
        if (msi_enabled(pdev)) {
            msi_notify(pdev, m->data);
            s->stat_msi++;
        } else {
            s->stat_msi_suppressed++;
        }
        trace_vsoc_msi(m->data, msi_enabled(pdev), m->cycle);
        break;
    case VB_IRQ_LEVEL:
        s->intx_level = m->data != 0;
        if (!msi_enabled(pdev)) {
            pci_set_irq(pdev, s->intx_level);
        }
        trace_vsoc_intx(s->intx_level);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "vsoc-pci: unexpected event type %u\n",
                      m->type);
        break;
    }
}

/* main-loop fd handler (runs with the BQL held) */
static void vsoc_evt_readable(void *opaque)
{
    VsocPciState *s = opaque;
    struct vsoc_msg m;

    for (;;) {
        ssize_t n = recv(s->evt_fd, &m, sizeof(m), MSG_PEEK | MSG_DONTWAIT);

        if (n == 0) {
            vsoc_link_down(s, "simulator closed the event channel");
            return;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            vsoc_link_down(s, "event channel read error");
            return;
        }
        if (n < (ssize_t)sizeof(m)) {
            return;             /* partial message: wait for the rest */
        }
        if (!vsoc_recv(s->evt_fd, &m)) {
            vsoc_link_down(s, "event channel read error");
            return;
        }
        vsoc_handle_event(s, &m);
        if (!s->link_up) {
            return;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* lifecycle                                                                */
/* ------------------------------------------------------------------------ */

static int vsoc_connect(VsocPciState *s, uint32_t role, Error **errp)
{
    int64_t deadline = g_get_monotonic_time() +
                       (int64_t)s->connect_timeout_ms * 1000;
    Error *err = NULL;
    struct vsoc_msg m = {
        .type = VB_HELLO, .addr = VSOC_BRIDGE_MAGIC,
        .data = role, .status = VSOC_BRIDGE_VERSION,
    };
    struct vsoc_msg r;
    int fd;

    for (;;) {
        fd = unix_connect(s->socket_path, &err);
        if (fd >= 0) {
            break;
        }
        if (g_get_monotonic_time() >= deadline) {
            error_propagate_prepend(errp, err,
                                    "vsoc-pci: cannot reach RTL simulator at %s: ",
                                    s->socket_path);
            return -1;
        }
        error_free(err);
        err = NULL;
        g_usleep(100 * 1000);
    }
    if (!vsoc_send(fd, &m) || !vsoc_recv(fd, &r) ||
        r.type != VB_REPLY || r.addr != VSOC_BRIDGE_MAGIC ||
        r.status != VSOC_BRIDGE_VERSION) {
        error_setg(errp, "vsoc-pci: handshake with simulator failed "
                   "(protocol version %u expected)", VSOC_BRIDGE_VERSION);
        close(fd);
        return -1;
    }
    return fd;
}

static void vsoc_realize(PCIDevice *pdev, Error **errp)
{
    VsocPciState *s = VSOC_PCI(pdev);

    s->mmio_fd = s->evt_fd = -1;
    if (!s->socket_path || !*s->socket_path) {
        error_setg(errp, "vsoc-pci: the 'socket' property is required");
        return;
    }

    pci_config_set_interrupt_pin(pdev->config, 1);
    if (pcie_endpoint_cap_init(pdev, VSOC_PCIE_CAP_OFFSET) < 0) {
        error_setg(errp, "vsoc-pci: failed to add PCIe capability");
        return;
    }
    /* one vector, 64-bit message address, no per-vector masking */
    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }
    memory_region_init_io(&s->mmio, OBJECT(s), &vsoc_mmio_ops, s,
                          "vsoc-bar0", VSOC_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);

    s->mmio_fd = vsoc_connect(s, VB_ROLE_MMIO, errp);
    if (s->mmio_fd < 0) {
        return;
    }
    s->evt_fd = vsoc_connect(s, VB_ROLE_EVENT, errp);
    if (s->evt_fd < 0) {
        close(s->mmio_fd);
        s->mmio_fd = -1;
        return;
    }
    s->link_up = true;
    qemu_set_fd_handler(s->evt_fd, vsoc_evt_readable, NULL, s);
    info_report("vsoc-pci: connected to RTL simulator at %s", s->socket_path);
}

static void vsoc_exit(PCIDevice *pdev)
{
    VsocPciState *s = VSOC_PCI(pdev);

    if (s->evt_fd >= 0) {
        qemu_set_fd_handler(s->evt_fd, NULL, NULL, NULL);
        close(s->evt_fd);
        s->evt_fd = -1;
    }
    if (s->mmio_fd >= 0) {
        close(s->mmio_fd);
        s->mmio_fd = -1;
    }
    s->link_up = false;
    msi_uninit(pdev);
}

/* PCI reset (machine reset, FLR, secondary bus reset) resets the RTL too */
static void vsoc_reset_hold(Object *obj, ResetType type)
{
    VsocPciState *s = VSOC_PCI(obj);

    s->intx_level = false;
    if (s->link_up) {
        vsoc_mmio_xfer(s, VB_RESET, 0, 0, NULL);
        trace_vsoc_reset();
    }
}

static void vsoc_instance_init(Object *obj)
{
    VsocPciState *s = VSOC_PCI(obj);

    s->mmio_fd = s->evt_fd = -1;
    object_property_add_uint64_ptr(obj, "stat-mmio-reads", &s->stat_mmio_rd, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-mmio-writes", &s->stat_mmio_wr, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-dma-reads", &s->stat_dma_rd, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-dma-writes", &s->stat_dma_wr, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-dma-errors", &s->stat_dma_err, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-msi", &s->stat_msi, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "stat-msi-suppressed", &s->stat_msi_suppressed,
                                   OBJ_PROP_FLAG_READ);
}

static const Property vsoc_properties[] = {
    DEFINE_PROP_STRING("socket", VsocPciState, socket_path),
    DEFINE_PROP_UINT32("connect-timeout", VsocPciState, connect_timeout_ms, 10000),
};

static void vsoc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = vsoc_realize;
    k->exit = vsoc_exit;
    k->vendor_id = VSOC_PCI_VENDOR_ID;
    k->device_id = VSOC_PCI_DEVICE_ID;
    k->revision = VSOC_PCI_REVISION;
    k->class_id = PCI_CLASS_SYSTEM_OTHER;
    rc->phases.hold = vsoc_reset_hold;
    dc->desc = "vSoC-Bringup DMA/CRC accelerator (Verilator RTL co-simulation)";
    device_class_set_props(dc, vsoc_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo vsoc_types[] = {
    {
        .name          = TYPE_VSOC_PCI,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(VsocPciState),
        .instance_init = vsoc_instance_init,
        .class_init    = vsoc_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(vsoc_types)
