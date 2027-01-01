/* Polling-mode RealTek RTL8139 driver */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

#define RTL_MAX 4
#define RX_SIZE 8192
#define RX_MASK (RX_SIZE - 1)
/* Allocate a full 64K so that hardware interpreting the low RCR bits as a
 * 64K receive buffer never DMA-writes past our own memory. */
#define RX_ALLOC (65536 + 16)
#define TX_SLOTS 4
#define FRAME_MAX 1536

static inline unsigned char io_in8(unsigned short p)
{
    unsigned char v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void io_out8(unsigned short p, unsigned char v)
{
    __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(p));
}
static inline unsigned short io_in16(unsigned short p)
{
    unsigned short v;
    __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void io_out16(unsigned short p, unsigned short v)
{
    __asm__ volatile ("outw %0, %1" : : "a"(v), "Nd"(p));
}
static inline unsigned int io_in32(unsigned short p)
{
    unsigned int v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void io_out32(unsigned short p, unsigned int v)
{
    __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"(p));
}

typedef struct {
    unsigned short io;
    volatile unsigned char *mmio;
    unsigned char rx_buf[RX_ALLOC] __attribute__((aligned(16)));
    unsigned char tx_buf[TX_SLOTS][FRAME_MAX] __attribute__((aligned(16)));
    unsigned int  rx_pos;
    unsigned int  tx_slot;
} rtl_dev_t;

static rtl_dev_t g_devs[RTL_MAX];
static unsigned int g_count = 0;
static unsigned int g_bus = 0, g_dev = 0, g_func = 0;

static inline unsigned char r8(rtl_dev_t *d, unsigned int off)
{
    if (d->io)
        return io_in8((unsigned short)(d->io + off));
    return d->mmio[off];
}
static inline void w8(rtl_dev_t *d, unsigned int off, unsigned char v)
{
    if (d->io)
        io_out8((unsigned short)(d->io + off), v);
    else
        d->mmio[off] = v;
}
static inline unsigned short r16(rtl_dev_t *d, unsigned int off)
{
    if (d->io)
        return io_in16((unsigned short)(d->io + off));
    return (unsigned short)(d->mmio[off] |
                            ((unsigned int)d->mmio[off + 1] << 8));
}
static inline void w16(rtl_dev_t *d, unsigned int off, unsigned short v)
{
    if (d->io) {
        io_out16((unsigned short)(d->io + off), v);
    } else {
        d->mmio[off] = (unsigned char)(v & 0xFFu);
        d->mmio[off + 1] = (unsigned char)((v >> 8) & 0xFFu);
    }
}
static inline unsigned int r32(rtl_dev_t *d, unsigned int off)
{
    if (d->io)
        return io_in32((unsigned short)(d->io + off));
    return (unsigned int)d->mmio[off] |
           ((unsigned int)d->mmio[off + 1] << 8) |
           ((unsigned int)d->mmio[off + 2] << 16) |
           ((unsigned int)d->mmio[off + 3] << 24);
}
static inline void w32(rtl_dev_t *d, unsigned int off, unsigned int v)
{
    if (d->io) {
        io_out32((unsigned short)(d->io + off), v);
    } else {
        d->mmio[off] = (unsigned char)(v & 0xFFu);
        d->mmio[off + 1] = (unsigned char)((v >> 8) & 0xFFu);
        d->mmio[off + 2] = (unsigned char)((v >> 16) & 0xFFu);
        d->mmio[off + 3] = (unsigned char)((v >> 24) & 0xFFu);
    }
}

static int rtl_send(nic_t *self, const unsigned char *frame,
                    unsigned int len)
{
    rtl_dev_t *d = (rtl_dev_t *)self->ctx;
    unsigned int slot, tsd_addr, tsad_addr, spins = 0;

    if (len == 0 || len > 1792)
        return -1;
    slot = d->tx_slot % TX_SLOTS;
    tsd_addr = 0x10u + slot * 4u;
    tsad_addr = 0x20u + slot * 4u;

    /* OWN=1 means the host owns the descriptor; clearing it starts DMA. */
    while (!(r32(d, tsd_addr) & (1u << 13))) {
        if (++spins > 2000000u)
            return -1;
    }
    memcpy(d->tx_buf[slot], frame, len);
    if (len < 60) {
        memset(d->tx_buf[slot] + len, 0, 60 - len);
        len = 60;
    }
    w32(d, tsad_addr, (unsigned int)(unsigned int)d->tx_buf[slot]);
    w32(d, tsd_addr, len);      /* OWN=0 starts DMA */
    d->tx_slot++;
    return 0;
}

static int rtl_recv(nic_t *self, unsigned char *buf, unsigned int maxlen)
{
    rtl_dev_t *d = (rtl_dev_t *)self->ctx;
    unsigned int cbr, off, status, len, next;
    unsigned char hdr[4];
    int got = 0;

    cbr = r16(d, 0x3Au);        /* CBR */
    if (d->rx_pos == cbr) {
        /* Keep the hardware read pointer aligned with our position. */
        w16(d, 0x38u, (unsigned short)((d->rx_pos - 16u) & RX_MASK));
        return 0;
    }

    off = d->rx_pos & RX_MASK;
    hdr[0] = d->rx_buf[off];
    hdr[1] = d->rx_buf[(off + 1u) & RX_MASK];
    hdr[2] = d->rx_buf[(off + 2u) & RX_MASK];
    hdr[3] = d->rx_buf[(off + 3u) & RX_MASK];
    status = (unsigned int)hdr[0] | ((unsigned int)hdr[1] << 8);
    len = (unsigned int)hdr[2] | ((unsigned int)hdr[3] << 8);

    /* Guard against desynchronised ring pointers. */
    if (!(status & 0x01u) || len < 14u || len > 1792u) {
        d->rx_pos = cbr & RX_MASK;
        /* CAPR is 16 bytes behind the read pointer on RTL8139. */
        w16(d, 0x38u, (unsigned short)((d->rx_pos - 16u) & RX_MASK));
        return 0;
    }
    next = (d->rx_pos + 4u + len + 3u) & ~3u;

    if (len <= maxlen) {
        unsigned int i, src = (d->rx_pos + 4u) & RX_MASK;
        for (i = 0; i < len; i++)
            buf[i] = d->rx_buf[(src + i) & RX_MASK];
        got = (int)len;
    }
    d->rx_pos = next & RX_MASK;
    w16(d, 0x38u, (unsigned short)((d->rx_pos - 16u) & RX_MASK));
    return got;
}

int rtl8139_probe(nic_t *out)
{
    while (pci_find_next(&g_bus, &g_dev, &g_func, 0x10ECu)) {
        unsigned int b = g_bus, dv = g_dev, fn = g_func;
        unsigned int ids, bar0, cmd;
        rtl_dev_t *d;
        unsigned int i;

        g_func++;
        ids = pci_read32(b, dv, fn, 0x00);
        if ((ids >> 16) != 0x8139u)
            continue;
        if (g_count >= RTL_MAX)
            return 0;
        bar0 = pci_read32(b, dv, fn, 0x10);
        d = &g_devs[g_count];
        memset(d, 0, sizeof(*d));
        if (bar0 & 1u) {
            d->io = (unsigned short)(bar0 & 0xFFFCu);
        } else {
            unsigned int addr = bar0 & 0xFFFFF000u;
            if (addr == 0 || addr >= 0xFFF00000u)
                continue;
            d->mmio = (volatile unsigned char *)(unsigned int)addr;
        }
        cmd = pci_read32(b, dv, fn, 0x04);
        pci_write32(b, dv, fn, 0x04, cmd | 0x0007u);

        w8(d, 0x50u, 0x50u);        /* Cfg9346: unlock config registers */
        w8(d, 0x37u, 0x10u);        /* software reset */
        for (i = 0; i < 100000u; i++) {
            if (!(r8(d, 0x37u) & 0x10u))
                break;
        }
        w8(d, 0x50u, 0x00u);        /* lock config registers */
        w16(d, 0x3Cu, 0x0000u);     /* disable interrupts (polling mode) */
        w16(d, 0x3Eu, 0xFFFFu);     /* clear pending ISR bits */

        out->mac[0] = r8(d, 0x00u);
        out->mac[1] = r8(d, 0x01u);
        out->mac[2] = r8(d, 0x02u);
        out->mac[3] = r8(d, 0x03u);
        out->mac[4] = r8(d, 0x04u);
        out->mac[5] = r8(d, 0x05u);

        w32(d, 0x30u, (unsigned int)(unsigned int)d->rx_buf);
        /* Accept all physical/unicast, multicast and broadcast frames. Bit
         * 11-12 remain 0 (8K ring on QEMU); the oversized buffer keeps real
         * hardware 64K buffer encodings inside our allocation as well. */
        w32(d, 0x44u, 0x0000000Fu);
        w8(d, 0x37u, 0x0Cu);        /* RE + TE */
        d->rx_pos = r16(d, 0x3Au) & RX_MASK;
        /* CAPR = read pointer - 16: keeps the ring empty and ready. */
        w16(d, 0x38u, (unsigned short)((d->rx_pos - 16u) & RX_MASK));
        d->tx_slot = 0;

        out->ctx = d;
        out->send = rtl_send;
        out->recv = rtl_recv;
        out->bus = b;
        out->dev = dv;
        out->func = fn;
        out->pci_ids = ids;
        copy_str(out->name, sizeof(out->name), "rtl8139");
        g_count++;
        return 1;
    }
    return 0;
}
