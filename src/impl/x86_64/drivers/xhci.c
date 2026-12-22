// xhci.c - USB 3 host controller (xHCI): mice, keyboards, USB sticks, hubs,
// network adapters
//
// The controller works from rings of 16-byte TRBs in memory: a command ring
// (we ask it to give a device an address, set up an endpoint, ...), one
// transfer ring per endpoint (data to and from a device), and an event ring
// where it reports what finished. A doorbell register tells it to look at a
// ring. Everything here polls the event ring (no interrupt is needed): during
// setup by waiting for each answer, afterwards from the timer interrupt.
//
// Reference: the eXtensible Host Controller Interface specification 1.2, and
// the USB 2.0 spec chapter 9 (device requests) and HID 1.11 appendix B (boot
// protocol mouse); for sticks, the USB Mass Storage Bulk-Only Transport 1.0
// and the SCSI block commands (SBC-3: READ CAPACITY, READ and WRITE (10));
// for hubs, USB 2.0 chapter 11 and USB 3.2 chapter 10 (hub class requests).
//
// Hubs: a device behind one is addressed with a route string (a hub port
// number per tier, up to 5 tiers) and its root port; a low- or full-speed
// device behind a high-speed hub also names that hub's transaction
// translator. A hub reports plugs on its status endpoint; its ports are then
// looked at again from usb_service, as the root ports are.
//
// Network adapters: CDC-ECM (USB CDC 1.2, ECM 1.2), one Ethernet frame per
// bulk transfer. Many adapters (Realtek RTL8153 among them) offer it as a
// second configuration next to their own; every configuration is looked at.
// The adapter is the network card when there is no other wired one.
#include "drivers/usb.h"
#include "sys/smp.h"
#include "drivers/msi.h"
#include "drivers/pci.h"
#include "drivers/paging.h"
#include "drivers/heap.h"
#include "drivers/timer.h"
#include "drivers/mouse.h"
#include "drivers/keyboard.h"
#include "drivers/nic.h"
#include "net/net.h"
#include "lib/print.h"
#include "lib/string.h"
#include <stdint.h>

#define PAGE_PCD 0x10
#define PAGE_PWT 0x08

/* ---- Registers -------------------------------------------------------------- */

/* Capability registers (offsets from the BAR) */
#define CAP_LENGTH     0x00
#define CAP_HCSPARAMS1 0x04
#define CAP_HCSPARAMS2 0x08
#define CAP_HCCPARAMS1 0x10
#define CAP_DBOFF      0x14
#define CAP_RTSOFF     0x18

/* Operational registers (offsets from BAR + CAPLENGTH) */
#define OP_USBCMD   0x00
#define OP_USBSTS   0x04
#define OP_PAGESIZE 0x08
#define OP_CRCR     0x18
#define OP_DCBAAP   0x30
#define OP_CONFIG   0x38
#define OP_PORTSC   0x400            /* + 0x10 per port */

#define CMD_RUN     (1u << 0)
#define CMD_RESET   (1u << 1)
#define STS_HALTED  (1u << 0)
#define STS_NOT_READY (1u << 11)

/* PORTSC bits */
#define PORT_CONNECT  (1u << 0)
#define PORT_ENABLED  (1u << 1)
#define PORT_RESET    (1u << 4)
#define PORT_POWER    (1u << 9)
#define PORT_SPEED(v) (((v) >> 10) & 0xF)
#define PORT_CHANGES  (0x7Fu << 17)  /* write 1 to clear */
#define PORT_RESET_CHANGE (1u << 21)
/* Bits that keep their value when written back (the rest are write-1-to-
 * clear or have side effects): see xHCI 5.4.8. */
#define PORT_KEEP     0x0E01C3E0u

/* Interrupter 0 (offsets from BAR + RTSOFF) */
#define IR0_IMAN    0x20     /* bit 0: pending (write 1 to clear), bit 1: enabled */
#define IR0_IMOD    0x24     /* moderation: minimum gap between interrupts, 250 ns units */
#define IR0_ERSTSZ  0x28
#define IR0_ERSTBA  0x30
#define IR0_ERDP    0x38

/* Speeds (PORTSC and slot context) */
#define SPEED_FULL  1
#define SPEED_LOW   2
#define SPEED_HIGH  3
#define SPEED_SUPER 4

/* ---- TRBs ------------------------------------------------------------------ */

typedef struct {
    uint64_t param;
    uint32_t status;
    uint32_t control;
} __attribute__((packed)) trb_t;

#define TRB_CYCLE      (1u << 0)
#define TRB_TOGGLE     (1u << 1)     /* link TRB: flip the cycle bit */
#define TRB_ISP        (1u << 2)     /* interrupt on short packet */
#define TRB_IOC        (1u << 5)     /* make an event when done */
#define TRB_IDT        (1u << 6)     /* data inside the TRB (setup stage) */
#define TRB_DIR_IN     (1u << 16)
#define TRB_TYPE(t)    ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)

enum {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_EP = 12, TRB_EVALUATE = 13,
    TRB_RESET_EP = 14, TRB_SET_DEQUEUE = 16,
    TRB_EV_TRANSFER = 32, TRB_EV_COMMAND = 33, TRB_EV_PORT = 34,
};

#define CC_SUCCESS     1
#define CC_STALL       6
#define CC_SHORT       13

#define RING_TRBS 64

typedef struct {
    trb_t *trbs;
    int enqueue;
    uint32_t cycle;
} ring_t;

/* ---- State ----------------------------------------------------------------- */

#define MAX_DEVICES 32
#define MAX_TIERS   5               /* hubs below the root port (USB allows 5) */
#define HID_KEYBOARD 1              /* = the boot interface protocol numbers */
#define HID_MOUSE    2
#define HID_POINTER  3              /* a tablet, touchscreen or mouse in the report protocol */

/* Where a value is in a report (HID report protocol): bit offset, size. */
typedef struct {
    uint16_t off;
    uint8_t size, abs;
    int32_t min, max;
} hfield_t;

/* One HID interface (a device such as a wireless receiver can have a
 * keyboard and a mouse) and its interrupt IN endpoint. Boot protocol for
 * keyboards and mice; a pointer's report is read with its descriptor. */
#define MAX_HID 3
typedef struct {
    int kind;                       /* HID_MOUSE, HID_KEYBOARD, HID_POINTER; 0: not used */
    uint16_t rdesc_len;             /* HID_POINTER: the report descriptor's length */
    uint8_t report_id;              /* 0: the reports have no ID byte */
    hfield_t x, y, wheel;
    uint16_t btn_off;
    uint8_t btn_count;
    uint8_t iface;
    int dci;                        /* device context index of the endpoint */
    int len;
    ring_t ring;
    uint8_t *report;                /* where the controller writes a report */
    uint8_t last[8];                /* keyboard: the previous report */
} hid_t;

typedef struct {
    int port;                       /* 1-based root port (behind hubs: the first hub's) */
    int speed;
    int slot;
    int hub_slot, hub_port;         /* behind a hub: its slot and port (0: on a root port) */
    uint32_t route;                 /* route string: the hub port of each tier, 4 bits each */
    int tier;                       /* hubs between it and the root port */
    int tt_slot, tt_port;           /* low/full speed behind a high-speed hub: its translator */
    /* A hub. */
    int hub_ports;                  /* 0: not (yet) a working hub */
    int hub_ss;                     /* a USB 3 hub (its other half is a USB 2 hub) */
    int hub_dci, hub_mps;
    uint8_t hub_interval;
    ring_t hub_ring;
    uint8_t *hub_change;            /* the bitmap of ports that changed, from the status endpoint */
    volatile int hub_changed;
    uint16_t vendor, product;
    uint8_t dev_class, if_class, if_subclass, if_protocol;
    hid_t hid[MAX_HID];
    int hid_count;
    const char *note;               /* why it is not used, if it is not */
    ring_t ep0;
    void *in_ctx, *out_ctx;
    /* A USB stick (mass storage, SCSI over bulk-only transport). */
    int storage;                    /* 1: ready to read and write */
    uint8_t st_in_ep, st_out_ep;    /* endpoint addresses (0x81, 0x02, ...) */
    int st_in_dci, st_out_dci;
    uint16_t st_in_mps, st_out_mps;
    ring_t st_in, st_out;
    uint32_t st_tag;
    uint64_t st_sectors;            /* 512-byte blocks */
    /* A network adapter (CDC-ECM). */
    int net;                        /* 1: in use as the network card */
    int net_in_dci, net_out_dci;
    uint16_t net_in_mps, net_out_mps;
    ring_t net_in, net_out;
    uint8_t configs;                /* how many configurations it has */
} usb_device_t;

/* Keyboard repeat (USB keyboards only say what is held down). */
static uint8_t repeat_code;
static uint32_t repeat_tick;

static volatile uint8_t *mmio;
static volatile uint8_t *op;
static volatile uint8_t *rt;
static volatile uint32_t *doorbells;
static int ctx_size = 32;           /* 64 if HCCPARAMS1.CSZ */
static int max_slots, max_ports;
static uint64_t *dcbaa;
static ring_t cmd_ring;
static trb_t *event_ring;
static int event_dequeue;
static uint32_t event_cycle = 1;
static usb_device_t devices[MAX_DEVICES];
static int device_count, mouse_count, keyboard_count;
static int found;
static uint16_t ctrl_vendor, ctrl_device;
static char description[96];
static volatile int busy;           /* setup is waiting on the event ring */
static volatile int rescan_wanted;

static uint32_t r32(volatile uint8_t *base, uint32_t off) { return *(volatile uint32_t *)(base + off); }
static void w32(volatile uint8_t *base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }
static void w64(volatile uint8_t *base, uint32_t off, uint64_t v) {
    w32(base, off, (uint32_t)v);
    w32(base, off + 4, (uint32_t)(v >> 32));
}

static uint64_t mmio_size;                  /* how much of the BAR is mapped at `mmio` */

/* Zeroed memory with the given alignment (devices get virt_to_phys of it).
 * Never freed. */
static void *dma_alloc(uint64_t size, uint64_t align) {
    uint8_t *raw = kmalloc(size + align);
    if (!raw) return 0;
    uint8_t *p = (uint8_t *)(((uint64_t)raw + align - 1) & ~(align - 1));
    memset(p, 0, size);
    return p;
}

static void delay_ms(uint32_t ms) {
    uint32_t start = get_tick(), ticks = (ms * TIMER_FREQ + 999) / 1000;
    while ((uint32_t)(get_tick() - start) < ticks) cpu_wait();
}

/* ---- Rings ----------------------------------------------------------------- */

static int ring_init(ring_t *r) {
    r->trbs = dma_alloc(RING_TRBS * sizeof(trb_t), 4096);
    if (!r->trbs) return -1;
    r->enqueue = 0;
    r->cycle = 1;
    trb_t *link = &r->trbs[RING_TRBS - 1];
    link->param = virt_to_phys(r->trbs);
    link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE;
    return 0;
}

/* Put a TRB on a ring (the cycle bit is set here); returns where it went. */
static trb_t *ring_push(ring_t *r, uint64_t param, uint32_t status, uint32_t control) {
    trb_t *t = &r->trbs[r->enqueue];
    t->param = param;
    t->status = status;
    __asm__ volatile("" ::: "memory");
    t->control = (control & ~TRB_CYCLE) | r->cycle;
    if (++r->enqueue == RING_TRBS - 1) {          /* reached the link TRB: hand it over */
        trb_t *link = &r->trbs[RING_TRBS - 1];
        link->control = (link->control & ~TRB_CYCLE) | r->cycle;
        r->enqueue = 0;
        r->cycle ^= 1;
    }
    return t;
}

static void ring_doorbell(int slot, int target) {
    __asm__ volatile("mfence" ::: "memory");
    doorbells[slot] = (uint32_t)target;
}

/* The next event, if there is one. */
static int event_pop(trb_t *out) {
    trb_t *e = &event_ring[event_dequeue];
    if ((e->control & TRB_CYCLE) != event_cycle) return 0;
    *out = *e;
    if (++event_dequeue == RING_TRBS) {
        event_dequeue = 0;
        event_cycle ^= 1;
    }
    w64(rt, IR0_ERDP, virt_to_phys(&event_ring[event_dequeue]) | (1u << 3));   /* EHB: handled */
    return 1;
}

static void handle_transfer(const trb_t *e);

/* Wait for the event that answers `trb` (a command or the last TRB of a
 * transfer). Other events met on the way are handled normally. Returns the
 * completion code, or -1 after `ms` milliseconds. */
static int wait_for(trb_t *trb, uint32_t ms, trb_t *event_out) {
    uint32_t start = get_tick(), ticks = (ms * TIMER_FREQ + 999) / 1000 + 1;
    for (;;) {
        trb_t e;
        while (event_pop(&e)) {
            uint32_t type = TRB_GET_TYPE(e.control);
            if ((type == TRB_EV_COMMAND || type == TRB_EV_TRANSFER) && e.param == virt_to_phys(trb)) {
                if (event_out) *event_out = e;
                return (int)(e.status >> 24);
            }
            if (type == TRB_EV_TRANSFER) handle_transfer(&e);
            if (type == TRB_EV_PORT) rescan_wanted = 1;
        }
        if ((uint32_t)(get_tick() - start) >= ticks) return -1;
        __asm__ volatile("pause");
    }
}

static int command(uint64_t param, uint32_t status, uint32_t control, trb_t *event_out) {
    trb_t *t = ring_push(&cmd_ring, param, status, control);
    ring_doorbell(0, 0);
    return wait_for(t, 500, event_out);
}

/* ---- Contexts -------------------------------------------------------------- */

/* Input context: entry 0 is the input control context, 1 the slot, 2 EP0,
 * n+1 endpoint n (DCI n). Output (device) context: 0 slot, n endpoint n. */
static uint32_t *in_entry(usb_device_t *d, int i) { return (uint32_t *)((uint8_t *)d->in_ctx + i * ctx_size); }

static int ep0_max_packet(int speed) {
    switch (speed) {
    case SPEED_SUPER: return 512;
    case SPEED_HIGH:  return 64;
    default:          return 8;
    }
}

/* ---- Control transfers ----------------------------------------------------- */

static int control(usb_device_t *d, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   void *data, uint16_t length) {
    uint64_t setup = type | ((uint64_t)request << 8) | ((uint64_t)value << 16) |
                     ((uint64_t)index << 32) | ((uint64_t)length << 48);
    int in = (type & 0x80) != 0;
    uint32_t trt = length ? (in ? 3u : 2u) : 0u;
    ring_push(&d->ep0, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (trt << 16));
    if (length)
        ring_push(&d->ep0, virt_to_phys(data), length, TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0));
    trb_t *status = ring_push(&d->ep0, 0, 0,
                              TRB_TYPE(TRB_STATUS) | TRB_IOC | ((length && in) ? 0 : TRB_DIR_IN));
    ring_doorbell(d->slot, 1);
    int cc = wait_for(status, 1000, 0);
    return cc == CC_SUCCESS ? 0 : -1;
}

static int get_descriptor(usb_device_t *d, uint8_t type, uint8_t index, void *buf, uint16_t len) {
    return control(d, 0x80, 6, (uint16_t)((type << 8) | index), 0, buf, len);
}

/* ---- Device setup ---------------------------------------------------------- */

/* Reset a root port; returns its speed, or 0 if nothing is there. */
static int port_reset(int port) {
    uint32_t off = OP_PORTSC + 0x10 * (uint32_t)(port - 1);
    uint32_t v = r32(op, off);
    if (!(v & PORT_CONNECT)) return 0;
    w32(op, off, (v & PORT_KEEP) | PORT_RESET);
    for (int i = 0; i < 50; i++) {
        delay_ms(10);
        v = r32(op, off);
        if ((v & PORT_RESET_CHANGE) && !(v & PORT_RESET)) break;
    }
    w32(op, off, (v & PORT_KEEP) | PORT_CHANGES);           /* clear the change bits */
    delay_ms(20);                                           /* recovery time */
    v = r32(op, off);
    if (!(v & PORT_ENABLED)) return 0;
    return (int)PORT_SPEED(v);
}

static int address_device(usb_device_t *d) {
    trb_t ev;
    if (command(0, 0, TRB_TYPE(TRB_ENABLE_SLOT), &ev) != CC_SUCCESS) {
        d->note = "controller gave no slot";
        return -1;
    }
    d->slot = (int)(ev.control >> 24);
    if (d->slot < 1 || d->slot > max_slots) { d->note = "bad slot"; return -1; }

    d->out_ctx = dma_alloc((uint64_t)ctx_size * 32, 64);
    d->in_ctx = dma_alloc((uint64_t)ctx_size * 33, 64);
    if (!d->out_ctx || !d->in_ctx || ring_init(&d->ep0) != 0) { d->note = "out of memory"; return -1; }
    dcbaa[d->slot] = virt_to_phys(d->out_ctx);

    uint32_t *icc = in_entry(d, 0), *slot = in_entry(d, 1), *ep0 = in_entry(d, 2);
    icc[1] = 0x3;                                           /* add: slot, EP0 */
    slot[0] = (d->route & 0xFFFFF) | ((uint32_t)d->speed << 20) | (1u << 27);   /* route, speed, one entry */
    slot[1] = (uint32_t)d->port << 16;                      /* root hub port */
    slot[2] = (uint32_t)d->tt_slot | (uint32_t)d->tt_port << 8;   /* (behind a high-speed hub) */
    ep0[1] = (3u << 1) | (4u << 3) | ((uint32_t)ep0_max_packet(d->speed) << 16);   /* CErr 3, control */
    uint64_t deq = virt_to_phys(d->ep0.trbs) | 1;
    ep0[2] = (uint32_t)deq;
    ep0[3] = (uint32_t)(deq >> 32);
    ep0[4] = 8;                                             /* average TRB length */

    int cc = command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_ADDRESS_DEVICE) | ((uint32_t)d->slot << 24), 0);
    if (cc != CC_SUCCESS) { d->note = "did not take an address"; return -1; }
    return 0;
}

/* Full- and low-speed devices: the first 8 bytes of the device descriptor
 * say how big EP0's packets really are; tell the controller if not 8. */
static int fix_ep0_size(usb_device_t *d, uint8_t *buf) {
    if (get_descriptor(d, 1, 0, buf, 8) != 0) return -1;
    int mps = buf[7];
    if (d->speed == SPEED_SUPER) mps = 1 << mps;
    if (mps == ep0_max_packet(d->speed) || mps < 8) return 0;
    uint32_t *icc = in_entry(d, 0), *ep0 = in_entry(d, 2);
    icc[0] = 0;
    icc[1] = 0x2;                                           /* evaluate EP0 */
    ep0[1] = (ep0[1] & 0xFFFF) | ((uint32_t)mps << 16);
    return command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_EVALUATE) | ((uint32_t)d->slot << 24), 0)
           == CC_SUCCESS ? 0 : -1;
}

/* xHCI wants the polling interval as 2^n * 125 us. */
static uint32_t xhci_interval(int speed, uint8_t b_interval) {
    if (speed == SPEED_HIGH || speed == SPEED_SUPER) {
        int n = b_interval ? b_interval - 1 : 0;
        return (uint32_t)(n > 15 ? 15 : n);
    }
    uint32_t frames = b_interval ? b_interval : 1, n = 3;   /* 1 ms = 2^3 * 125 us */
    while (n < 10 && (1u << (n + 1)) <= frames * 8) n++;
    return n;
}

static void queue_report(usb_device_t *d, hid_t *h) {
    ring_push(&h->ring, virt_to_phys(h->report), (uint32_t)h->len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(d->slot, h->dci);
}

/* ---- HID report descriptors (HID 1.11 6.2.2) --------------------------------------
 * Enough of one to find a pointer: X and Y (generic desktop), the buttons
 * (or a touchscreen's tip switch) and the wheel, in the first report that has
 * X and Y; where each is, how big, absolute or relative, and its range. */

static uint8_t *rdesc_buf;

static int parse_pointer(usb_device_t *d, hid_t *h) {
    uint16_t len = h->rdesc_len > 1024 ? 1024 : h->rdesc_len;
    if (!rdesc_buf && !(rdesc_buf = dma_alloc(1024, 64))) return -1;
    if (control(d, 0x81, 6, 0x2200, h->iface, rdesc_buf, len) != 0) return -1;
    const uint8_t *p = rdesc_buf;
    uint32_t page = 0, rsize = 0, rcount = 0, rid = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t usages[16], nusage = 0, umin = 0, umax = 0, have_range = 0;
    struct { uint8_t id; uint16_t pos; } pos[16];
    int npos = 0, found = 0;
    hfield_t fx = { 0 }, fy = { 0 }, fw = { 0 };
    uint16_t boff = 0;
    uint8_t bcount = 0, bid = 0, xid = 0, wid = 0;
    int have_x = 0, have_y = 0, have_b = 0, have_w = 0;
    for (uint32_t i = 0; i < len;) {
        uint8_t b = p[i];
        if (b == 0xFE) {                                    /* a long item */
            if (i + 1 >= len) break;
            i += 3u + p[i + 1];
            continue;
        }
        uint32_t size = (b & 3) == 3 ? 4 : (b & 3), type = (b >> 2) & 3, tag = b >> 4;
        if (i + 1 + size > len) break;
        uint32_t u = 0;
        for (uint32_t k = 0; k < size; k++) u |= (uint32_t)p[i + 1 + k] << (8 * k);
        int32_t s = size == 1 ? (int8_t)u : size == 2 ? (int16_t)u : (int32_t)u;
        i += 1 + size;
        if (type == 1) {                                    /* global */
            if (tag == 0) page = u;
            else if (tag == 1) lmin = s;
            else if (tag == 2) lmax = lmin < 0 ? s : (int32_t)u;
            else if (tag == 7) rsize = u;
            else if (tag == 8) rid = u;
            else if (tag == 9) rcount = u;
        } else if (type == 2) {                             /* local */
            uint32_t full = size == 4 ? u : (page << 16 | u);
            if (tag == 0 && nusage < 16) usages[nusage++] = full;
            else if (tag == 1) { umin = full; have_range = 1; }
            else if (tag == 2) umax = full;
        } else if (type == 0) {                             /* main */
            if (tag == 8) {                                 /* Input */
                int k = 0;
                while (k < npos && pos[k].id != rid) k++;
                if (k == npos && npos < 16) {
                    pos[npos].id = (uint8_t)rid;
                    pos[npos].pos = rid ? 8 : 0;            /* (the ID byte comes first) */
                    npos++;
                }
                uint16_t at = k < 16 ? pos[k].pos : 0;
                if (!(u & 1)) {                             /* (constant: padding) */
                    for (uint32_t f = 0; f < rcount; f++) {
                        uint32_t use = f < nusage ? usages[f] : have_range ? umin + f : nusage ? usages[nusage - 1] : 0;
                        if (have_range && umax && use > umax) use = umax;
                        uint16_t off = (uint16_t)(at + f * rsize);
                        hfield_t fld = { off, (uint8_t)rsize, (uint8_t)!(u & 4), lmin, lmax };
                        if (use == 0x10030 && !have_x) { fx = fld; have_x = 1; xid = (uint8_t)rid; }
                        else if (use == 0x10031 && !have_y && have_x && rid == xid) { fy = fld; have_y = 1; }
                        else if (use == 0x10038 && !have_w) { fw = fld; have_w = 1; wid = (uint8_t)rid; }
                        else if (((use >> 16) == 9 || use == 0xD0042) && !have_b) {   /* buttons; a touch's tip */
                            boff = off;
                            bcount = (uint8_t)(use == 0xD0042 ? 1 : rcount - f > 3 ? 3 : rcount - f);
                            bid = (uint8_t)rid;
                            have_b = 1;
                        }
                    }
                }
                if (k < 16) pos[k].pos = (uint16_t)(at + rcount * rsize);
            }
            nusage = 0;
            have_range = 0;
            umin = umax = 0;
        }
        (void)found;
    }
    if (!have_x || !have_y || fx.size > 32 || fy.size > 32) return -1;
    h->report_id = xid;
    h->x = fx;
    h->y = fy;
    if (have_w && wid == xid) h->wheel = fw;
    if (have_b && bid == xid) {
        h->btn_off = boff;
        h->btn_count = bcount;
    }
    return 0;
}

/* A field's value out of a report (little-endian bits), sign-extended if its range is. */
static int32_t field(const uint8_t *r, int got, const hfield_t *f) {
    if (!f->size || (int)((f->off + f->size + 7) / 8) > got) return 0;
    uint64_t v = 0;
    for (int k = 0; k < (f->size + (f->off & 7) + 7) / 8 && k < 8; k++) v |= (uint64_t)r[f->off / 8 + k] << (8 * k);
    v = (v >> (f->off & 7)) & ((1ull << f->size) - 1);
    if (f->min < 0 && (v >> (f->size - 1)) & 1) return (int32_t)(v | ~((1ull << f->size) - 1));
    return (int32_t)v;
}

static void pointer_report(hid_t *h, const uint8_t *r, int got) {
    if (h->report_id) {
        if (got < 1 || r[0] != h->report_id) return;
    }
    int buttons = 0;
    for (int b = 0; b < h->btn_count; b++)
        if (h->btn_off + b < got * 8 && (r[(h->btn_off + b) / 8] >> ((h->btn_off + b) & 7)) & 1) buttons |= 1 << b;
    int wheel = h->wheel.size ? field(r, got, &h->wheel) : 0;
    int32_t x = field(r, got, &h->x), y = field(r, got, &h->y);
    if (h->x.abs && h->y.abs) {
        int32_t wx = h->x.max - h->x.min, wy = h->y.max - h->y.min;
        if (wx <= 0 || wy <= 0) return;
        mouse_report_abs("USB tablet", buttons, (int)((int64_t)(x - h->x.min) * 65535 / wx),
                         (int)((int64_t)(y - h->y.min) * 65535 / wy), wheel);
    } else {
        mouse_report("USB", buttons, x, y, wheel);
    }
}

/* Set up the endpoints of the HID interfaces found, select the
 * configuration, and switch each interface to the boot protocol. */
static int setup_hid(usb_device_t *d, uint8_t config_value, const uint16_t *mps, const uint8_t *b_interval) {
    uint32_t *icc = in_entry(d, 0), *slot = in_entry(d, 1);
    memset(d->in_ctx, 0, (uint64_t)ctx_size * 33);
    memcpy(slot, d->out_ctx, (uint64_t)ctx_size);           /* current slot context */
    icc[1] = 1u;                                            /* add: slot */
    int last_dci = 1;
    for (int i = 0; i < d->hid_count; i++) {
        hid_t *h = &d->hid[i];
        h->len = mps[i] > 64 ? 64 : mps[i];
        h->report = dma_alloc(64, 64);
        if (!h->report || ring_init(&h->ring) != 0) { d->note = "out of memory"; return -1; }
        uint32_t *ep = in_entry(d, h->dci + 1);
        icc[1] |= 1u << h->dci;
        if (h->dci > last_dci) last_dci = h->dci;
        ep[0] = xhci_interval(d->speed, b_interval[i]) << 16;
        ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)mps[i] << 16);   /* CErr 3, interrupt IN */
        uint64_t deq = virt_to_phys(h->ring.trbs) | 1;
        ep[2] = (uint32_t)deq;
        ep[3] = (uint32_t)(deq >> 32);
        ep[4] = (uint32_t)mps[i] | ((uint32_t)mps[i] << 16);   /* average TRB length, max ESIT payload */
    }
    slot[0] = (slot[0] & ~(0x1Fu << 27)) | ((uint32_t)last_dci << 27);

    if (command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0)
        != CC_SUCCESS) { d->note = "endpoint setup failed"; return -1; }
    if (control(d, 0x00, 9, config_value, 0, 0, 0) != 0) { d->note = "SET_CONFIGURATION failed"; return -1; }
    for (int i = 0; i < d->hid_count; i++) {
        hid_t *h = &d->hid[i];
        if (h->kind == HID_POINTER) {
            if (parse_pointer(d, h) != 0) {                 /* no X and Y in it: not ours */
                h->kind = 0;
                continue;
            }
        } else {
            control(d, 0x21, 0x0B, 0, h->iface, 0, 0);      /* SET_PROTOCOL: boot (may be refused) */
        }
        control(d, 0x21, 0x0A, 0, h->iface, 0, 0);          /* SET_IDLE: report only on change */
        if (h->kind == HID_KEYBOARD) keyboard_count++;
        else mouse_count++;
        queue_report(d, h);
    }
    return 0;
}

/* ---- USB sticks (mass storage) ------------------------------------------------
 * Bulk-only transport: a 31-byte command block (CBW) goes out, the data moves
 * in or out, and a 13-byte status (CSW) comes back. The commands are SCSI.
 * Data passes through one 64 KiB buffer that never crosses a 64 KiB line
 * (a TRB's buffer must not). Only 512-byte blocks (every stick). */

#define ST_CHUNK 128                    /* sectors per command: 64 KiB */
static uint8_t *st_buf, *st_cbw, *st_csw;

static int bulk(usb_device_t *d, int in, void *buf, uint32_t len) {
    ring_t *r = in ? &d->st_in : &d->st_out;
    trb_t *t = ring_push(r, virt_to_phys(buf), len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | (in ? TRB_ISP : 0));
    ring_doorbell(d->slot, in ? d->st_in_dci : d->st_out_dci);
    trb_t ev;
    int cc = wait_for(t, 5000, &ev);
    if (cc == CC_SUCCESS || cc == CC_SHORT) return (int)(len - (ev.status & 0xFFFFFF));
    return cc == CC_STALL ? -2 : -1;
}

/* A halted endpoint: reset it on the controller, point its ring at the next
 * free TRB, and clear the halt on the device. */
static void clear_stall(usb_device_t *d, int in) {
    int dci = in ? d->st_in_dci : d->st_out_dci;
    ring_t *r = in ? &d->st_in : &d->st_out;
    command(0, 0, TRB_TYPE(TRB_RESET_EP) | ((uint32_t)dci << 16) | ((uint32_t)d->slot << 24), 0);
    command(virt_to_phys(&r->trbs[r->enqueue]) | r->cycle, 0,
            TRB_TYPE(TRB_SET_DEQUEUE) | ((uint32_t)dci << 16) | ((uint32_t)d->slot << 24), 0);
    control(d, 0x02, 1, 0, in ? d->st_in_ep : d->st_out_ep, 0, 0);   /* CLEAR_FEATURE(ENDPOINT_HALT) */
}

static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* One SCSI command; data (len bytes) in st_buf. 0 if the device says it worked. */
static int scsi(usb_device_t *d, const uint8_t *cdb, int cdb_len, uint32_t len, int in) {
    memset(st_cbw, 0, 31);
    st_cbw[0] = 'U'; st_cbw[1] = 'S'; st_cbw[2] = 'B'; st_cbw[3] = 'C';
    uint32_t tag = ++d->st_tag;
    memcpy(st_cbw + 4, &tag, 4);
    memcpy(st_cbw + 8, &len, 4);
    st_cbw[12] = in ? 0x80 : 0;
    st_cbw[14] = (uint8_t)cdb_len;
    memcpy(st_cbw + 15, cdb, (size_t)cdb_len);
    if (bulk(d, 0, st_cbw, 31) != 31) return -1;
    if (len && bulk(d, in, st_buf, len) == -2) clear_stall(d, in);   /* the status still follows */
    int n = bulk(d, 1, st_csw, 13);
    if (n == -2) {
        clear_stall(d, 1);
        n = bulk(d, 1, st_csw, 13);
    }
    if (n != 13 || memcmp(st_csw, "USBS", 4) || memcmp(st_csw + 4, &tag, 4)) return -1;
    return st_csw[12] == 0 ? 0 : -1;
}

static int setup_storage(usb_device_t *d, uint8_t config_value) {
    if (!st_buf) {
        st_buf = dma_alloc(ST_CHUNK * 512, 65536);
        st_cbw = dma_alloc(64, 64);
        st_csw = dma_alloc(64, 64);
    }
    if (!st_buf || !st_cbw || !st_csw || ring_init(&d->st_in) != 0 || ring_init(&d->st_out) != 0) {
        d->note = "out of memory";
        return -1;
    }
    uint32_t *icc = in_entry(d, 0), *slot = in_entry(d, 1);
    memset(d->in_ctx, 0, (uint64_t)ctx_size * 33);
    memcpy(slot, d->out_ctx, (uint64_t)ctx_size);
    icc[1] = 1u | 1u << d->st_in_dci | 1u << d->st_out_dci;
    for (int k = 0; k < 2; k++) {
        int dci = k ? d->st_in_dci : d->st_out_dci;
        uint32_t mps = k ? d->st_in_mps : d->st_out_mps;
        ring_t *r = k ? &d->st_in : &d->st_out;
        uint32_t *ep = in_entry(d, dci + 1);
        ep[1] = (3u << 1) | ((k ? 6u : 2u) << 3) | (mps << 16);   /* CErr 3, bulk IN / OUT */
        uint64_t deq = virt_to_phys(r->trbs) | 1;
        ep[2] = (uint32_t)deq;
        ep[3] = (uint32_t)(deq >> 32);
        ep[4] = 3072;                                       /* average TRB length (bulk) */
    }
    int last = d->st_in_dci > d->st_out_dci ? d->st_in_dci : d->st_out_dci;
    slot[0] = (slot[0] & ~(0x1Fu << 27)) | ((uint32_t)last << 27);
    if (command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0)
        != CC_SUCCESS) { d->note = "endpoint setup failed"; return -1; }
    if (control(d, 0x00, 9, config_value, 0, 0, 0) != 0) { d->note = "SET_CONFIGURATION failed"; return -1; }

    uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    scsi(d, inquiry, 6, 36, 1);
    int ready = 0;                                          /* sticks take a moment after power-on */
    for (int i = 0; i < 20 && !ready; i++) {
        uint8_t tur[6] = { 0 };
        ready = scsi(d, tur, 6, 0, 0) == 0;
        if (!ready) {
            uint8_t sense[6] = { 0x03, 0, 0, 0, 18, 0 };   /* REQUEST SENSE clears "medium changed" */
            scsi(d, sense, 6, 18, 1);
            delay_ms(100);
        }
    }
    uint8_t cap[10] = { 0x25 };                             /* READ CAPACITY (10) */
    if (!ready || scsi(d, cap, 10, 8, 1) != 0) { d->note = "storage: not ready"; return -1; }
    uint32_t last_lba = (uint32_t)st_buf[0] << 24 | st_buf[1] << 16 | st_buf[2] << 8 | st_buf[3];
    uint32_t block = (uint32_t)st_buf[4] << 24 | st_buf[5] << 16 | st_buf[6] << 8 | st_buf[7];
    if (block != 512) { d->note = "storage: blocks are not 512 bytes"; return -1; }
    d->st_sectors = (uint64_t)last_lba + 1;
    d->storage = 1;
    return 0;
}

static usb_device_t *stick(int n) {
    for (int i = 0; i < device_count; i++)
        if (devices[i].storage && n-- == 0) return &devices[i];
    return 0;
}

int usb_storage_count(void) {
    int n = 0;
    for (int i = 0; i < device_count; i++) n += devices[i].storage;
    return n;
}

uint64_t usb_storage_sectors(int n) {
    usb_device_t *d = stick(n);
    return d ? d->st_sectors : 0;
}

static int storage_io(int n, uint64_t lba, uint32_t count, void *buf, int write) {
    usb_device_t *d = stick(n);
    if (!d || lba + count > d->st_sectors) return -1;
    int was_busy = busy, r = 0;
    busy = 1;                                               /* the timer poll leaves the events alone */
    for (uint32_t done = 0; done < count && r == 0;) {
        uint32_t k = count - done > ST_CHUNK ? ST_CHUNK : count - done;
        uint8_t cdb[10] = { write ? 0x2A : 0x28 };          /* WRITE / READ (10) */
        put_be32(cdb + 2, (uint32_t)(lba + done));
        cdb[7] = (uint8_t)(k >> 8);
        cdb[8] = (uint8_t)k;
        if (write) memcpy(st_buf, (const uint8_t *)buf + (uint64_t)done * 512, (uint64_t)k * 512);
        r = scsi(d, cdb, 10, k * 512, !write);
        if (r == 0 && !write) memcpy((uint8_t *)buf + (uint64_t)done * 512, st_buf, (uint64_t)k * 512);
        done += k;
    }
    busy = was_busy;
    return r;
}

int usb_storage_read(int n, uint64_t lba, uint32_t count, void *buf) { return storage_io(n, lba, count, buf, 0); }
int usb_storage_write(int n, uint64_t lba, uint32_t count, const void *buf) {
    return storage_io(n, lba, count, (void *)buf, 1);
}

/* ---- Hubs ----------------------------------------------------------------------
 * Class requests to the hub (USB 2.0 11.24, USB 3.2 10.16): its descriptor,
 * port power, reset, status and the change bits (cleared by feature). */

#define HUB_PORT_RESET    4
#define HUB_PORT_POWER    8
#define HUB_C_CONNECTION  16
#define HUB_C_ENABLE      17
#define HUB_C_SUSPEND     18
#define HUB_C_OVERCURRENT 19
#define HUB_C_RESET       20
#define HUB_C_LINK_STATE  25
#define HUB_C_CONFIG_ERR  26
#define HUB_C_BH_RESET    29

static uint8_t *hub_buf;                /* (setup runs one device at a time) */

static int hub_port_status(usb_device_t *hub, int port, uint16_t *status, uint16_t *change) {
    if (control(hub, 0xA3, 0, 0, (uint16_t)port, hub_buf, 4) != 0) return -1;
    *status = (uint16_t)(hub_buf[0] | hub_buf[1] << 8);
    *change = (uint16_t)(hub_buf[2] | hub_buf[3] << 8);
    return 0;
}

static void hub_clear(usb_device_t *hub, int port, int feature) {
    control(hub, 0x23, 1, (uint16_t)feature, (uint16_t)port, 0, 0);
}

/* Every change bit the port has set, cleared (so the hub reports the next). */
static void hub_clear_changes(usb_device_t *hub, int port, uint16_t change) {
    if (change & 0x01) hub_clear(hub, port, HUB_C_CONNECTION);
    if (change & 0x08) hub_clear(hub, port, HUB_C_OVERCURRENT);
    if (change & 0x10) hub_clear(hub, port, HUB_C_RESET);
    if (hub->hub_ss) {
        if (change & 0x20) hub_clear(hub, port, HUB_C_BH_RESET);
        if (change & 0x40) hub_clear(hub, port, HUB_C_LINK_STATE);
        if (change & 0x80) hub_clear(hub, port, HUB_C_CONFIG_ERR);
    } else {
        if (change & 0x02) hub_clear(hub, port, HUB_C_ENABLE);
        if (change & 0x04) hub_clear(hub, port, HUB_C_SUSPEND);
    }
}

/* Reset a hub port; the speed of what is there, 0 if nothing came up. */
static int hub_port_reset(usb_device_t *hub, int port) {
    if (control(hub, 0x23, 3, HUB_PORT_RESET, (uint16_t)port, 0, 0) != 0) return 0;
    uint16_t status = 0, change = 0;
    for (int i = 0; i < 50; i++) {
        delay_ms(10);
        if (hub_port_status(hub, port, &status, &change) != 0) return 0;
        if ((change & 0x10) && !(status & 0x10)) break;
    }
    hub_clear_changes(hub, port, change);
    delay_ms(20);                                           /* reset recovery */
    if (!(status & 0x01) || !(status & 0x02)) return 0;     /* connected and enabled */
    if (hub->hub_ss) return SPEED_SUPER;
    return status & 0x200 ? SPEED_LOW : status & 0x400 ? SPEED_HIGH : SPEED_FULL;
}

static void queue_hub_status(usb_device_t *d) {
    ring_push(&d->hub_ring, virt_to_phys(d->hub_change), (uint32_t)(d->hub_mps > 8 ? 8 : d->hub_mps),
              TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(d->slot, d->hub_dci);
}

/* Tell the controller the device is a hub (its ports, the translator's
 * think time), set up its status endpoint, and power its ports. */
static int setup_hub(usb_device_t *d, uint8_t config_value) {
    if (d->tier >= MAX_TIERS) { d->note = "hub: more than 5 hubs deep"; return -1; }
    if (!hub_buf && !(hub_buf = dma_alloc(64, 64))) { d->note = "out of memory"; return -1; }
    int ss = d->speed == SPEED_SUPER;
    if (control(d, 0xA0, 6, ss ? 0x2A00 : 0x2900, 0, hub_buf, ss ? 12 : 9) != 0) {
        d->note = "hub: no hub descriptor";
        return -1;
    }
    int ports = hub_buf[2] > 15 ? 15 : hub_buf[2];          /* (a route string tier holds 15) */
    uint16_t chars = (uint16_t)(hub_buf[3] | hub_buf[4] << 8);
    uint32_t power_ms = (uint32_t)hub_buf[5] * 2;

    uint32_t *icc = in_entry(d, 0), *slot = in_entry(d, 1);
    memset(d->in_ctx, 0, (uint64_t)ctx_size * 33);
    memcpy(slot, d->out_ctx, (uint64_t)ctx_size);
    icc[1] = 1u;                                            /* add: slot */
    slot[0] |= 1u << 26;                                    /* a hub */
    slot[1] = (slot[1] & 0x00FFFFFFu) | (uint32_t)ports << 24;
    if (d->speed == SPEED_HIGH) slot[2] = (slot[2] & ~(3u << 16)) | (((chars >> 5) & 3u) << 16);   /* TT think time */
    if (d->hub_dci) {
        d->hub_change = dma_alloc(64, 64);
        if (!d->hub_change || ring_init(&d->hub_ring) != 0) { d->note = "out of memory"; return -1; }
        uint32_t *ep = in_entry(d, d->hub_dci + 1);
        icc[1] |= 1u << d->hub_dci;
        ep[0] = xhci_interval(d->speed, d->hub_interval ? d->hub_interval : 12) << 16;
        ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)d->hub_mps << 16);   /* CErr 3, interrupt IN */
        uint64_t deq = virt_to_phys(d->hub_ring.trbs) | 1;
        ep[2] = (uint32_t)deq;
        ep[3] = (uint32_t)(deq >> 32);
        ep[4] = (uint32_t)d->hub_mps | ((uint32_t)d->hub_mps << 16);
        slot[0] = (slot[0] & ~(0x1Fu << 27)) | ((uint32_t)d->hub_dci << 27);
    }
    if (command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0) != CC_SUCCESS) {
        d->note = "hub: endpoint setup failed";
        return -1;
    }
    if (control(d, 0x00, 9, config_value, 0, 0, 0) != 0) { d->note = "SET_CONFIGURATION failed"; return -1; }
    if (ss) control(d, 0x20, 12, (uint16_t)d->tier, 0, 0, 0);   /* SET_HUB_DEPTH */
    for (int p = 1; p <= ports; p++) control(d, 0x23, 3, HUB_PORT_POWER, (uint16_t)p, 0, 0);
    delay_ms(power_ms < 100 ? 100 : power_ms);              /* until the ports' power is good */
    d->hub_ports = ports;
    d->hub_ss = ss;
    if (d->hub_dci) queue_hub_status(d);
    return 0;
}

static int try_ecm(usb_device_t *d, uint8_t *buf);

static void setup_device(usb_device_t *d) {
    uint8_t *buf = dma_alloc(512, 64);
    if (!buf) { d->note = "out of memory"; return; }
    if (address_device(d) != 0) return;
    if (fix_ep0_size(d, buf) != 0) { d->note = "no device descriptor"; return; }
    if (get_descriptor(d, 1, 0, buf, 18) != 0) { d->note = "no device descriptor"; return; }
    d->dev_class = buf[4];
    d->vendor = (uint16_t)(buf[8] | buf[9] << 8);
    d->product = (uint16_t)(buf[10] | buf[11] << 8);
    d->configs = buf[17];

    if (get_descriptor(d, 2, 0, buf, 9) != 0) { d->note = "no configuration"; return; }
    uint16_t total = (uint16_t)(buf[2] | buf[3] << 8);
    if (total > 512) total = 512;
    if (get_descriptor(d, 2, 0, buf, total) != 0) { d->note = "no configuration"; return; }
    uint8_t config_value = buf[5];

    /* Walk the descriptors: the first interface (for lsusb), and each boot
     * keyboard or mouse interface with its interrupt IN endpoint. */
    int kind = 0, have_iface = 0, msc = 0, hubif = 0;
    uint16_t rdesc = 0;
    uint8_t iface = 0;
    uint16_t mps[MAX_HID];
    uint8_t interval[MAX_HID];
    for (int i = 0; i + 1 < total && buf[i] >= 2; i += buf[i]) {
        uint8_t len = buf[i], type = buf[i + 1];
        if (type == 4 && len >= 9) {
            if (!have_iface) {
                d->if_class = buf[i + 5];
                d->if_subclass = buf[i + 6];
                d->if_protocol = buf[i + 7];
                have_iface = 1;
            }
            int boot = buf[i + 5] == 3 && buf[i + 6] == 1;
            kind = boot && (buf[i + 7] == HID_MOUSE || buf[i + 7] == HID_KEYBOARD) ? buf[i + 7] : 0;
            if (!kind && buf[i + 5] == 3) kind = HID_POINTER;   /* (if its report has X and Y) */
            rdesc = 0;
            iface = buf[i + 2];
            msc = buf[i + 5] == 8 && buf[i + 6] == 6 && buf[i + 7] == 0x50 && !d->st_in_ep;   /* SCSI, bulk-only */
            hubif = buf[i + 5] == 9 && !d->hub_dci;
        } else if (type == 5 && len >= 7 && hubif && (buf[i + 2] & 0x80) && (buf[i + 3] & 3) == 3) {
            d->hub_dci = (buf[i + 2] & 0xF) * 2 + 1;           /* the status change endpoint */
            d->hub_mps = (buf[i + 4] | buf[i + 5] << 8) & 0x7FF;
            d->hub_interval = buf[i + 6];
            hubif = 0;
        } else if (type == 5 && len >= 7 && msc && (buf[i + 3] & 3) == 2) {   /* a bulk endpoint */
            uint16_t size = (uint16_t)((buf[i + 4] | buf[i + 5] << 8) & 0x7FF);
            if (buf[i + 2] & 0x80) {
                d->st_in_ep = buf[i + 2];
                d->st_in_dci = (buf[i + 2] & 0xF) * 2 + 1;
                d->st_in_mps = size;
            } else {
                d->st_out_ep = buf[i + 2];
                d->st_out_dci = (buf[i + 2] & 0xF) * 2;
                d->st_out_mps = size;
            }
        } else if (type == 0x21 && len >= 9 && kind == HID_POINTER && buf[i + 6] == 0x22) {
            rdesc = (uint16_t)(buf[i + 7] | buf[i + 8] << 8);  /* the HID descriptor: the report's length */
        } else if (type == 5 && len >= 7 && kind && (buf[i + 2] & 0x80) && (buf[i + 3] & 3) == 3 &&
                   d->hid_count < MAX_HID && (kind != HID_POINTER || rdesc)) {
            hid_t *h = &d->hid[d->hid_count];
            h->kind = kind;
            h->rdesc_len = rdesc;
            h->iface = iface;
            h->dci = (buf[i + 2] & 0xF) * 2 + 1;
            mps[d->hid_count] = (uint16_t)((buf[i + 4] | buf[i + 5] << 8) & 0x7FF);
            interval[d->hid_count] = buf[i + 6];
            d->hid_count++;
            kind = 0;                                       /* one endpoint per interface */
        }
    }
    if (d->hid_count) {
        if (setup_hid(d, config_value, mps, interval) != 0) d->hid_count = 0;
        return;
    }
    if (d->st_in_ep && d->st_out_ep) {
        setup_storage(d, config_value);
        return;
    }
    if (d->dev_class == 9 || d->if_class == 9) {
        setup_hub(d, config_value);
        return;
    }
    if (try_ecm(d, buf)) return;
    d->note = "no driver";
}

static int device_kinds(const usb_device_t *d) {
    int k = 0;
    for (int i = 0; i < d->hid_count; i++)
        if (d->hid[i].kind) k |= 1 << d->hid[i].kind;
    return k;
}

static usb_device_t *by_slot(int slot) {
    for (int i = 0; i < device_count; i++)
        if (devices[i].slot == slot) return &devices[i];
    return 0;
}

/* ---- Network adapters (CDC-ECM) ------------------------------------------------ */

#define NET_RX   16                     /* receive transfers kept queued */
#define NET_TX   16                     /* frames sent and not yet done */
#define NET_BUF  2048

typedef struct {
    uint8_t config_value, comm_if, data_if, data_alt, in_ep, out_ep, mac_index;
    uint16_t in_mps, out_mps;
} ecm_t;

static uint8_t *net_rx_buf[NET_RX], *net_tx_buf[NET_TX];
static int8_t net_rx_of[RING_TRBS];             /* which buffer each TRB of the IN ring holds */
static int net_slot, net_tx_next;
static volatile int net_tx_busy;
static uint8_t net_mac[6];
static nic_rx_cb_t net_cb;
static nic_stats_t net_stats;
static int net_dhcp_wanted;
static char net_name[40] = "USB Ethernet";

/* A configuration with a CDC Ethernet (ECM) interface and its data interface's bulk pair. */
static int parse_ecm(const uint8_t *buf, int total, ecm_t *e) {
    memset(e, 0, sizeof(*e));
    e->config_value = buf[5];
    int comm = 0, have_comm = 0, data = 0;
    e->data_if = 0xFF;
    for (int i = 0; i + 1 < total && buf[i] >= 2; i += buf[i]) {
        uint8_t len = buf[i], type = buf[i + 1];
        if (type == 4 && len >= 9) {
            comm = buf[i + 5] == 2 && buf[i + 6] == 6;      /* CDC, Ethernet Networking Control Model */
            if (comm && !have_comm) {
                e->comm_if = buf[i + 2];
                have_comm = 1;
            }
            data = have_comm && buf[i + 5] == 0x0A && buf[i + 2] == e->data_if;
            if (data) e->data_alt = buf[i + 3];
        } else if (type == 0x24 && comm && len >= 4) {      /* class-specific (functional) descriptors */
            if (buf[i + 2] == 0x06 && len >= 5) e->data_if = buf[i + 4];      /* union: the data interface */
            if (buf[i + 2] == 0x0F && len >= 13) e->mac_index = buf[i + 3];   /* Ethernet: the MAC string */
        } else if (type == 5 && len >= 7 && data && (buf[i + 3] & 3) == 2) {
            uint16_t mps = (uint16_t)((buf[i + 4] | buf[i + 5] << 8) & 0x7FF);
            if (buf[i + 2] & 0x80) {
                e->in_ep = buf[i + 2];
                e->in_mps = mps;
            } else {
                e->out_ep = buf[i + 2];
                e->out_mps = mps;
            }
        }
    }
    return have_comm && e->in_ep && e->out_ep;
}

static void queue_rx(usb_device_t *d, int k) {
    trb_t *t = ring_push(&d->net_in, virt_to_phys(net_rx_buf[k]), NET_BUF, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    net_rx_of[t - d->net_in.trbs] = (int8_t)k;
    ring_doorbell(d->slot, d->net_in_dci);
}

static int hexval(uint16_t c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static void net_irq(void) { }                  /* (frames come with the USB events) */
static void net_get_mac(uint8_t mac[6]) { memcpy(mac, net_mac, 6); }
static void net_set_rx(nic_rx_cb_t cb) { net_cb = cb; }
static void net_get_stats(nic_stats_t *out) { *out = net_stats; }

static int net_send(const void *frame, uint16_t len) {
    usb_device_t *d = net_slot ? by_slot(net_slot) : 0;
    if (!d || !d->net || len > NIC_MAX_FRAME || net_tx_busy >= NET_TX) {
        net_stats.tx_errors++;
        return -1;
    }
    uint8_t *b = net_tx_buf[net_tx_next];
    net_tx_next = (net_tx_next + 1) % NET_TX;
    memcpy(b, frame, len);
    uint32_t n = len;
    if (n % d->net_out_mps == 0) b[n++] = 0;      /* (a full last packet would need a zero-length one) */
    __sync_fetch_and_add(&net_tx_busy, 1);
    ring_push(&d->net_out, virt_to_phys(b), n, TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    ring_doorbell(d->slot, d->net_out_dci);
    net_stats.tx_packets++;
    net_stats.tx_bytes += len;
    return 0;
}

static nic_driver_t usbnet_drv = { net_name, NIC_IRQ_NONE, net_irq, net_get_mac, net_set_rx, net_get_stats, net_send };

/* A frame came in, or one went out. 1 if the transfer was the adapter's. */
static int net_transfer(usb_device_t *d, int dci, const trb_t *e) {
    if (!d->net) return 0;
    int cc = (int)(e->status >> 24);
    if (dci == d->net_out_dci) {
        if (net_tx_busy > 0) __sync_fetch_and_sub(&net_tx_busy, 1);
        if (cc != CC_SUCCESS && cc != CC_SHORT) net_stats.tx_errors++;
        return 1;
    }
    if (dci != d->net_in_dci) return 0;
    uint64_t at = (e->param - virt_to_phys(d->net_in.trbs)) / sizeof(trb_t);   /* (the event names the TRB) */
    if (at < RING_TRBS - 1) {
        int k = net_rx_of[at];
        int got = NET_BUF - (int)(e->status & 0xFFFFFF);
        if ((cc == CC_SUCCESS || cc == CC_SHORT) && got >= 14 && got <= NIC_MAX_FRAME + 4) {
            net_stats.rx_packets++;
            net_stats.rx_bytes += (uint32_t)got;
            if (net_cb) net_cb(net_rx_buf[k], (uint16_t)(got > NIC_MAX_FRAME ? NIC_MAX_FRAME : got));
        } else {
            net_stats.rx_errors++;
        }
        queue_rx(d, k);
        return 1;
    }
    return 1;
}

static int setup_ecm(usb_device_t *d, const ecm_t *e, uint8_t *buf) {
    if (net_slot && by_slot(net_slot)) { d->note = "a second USB network adapter (one is used)"; return -1; }
    if (nic_is_up() && nic_name() != net_name) {             /* (an adapter plugged in again is fine) */
        d->note = "network adapter (another network card is in use)";
        return -1;
    }
    for (int k = 0; k < NET_RX; k++)
        if (!net_rx_buf[k] && !(net_rx_buf[k] = dma_alloc(NET_BUF, 4096))) { d->note = "out of memory"; return -1; }
    for (int k = 0; k < NET_TX; k++)
        if (!net_tx_buf[k] && !(net_tx_buf[k] = dma_alloc(NET_BUF, 4096))) { d->note = "out of memory"; return -1; }
    if (ring_init(&d->net_in) != 0 || ring_init(&d->net_out) != 0) { d->note = "out of memory"; return -1; }
    d->net_in_dci = (e->in_ep & 0xF) * 2 + 1;
    d->net_out_dci = (e->out_ep & 0xF) * 2;
    d->net_in_mps = e->in_mps ? e->in_mps : 64;
    d->net_out_mps = e->out_mps ? e->out_mps : 64;
    uint32_t *icc = in_entry(d, 0), *slot = in_entry(d, 1);
    memset(d->in_ctx, 0, (uint64_t)ctx_size * 33);
    memcpy(slot, d->out_ctx, (uint64_t)ctx_size);
    icc[1] = 1u | 1u << d->net_in_dci | 1u << d->net_out_dci;
    for (int k = 0; k < 2; k++) {
        int dci = k ? d->net_in_dci : d->net_out_dci;
        uint32_t mps = k ? d->net_in_mps : d->net_out_mps;
        ring_t *r = k ? &d->net_in : &d->net_out;
        uint32_t *ep = in_entry(d, dci + 1);
        ep[1] = (3u << 1) | ((k ? 6u : 2u) << 3) | (mps << 16);   /* CErr 3, bulk IN / OUT */
        uint64_t deq = virt_to_phys(r->trbs) | 1;
        ep[2] = (uint32_t)deq;
        ep[3] = (uint32_t)(deq >> 32);
        ep[4] = 1514;                                       /* average TRB length: a frame */
    }
    int last = d->net_in_dci > d->net_out_dci ? d->net_in_dci : d->net_out_dci;
    slot[0] = (slot[0] & ~(0x1Fu << 27)) | ((uint32_t)last << 27);
    if (command(virt_to_phys(d->in_ctx), 0, TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24), 0) != CC_SUCCESS) {
        d->note = "network adapter: endpoint setup failed";
        return -1;
    }
    if (control(d, 0x00, 9, e->config_value, 0, 0, 0) != 0) { d->note = "SET_CONFIGURATION failed"; return -1; }
    if (e->data_alt && control(d, 0x01, 11, e->data_alt, e->data_if, 0, 0) != 0) {   /* SET_INTERFACE: the bulk pair */
        d->note = "network adapter: SET_INTERFACE failed";
        return -1;
    }
    control(d, 0x21, 0x43, 0x0E, e->comm_if, 0, 0);          /* packet filter: own, broadcast, multicast */

    /* The MAC address: a string of 12 hex digits. */
    int ok = 0;
    if (e->mac_index && control(d, 0x80, 6, (uint16_t)(0x0300 | e->mac_index), 0x0409, buf, 64) == 0 && buf[0] >= 26) {
        ok = 1;
        for (int i = 0; i < 12 && ok; i++) {
            int v = hexval((uint16_t)(buf[2 + 2 * i] | buf[3 + 2 * i] << 8));
            if (v < 0) ok = 0;
            else if (i & 1) net_mac[i / 2] |= (uint8_t)v;
            else net_mac[i / 2] = (uint8_t)(v << 4);
        }
    }
    if (!ok) {                                              /* a made-up, locally administered one */
        uint8_t made[6] = { 0x02, 0x54, 0x4F, (uint8_t)(d->vendor >> 8), (uint8_t)d->vendor, (uint8_t)d->product };
        memcpy(net_mac, made, 6);
    }
    d->net = 1;
    net_slot = d->slot;
    net_tx_busy = 0;
    memset(net_rx_of, 0, sizeof(net_rx_of));
    for (int k = 0; k < NET_RX; k++) queue_rx(d, k);
    k_snprintf(net_name, sizeof(net_name), "USB Ethernet %04x:%04x", d->vendor, d->product);
    nic_attach(&usbnet_drv);
    if (!net_is_up()) net_init();
    else nic_set_rx_handler(net_cb);
    net_dhcp_wanted = 1;
    return 0;
}

/* Every configuration: one with CDC-ECM is set up. 1 if so (or tried). */
static int try_ecm(usb_device_t *d, uint8_t *buf) {
    int n = d->configs ? d->configs : 1;
    for (int c = 0; c < n && c < 4; c++) {
        if (get_descriptor(d, 2, (uint8_t)c, buf, 9) != 0) continue;
        uint16_t total = (uint16_t)(buf[2] | buf[3] << 8);
        if (total > 512) total = 512;
        if (get_descriptor(d, 2, (uint8_t)c, buf, total) != 0) continue;
        ecm_t e;
        if (!parse_ecm(buf, total, &e)) continue;
        setup_ecm(d, &e, buf);
        return 1;
    }
    return 0;
}

/* Where a device is: "3", or "3.2.1" behind hubs (root port, then hub ports). */
static void place_text(const usb_device_t *d, char *out, int size) {
    k_snprintf(out, (size_t)size, "%d", d->port);
    for (int t = 0; t < d->tier; t++) {
        size_t at = strlen(out);
        k_snprintf(out + at, (size_t)size - at, ".%u", (d->route >> (4 * t)) & 0xF);
    }
}

/* A device was unplugged: forget it (and what was behind it, if a hub) and
 * give the controller its slot back. */
static void remove_device(int i) {
    int slot = devices[i].slot;
    if (devices[i].net && slot == net_slot) net_slot = 0;  /* (the controller may give the slot to the next device) */
    for (int j = 0; j < devices[i].hid_count; j++) {
        if (devices[i].hid[j].kind == HID_KEYBOARD) keyboard_count--;
        else if (devices[i].hid[j].kind) mouse_count--;
    }
    devices[i] = devices[--device_count];
    for (int j = 0; j < device_count; j++)
        if (devices[j].hub_slot == slot && slot) {
            remove_device(j);
            j = -1;                                         /* (the array moved) */
        }
    if (slot > 0 && slot <= max_slots) {
        command(0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)slot << 24), 0);
        dcbaa[slot] = 0;
    }
}

static void print_device(const usb_device_t *d) {
    char place[24];
    place_text(d, place, sizeof(place));
    kprintf("USB port %s: %04x:%04x class %u/%u/%u%s%s%s%s%s%s%s\n", place, d->vendor, d->product,
            d->if_class, d->if_subclass, d->if_protocol,
            (device_kinds(d) >> HID_KEYBOARD) & 1 ? ", keyboard" : "",
            (device_kinds(d) >> HID_MOUSE) & 1 ? ", mouse" : "",
            (device_kinds(d) >> HID_POINTER) & 1 ? ", tablet or touchscreen" : "",
            d->storage ? ", storage" : "", d->hub_ports ? ", hub" : "",
            d->note ? ": " : "", d->note ? d->note : "");
}

/* Look at a hub's ports: forget what went, set up what came (and the ports
 * of a hub that came, and so on). */
static void hub_scan(int hub_slot) {
    usb_device_t *hub = by_slot(hub_slot);
    if (!hub || !hub->hub_ports) return;
    hub->hub_changed = 0;
    for (int p = 1; p <= hub->hub_ports; p++) {
        hub = by_slot(hub_slot);                            /* (removals move the array) */
        if (!hub) return;
        uint16_t status, change;
        if (hub_port_status(hub, p, &status, &change) != 0) continue;
        hub_clear_changes(hub, p, change);
        int known = -1;
        for (int i = 0; i < device_count; i++)
            if (devices[i].hub_slot == hub_slot && devices[i].hub_port == p) known = i;
        if (known >= 0 && (!(status & 0x01) || (change & 0x01))) {   /* gone, or unplugged and back */
            remove_device(known);
            known = -1;
            hub = by_slot(hub_slot);
            if (!hub) return;
        }
        if (!(status & 0x01) || known >= 0 || device_count >= MAX_DEVICES) continue;
        int speed = hub_port_reset(hub, p);
        if (!speed) continue;
        usb_device_t *d = &devices[device_count++];
        memset(d, 0, sizeof(*d));
        d->port = hub->port;
        d->speed = speed;
        d->hub_slot = hub_slot;
        d->hub_port = p;
        d->tier = hub->tier + 1;
        d->route = hub->route | (uint32_t)p << (4 * hub->tier);
        if ((speed == SPEED_LOW || speed == SPEED_FULL) && hub->speed == SPEED_HIGH) {
            d->tt_slot = hub_slot;
            d->tt_port = p;
        } else {
            d->tt_slot = hub->tt_slot;
            d->tt_port = hub->tt_port;
        }
        setup_device(d);
        print_device(d);
        if (d->hub_ports) hub_scan(d->slot);
    }
}

static void scan_ports(void) {
    for (int port = 1; port <= max_ports && device_count < MAX_DEVICES; port++) {
        int known = 0;
        for (int i = 0; i < device_count; i++)
            if (devices[i].port == port) known = 1;
        if (known) continue;
        uint32_t v = r32(op, OP_PORTSC + 0x10 * (uint32_t)(port - 1));
        if (!(v & PORT_CONNECT)) continue;
        usb_device_t *d = &devices[device_count];
        memset(d, 0, sizeof(*d));
        d->port = port;
        d->speed = port_reset(port);
        if (!d->speed) continue;                            /* USB 3 half of a USB 2 device, etc. */
        device_count++;
        setup_device(d);
        print_device(d);
        if (d->hub_ports) hub_scan(d->slot);
    }
}

/* ---- Reports --------------------------------------------------------------- */

#define USAGES 0x65
/* USB key codes (HID usage page 7) to PS/2 scan code set 1; 0x80 set =
 * extended (E0 prefix). 0 = not translated. */
static const uint8_t usage_to_set1[USAGES] = {
    0, 0, 0, 0,
    0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26,   /* a-l */
    0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D,   /* m-x */
    0x15, 0x2C,                                                               /* y z */
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,               /* 1-0 */
    0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B,               /* Enter Esc BS Tab Space - = [ ] \ */
    0x2B, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A,                           /* # ; ' ` , . / Caps */
    0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,   /* F1-F12 */
    0, 0x46, 0,                                                               /* PrtSc ScrollLock Pause */
    0xD2, 0xC7, 0xC9, 0xD3, 0xCF, 0xD1,                                       /* Ins Home PgUp Del End PgDn */
    0xCD, 0xCB, 0xD0, 0xC8,                                                   /* Right Left Down Up */
    [0x64] = 0x56,                                                            /* the key left of Z (not on US keyboards) */
};

/* Modifier bits of byte 0: LCtrl LShift LAlt LGUI RCtrl RShift RAlt RGUI. */
static const uint8_t modifier_set1[8] = { 0x1D, 0x2A, 0x38, 0xDB, 0x9D, 0x36, 0xB8, 0xDC };

static void send_set1(uint8_t code, int release) {
    if (code & 0x80) keyboard_scancode(0xE0);
    keyboard_scancode((uint8_t)((code & 0x7F) | (release ? 0x80 : 0)));
}

static int report_has(const uint8_t *r, uint8_t usage) {
    for (int i = 2; i < 8; i++)
        if (r[i] == usage) return 1;
    return 0;
}

static void keyboard_report(hid_t *h, const uint8_t *r) {
    if (r[2] == 1) return;                                  /* "too many keys": keep the old state */
    uint8_t *old = h->last;
    for (int b = 0; b < 8; b++) {
        int was = (old[0] >> b) & 1, now = (r[0] >> b) & 1;
        if (was != now) send_set1(modifier_set1[b], !now);
    }
    for (int i = 2; i < 8; i++)                             /* released */
        if (old[i] >= 4 && old[i] < USAGES && !report_has(r, old[i]) && usage_to_set1[old[i]]) {
            send_set1(usage_to_set1[old[i]], 1);
            if (repeat_code == old[i]) repeat_code = 0;
        }
    for (int i = 2; i < 8; i++)                             /* pressed */
        if (r[i] >= 4 && r[i] < USAGES && !report_has(old, r[i]) && usage_to_set1[r[i]]) {
            send_set1(usage_to_set1[r[i]], 0);
            repeat_code = r[i];
            repeat_tick = get_tick() + TIMER_FREQ / 2;      /* repeat after 500 ms */
        }
    memcpy(old, r, 8);
}

static void handle_transfer(const trb_t *e) {
    int slot = (int)(e->control >> 24), dci = (int)((e->control >> 16) & 0x1F);
    for (int i = 0; i < device_count; i++) {
        usb_device_t *d = &devices[i];
        if (d->slot != slot) continue;
        if (net_transfer(d, dci, e)) return;
        if (d->hub_ports && d->hub_dci == dci) {            /* a hub port changed: usb_service looks */
            int cc = (int)(e->status >> 24);
            if (cc == CC_SUCCESS || cc == CC_SHORT) {
                d->hub_changed = 1;
                rescan_wanted = 1;
                queue_hub_status(d);
            }
            return;
        }
        for (int j = 0; j < d->hid_count; j++) {
            hid_t *h = &d->hid[j];
            if (h->dci != dci) continue;
            int cc = (int)(e->status >> 24);
            int got = h->len - (int)(e->status & 0xFFFFFF);
            if (cc == CC_SUCCESS || cc == CC_SHORT) {
                const uint8_t *r = h->report;
                if (h->kind == HID_MOUSE && got >= 3)
                    mouse_report("USB", r[0] & 7, (int8_t)r[1], (int8_t)r[2], got >= 4 ? (int8_t)r[3] : 0);
                else if (h->kind == HID_KEYBOARD && got >= 8)
                    keyboard_report(h, r);
                else if (h->kind == HID_POINTER)
                    pointer_report(h, r, got);
            }
            if (h->kind) queue_report(d, h);
            return;
        }
    }
}

/* Timer interrupt: collect reports, repeat a held key. */
static void usb_tick(void) {
    if (busy || !found) return;
    trb_t e;
    while (event_pop(&e)) {
        uint32_t type = TRB_GET_TYPE(e.control);
        if (type == TRB_EV_TRANSFER) handle_transfer(&e);
        else if (type == TRB_EV_PORT) rescan_wanted = 1;
    }
    if (repeat_code && (int32_t)(get_tick() - repeat_tick) >= 0) {
        send_set1(usage_to_set1[repeat_code], 0);          /* a second press, as PS/2 keyboards send */
        repeat_tick = get_tick() + TIMER_FREQ / 20;         /* then 20 a second */
    }
}

/* MSI: the controller has events. Acknowledge, then do what the timer poll does. */
static void usb_interrupt(void) {
    w32(op, OP_USBSTS, 1u << 3);                            /* EINT, write 1 to clear */
    w32(rt, IR0_IMAN, r32(rt, IR0_IMAN) | 1);               /* IP, write 1 to clear (IE stays) */
    usb_tick();
}

/* ---- Controller ------------------------------------------------------------ */

/* The firmware may be using the controller (for its own USB keyboard
 * support); ask it to let go. */
static void take_from_bios(uint32_t hccparams1) {
    uint32_t off = (hccparams1 >> 16) << 2;
    for (int guard = 0; off && off + 8 <= mmio_size && guard < 64; guard++) {
        volatile uint32_t *cap = (volatile uint32_t *)(mmio + off);
        uint32_t v = cap[0];
        if ((v & 0xFF) == 1) {                              /* USB legacy support */
            if (v & (1u << 16)) {
                cap[0] = v | (1u << 24);                    /* OS owned */
                for (int i = 0; i < 100 && (cap[0] & (1u << 16)); i++) delay_ms(10);
                kprintf("xHCI: firmware %s the controller\n",
                        (cap[0] & (1u << 16)) ? "did not release" : "released");
            }
            cap[1] = (cap[1] & ~0x1F) | 0xE0000000u;           /* SMIs off, clear their status */
            return;
        }
        uint32_t next = (v >> 8) & 0xFF;
        if (!next) break;
        off += next << 2;
    }
}

static int controller_start(uint64_t base) {
    mmio = (volatile uint8_t *)mmio_map(base, 0x1000);         /* the capability registers first */
    uint32_t caplen = mmio[CAP_LENGTH];
    uint32_t hcs1 = r32(mmio, CAP_HCSPARAMS1), hcs2 = r32(mmio, CAP_HCSPARAMS2);
    uint32_t hcc1 = r32(mmio, CAP_HCCPARAMS1);
    uint32_t dboff = r32(mmio, CAP_DBOFF) & ~3u, rtsoff = r32(mmio, CAP_RTSOFF) & ~0x1Fu;
    max_slots = (int)(hcs1 & 0xFF);
    max_ports = (int)(hcs1 >> 24);
    if (hcc1 & (1u << 2)) ctx_size = 64;
    if (max_slots > MAX_DEVICES) max_slots = MAX_DEVICES;

    /* Then the whole register block: operational, runtime, doorbells and the
     * extended capabilities (at most 256 KiB in). */
    uint64_t need = caplen + OP_PORTSC + 0x10 * (uint64_t)max_ports;
    if (dboff + 4 * 256 > need) need = dboff + 4 * 256;
    if (rtsoff + 0x40 > need) need = rtsoff + 0x40;
    uint64_t xecp_end = ((uint64_t)(hcc1 >> 16) << 2) + 0x1000;
    if (xecp_end > need) need = xecp_end;
    if (need < 0x10000) need = 0x10000;
    mmio = (volatile uint8_t *)mmio_map(base, need);
    mmio_size = need;
    op = mmio + caplen;
    rt = mmio + rtsoff;
    doorbells = (volatile uint32_t *)(mmio + dboff);

    take_from_bios(hcc1);

    /* Stop, then reset. */
    w32(op, OP_USBCMD, r32(op, OP_USBCMD) & ~CMD_RUN);
    for (int i = 0; i < 100 && !(r32(op, OP_USBSTS) & STS_HALTED); i++) delay_ms(1);
    w32(op, OP_USBCMD, CMD_RESET);
    for (int i = 0; i < 100 && (r32(op, OP_USBCMD) & CMD_RESET); i++) delay_ms(10);
    for (int i = 0; i < 100 && (r32(op, OP_USBSTS) & STS_NOT_READY); i++) delay_ms(10);
    if (r32(op, OP_USBCMD) & CMD_RESET) { kprintf("xHCI: reset did not finish\n"); return -1; }

    /* Device context table, with scratchpad pages if the controller wants them. */
    dcbaa = dma_alloc(8 * 256, 64);
    if (!dcbaa) return -1;
    uint32_t scratch = ((hcs2 >> 21) & 0x1F) << 5 | (hcs2 >> 27);
    if (scratch) {
        uint32_t page = (r32(op, OP_PAGESIZE) & 0xFFFF) << 12;
        if (!page) page = 4096;
        uint64_t *list = dma_alloc(8 * (uint64_t)scratch, 64);
        if (!list) return -1;
        for (uint32_t i = 0; i < scratch; i++) {
            void *p = dma_alloc(page, page);
            if (!p) return -1;
            list[i] = virt_to_phys(p);
        }
        dcbaa[0] = virt_to_phys(list);
    }
    w64(op, OP_DCBAAP, virt_to_phys(dcbaa));
    w32(op, OP_CONFIG, (uint32_t)max_slots);

    if (ring_init(&cmd_ring) != 0) return -1;
    w64(op, OP_CRCR, virt_to_phys(cmd_ring.trbs) | 1);

    /* One event ring segment. */
    event_ring = dma_alloc(RING_TRBS * sizeof(trb_t), 4096);
    uint64_t *erst = dma_alloc(16, 64);
    if (!event_ring || !erst) return -1;
    erst[0] = virt_to_phys(event_ring);
    erst[1] = RING_TRBS;
    w32(rt, IR0_ERSTSZ, 1);
    w64(rt, IR0_ERDP, virt_to_phys(event_ring));
    w64(rt, IR0_ERSTBA, virt_to_phys(erst));

    w32(op, OP_USBCMD, CMD_RUN);
    for (int i = 0; i < 100 && (r32(op, OP_USBSTS) & STS_HALTED); i++) delay_ms(1);
    if (r32(op, OP_USBSTS) & STS_HALTED) { kprintf("xHCI: controller did not start\n"); return -1; }

    /* Power the ports (most are powered already) and give devices time to connect. */
    for (int p = 1; p <= max_ports; p++) {
        uint32_t off = OP_PORTSC + 0x10 * (uint32_t)(p - 1);
        uint32_t v = r32(op, off);
        if (!(v & PORT_POWER)) w32(op, off, (v & PORT_KEEP) | PORT_POWER);
    }
    delay_ms(100);
    return 0;
}

static void describe(void) {
    char extra[48] = "";
    if (keyboard_count || mouse_count)
        k_snprintf(extra, sizeof(extra), ": %d keyboard%s, %d %s", keyboard_count,
                   keyboard_count == 1 ? "" : "s", mouse_count, mouse_count == 1 ? "mouse" : "mice");
    k_snprintf(description, sizeof(description), "%s xHCI, %d ports, %d device%s%s",
               pci_vendor_name(ctrl_vendor), max_ports, device_count, device_count == 1 ? "" : "s", extra);
}

int usb_init(void) {
    pci_device_t list[64];
    int n = pci_scan(list, 64);
    for (int i = 0; i < n; i++) {
        pci_device_t *p = &list[i];
        if (p->class_code != 0x0C || p->subclass != 0x03 || p->prog_if != 0x30) continue;
        uint32_t cmd = pci_config_read_dword(p->bus, p->slot, p->func, 0x04);
        pci_config_write_dword(p->bus, p->slot, p->func, 0x04, cmd | 0x2 | 0x4);   /* memory, bus master */
        uint32_t bar0 = pci_config_read_dword(p->bus, p->slot, p->func, 0x10);
        uint64_t base = bar0 & ~0xFu;
        if (((bar0 >> 1) & 3) == 2) base |= (uint64_t)pci_config_read_dword(p->bus, p->slot, p->func, 0x14) << 32;
        if (!base) continue;
        ctrl_vendor = p->vendor;
        ctrl_device = p->device;
        busy = 1;
        if (controller_start(base) != 0) {
            busy = 0;
            k_snprintf(description, sizeof(description), "%s xHCI did not start", pci_vendor_name(p->vendor));
            return -1;
        }
        found = 1;
        scan_ports();
        busy = 0;
        timer_add_poll_hook(usb_tick);                      /* (a backstop when interrupts work) */
        if (msi_enable(p->bus, p->slot, p->func, usb_interrupt, "USB (xHCI)", 0) == 0) {
            w32(rt, IR0_IMOD, 1000);                        /* at most one interrupt per 250 us */
            w32(rt, IR0_IMAN, 3);                           /* enable, clear pending */
            w32(op, OP_USBCMD, r32(op, OP_USBCMD) | (1u << 2));   /* INTE */
        }
        describe();
        return mouse_count;
    }
    k_snprintf(description, sizeof(description), "no USB 3 (xHCI) controller");
    return -1;
}

const char *usb_description(void) { return description; }

/* A device was plugged in or out: set up the new ones (from the shell's
 * idle loop, not the timer interrupt, because this waits for answers). */
void usb_service(void) {
    if (!found || !rescan_wanted) return;
    rescan_wanted = 0;
    busy = 1;
    /* Forget devices whose root port is now empty (and what was behind them). */
    for (int i = 0; i < device_count; i++) {
        if (devices[i].hub_slot) continue;
        uint32_t v = r32(op, OP_PORTSC + 0x10 * (uint32_t)(devices[i].port - 1));
        w32(op, OP_PORTSC + 0x10 * (uint32_t)(devices[i].port - 1), (v & PORT_KEEP) | (v & PORT_CHANGES));
        if (!(v & PORT_CONNECT)) {
            remove_device(i);
            i = -1;                                         /* (the array moved) */
        }
    }
    for (int p = 1; p <= max_ports; p++) {                  /* clear connect changes */
        uint32_t off = OP_PORTSC + 0x10 * (uint32_t)(p - 1);
        uint32_t v = r32(op, off);
        if (v & PORT_CHANGES) w32(op, off, (v & PORT_KEEP) | (v & PORT_CHANGES));
    }
    scan_ports();
    int hubs[MAX_DEVICES], nh = 0;                          /* hubs whose ports changed */
    for (int i = 0; i < device_count; i++)
        if (devices[i].hub_ports && (devices[i].hub_changed || !devices[i].hub_dci)) hubs[nh++] = devices[i].slot;
    for (int i = 0; i < nh; i++) hub_scan(hubs[i]);
    busy = 0;
    describe();
    if (net_dhcp_wanted) {                                  /* an adapter came: ask for an address */
        net_dhcp_wanted = 0;
        char ip[16];
        int ok = net_configure() == 0;
        net_fmt_ip(ip, net_get_config()->ip);
        kprintf("%s: %s %s\n", net_name, ok ? "DHCP gave" : "no DHCP answer, using", ip);
    }
}

int usb_net_attached(void) { return net_slot != 0 && by_slot(net_slot) != 0; }
void usb_net_boot_done(void) { net_dhcp_wanted = 0; }  /* (the boot's DHCP asks for it) */

static const char *speed_name(int s) {
    switch (s) {
    case SPEED_LOW:   return "1.5 Mbit/s";
    case SPEED_FULL:  return "12 Mbit/s";
    case SPEED_HIGH:  return "480 Mbit/s";
    case SPEED_SUPER: return "5 Gbit/s";
    default:          return "?";
    }
}

void usb_print_devices(void) {
    usb_service();
    if (!found) {
        kprintf("%s\n", description[0] ? description : "USB is not set up");
        return;
    }
    kprintf("%s (%04x:%04x)\n", description, ctrl_vendor, ctrl_device);
    if (!device_count) kprintf("  nothing plugged in (plug a USB mouse in, then run lsusb again)\n");
    for (int i = 0; i < device_count; i++) {
        usb_device_t *d = &devices[i];
        int kinds = device_kinds(d);
        const char *what = d->net ? "network adapter (in use)" :
                           kinds == (1 << HID_MOUSE | 1 << HID_KEYBOARD) ? "keyboard + mouse (in use)" :
                           kinds == 1 << HID_MOUSE ? "mouse (in use)" :
                           kinds == 1 << HID_KEYBOARD ? "keyboard (in use)" :
                           kinds & 1 << HID_POINTER ? "tablet or touchscreen (in use)" :
                           d->if_class == 3 ? "HID device" :
                           d->storage ? "storage (in use)" :
                           d->if_class == 8 ? "storage" : d->hub_ports ? (d->hub_ss ? "USB 3 hub" : "hub") :
                           d->if_class == 9 || d->dev_class == 9 ? "hub" :
                           d->if_class == 0xE0 ? "wireless (Bluetooth?)" : d->if_class == 0x0E ? "camera" :
                           d->if_class == 1 ? "audio" : "device";
        char place[24];
        place_text(d, place, sizeof(place));
        kprintf("  port %-6s %04x:%04x  %-10s  %s", place, d->vendor, d->product, speed_name(d->speed), what);
        if (d->hub_ports) kprintf(" (%d ports)", d->hub_ports);
        kprintf("%s%s\n", d->note ? " - " : "", d->note ? d->note : "");
    }
}
