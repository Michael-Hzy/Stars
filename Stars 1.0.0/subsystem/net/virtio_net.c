/* Polling-mode legacy virtio-network driver (queue 0 = RX, queue 1 = TX) */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

#define VT_MAX 4
#define VQ_SIZE 16           /* descriptors we actively use */
#define VQ_RING_NUM 1024     /* maximum hardware ring size */
#define VRING_ALIGN 4096u
#define VT_HDR_LEN 10u       /* struct virtio_net_hdr (no MRG_RXBUF) */
#define FRAME_MAX 1536

/* Legacy virtio-pci I/O register offsets */
#define VT_HOST_FEATURES   0x00
#define VT_GUEST_FEATURES  0x04
#define VT_QUEUE_PFN       0x08
#define VT_QUEUE_NUM       0x0C
#define VT_QUEUE_SELECT    0x0E
#define VT_QUEUE_NOTIFY    0x10
#define VT_DEVICE_STATUS   0x12
#define VT_ISR             0x13
#define VT_CONFIG          0x14

#define VRING_DESC_F_NEXT  1u
#define VRING_DESC_F_WRITE 2u

typedef struct __attribute__((packed)) {
    unsigned int addr;       /* 64-bit guest physical address, low half */
    unsigned int addr_hi;    /* high half (always 0 for <4 GiB) */
    unsigned int len;
    unsigned short flags;
    unsigned short next;
} vring_desc_t;

typedef struct __attribute__((packed)) {
    unsigned short flags;
    unsigned short idx;
    unsigned short ring[VQ_RING_NUM];
} vring_avail_t;

typedef struct __attribute__((packed)) {
    unsigned int id;         /* used element id is 32-bit (8-byte element) */
    unsigned int len;
} vring_used_elem_t;

typedef struct __attribute__((packed)) {
    unsigned short flags;
    unsigned short idx;
    vring_used_elem_t ring[VQ_RING_NUM];
} vring_used_t;

typedef struct {
    unsigned char qarea[2][32768] __attribute__((aligned(VRING_ALIGN)));
    unsigned short io;
    volatile unsigned char *bar0;
    unsigned char rx_buf[VQ_SIZE][FRAME_MAX] __attribute__((aligned(16)));
    unsigned char tx_buf[VQ_SIZE][FRAME_MAX] __attribute__((aligned(16)));
    unsigned short avail_idx[2];
    unsigned short used_idx[2];
    unsigned int   ring_num[2];
    unsigned int   tx_free;
} vt_dev_t __attribute__((aligned(VRING_ALIGN)));

static vt_dev_t g_devs[VT_MAX] __attribute__((aligned(VRING_ALIGN)));
static unsigned int g_count = 0;
static unsigned int g_bus = 0, g_dev = 0, g_func = 0;

static inline vring_desc_t *vdesc(vt_dev_t *d, unsigned int q)
{
    return (vring_desc_t *)d->qarea[q];
}
static inline vring_avail_t *vavail(vt_dev_t *d, unsigned int q)
{
    return (vring_avail_t *)(d->qarea[q] + d->ring_num[q] * 16u);
}
static inline vring_used_t *vused(vt_dev_t *d, unsigned int q)
{
    unsigned int off = d->ring_num[q] * 16u + 4u + d->ring_num[q] * 2u;
    /* QEMU lays out the used ring on a 4096-byte boundary. */
    off = (off + VRING_ALIGN - 1u) & ~(VRING_ALIGN - 1u);
    return (vring_used_t *)(d->qarea[q] + off);
}

static inline unsigned char rd8(vt_dev_t *d, unsigned int off)
{
    if (d->io) {
        unsigned char v;
        __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"((unsigned short)(d->io + off)));
        return v;
    }
    return d->bar0[off];
}
static inline void wr8(vt_dev_t *d, unsigned int off, unsigned char v)
{
    if (d->io)
        __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"((unsigned short)(d->io + off)));
    else
        d->bar0[off] = v;
}
static inline unsigned short rd16(vt_dev_t *d, unsigned int off)
{
    if (d->io) {
        unsigned short v;
        __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"((unsigned short)(d->io + off)));
        return v;
    }
    return (unsigned short)(d->bar0[off] | ((unsigned int)d->bar0[off + 1] << 8));
}
static inline void wr16(vt_dev_t *d, unsigned int off, unsigned short v)
{
    if (d->io)
        __asm__ volatile ("outw %0, %1" : : "a"(v), "Nd"((unsigned short)(d->io + off)));
    else {
        d->bar0[off] = (unsigned char)(v & 0xFFu);
        d->bar0[off + 1] = (unsigned char)((v >> 8) & 0xFFu);
    }
}
static inline void wr32(vt_dev_t *d, unsigned int off, unsigned int v)
{
    if (d->io)
        __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"((unsigned short)(d->io + off)));
    else {
        d->bar0[off] = (unsigned char)(v & 0xFFu);
        d->bar0[off + 1] = (unsigned char)((v >> 8) & 0xFFu);
        d->bar0[off + 2] = (unsigned char)((v >> 16) & 0xFFu);
        d->bar0[off + 3] = (unsigned char)((v >> 24) & 0xFFu);
    }
}

static void notify(vt_dev_t *d, unsigned int q)
{
    /* QEMU's legacy ioeventfd watches a 32-bit write at BAR0 + 0x10. */
    if (d->io)
        __asm__ volatile ("outl %0, %1" : : "a"(q), "Nd"((unsigned short)(d->io + VT_QUEUE_NOTIFY)));
    else {
        d->bar0[VT_QUEUE_NOTIFY] = (unsigned char)(q & 0xFFu);
        d->bar0[VT_QUEUE_NOTIFY + 1] = (unsigned char)((q >> 8) & 0xFFu);
    }
}

static int setup_queue(vt_dev_t *d, unsigned int q)
{
    unsigned int i, base, num;

    wr16(d, VT_QUEUE_SELECT, (unsigned short)q);
    /* Legacy queue size is read-only (usually 1024). Lay out the full vring
     * but only post the first VQ_SIZE descriptors. */
    num = rd16(d, VT_QUEUE_NUM);
    if (num < VQ_SIZE || num > VQ_RING_NUM)
        return -1;
    d->ring_num[q] = num;
    d->avail_idx[q] = 0;
    d->used_idx[q] = 0;
    vavail(d, q)->flags = 0;
    vavail(d, q)->idx = 0;
    vused(d, q)->flags = 0;
    vused(d, q)->idx = 0;
    for (i = 0; i < VQ_SIZE; i++) {
        vdesc(d, q)[i].flags = 0;
        vdesc(d, q)[i].next = 0;
    }
    if (q == 0u) {
        for (i = 0; i < VQ_SIZE; i++) {
            vdesc(d, 0)[i].addr = (unsigned int)(unsigned int)d->rx_buf[i];
            vdesc(d, 0)[i].len = FRAME_MAX;
            vdesc(d, 0)[i].flags = VRING_DESC_F_WRITE;
            vavail(d, 0)->ring[i] = (unsigned short)i;
        }
        d->avail_idx[0] = VQ_SIZE;
        vavail(d, 0)->idx = VQ_SIZE;
    } else {
        d->tx_free = VQ_SIZE;
    }
    base = (unsigned int)(unsigned int)d->qarea[q];
    wr32(d, VT_QUEUE_PFN, base >> 12);
    return 0;
}

static void vt_reclaim_tx(vt_dev_t *d)
{
    unsigned short u = vused(d, 1)->idx;
    while (d->used_idx[1] != u && d->tx_free < VQ_SIZE) {
        d->used_idx[1]++;
        d->tx_free++;
    }
}

static int vt_send(nic_t *self, const unsigned char *frame, unsigned int len)
{
    vt_dev_t *d = (vt_dev_t *)self->ctx;
    unsigned int slot, apos;

    if (len == 0 || len > FRAME_MAX)
        return -1;
    vt_reclaim_tx(d);
    if (d->tx_free == 0)
        return -1;
    slot = d->avail_idx[1] % VQ_SIZE;
    apos = d->avail_idx[1] % d->ring_num[1];
    /* Every virtio-net TX buffer starts with a 10-byte virtio_net_hdr. */
    memset(d->tx_buf[slot], 0, VT_HDR_LEN);
    memcpy(d->tx_buf[slot] + VT_HDR_LEN, frame, len);
    vdesc(d, 1)[slot].addr = (unsigned int)(unsigned int)d->tx_buf[slot];
    vdesc(d, 1)[slot].len = VT_HDR_LEN + len;
    vdesc(d, 1)[slot].flags = 0;
    vdesc(d, 1)[slot].next = 0;
    vavail(d, 1)->ring[apos] = (unsigned short)slot;
    d->avail_idx[1]++;
    vavail(d, 1)->idx = d->avail_idx[1];
    d->tx_free--;
    notify(d, 1);
    return 0;
}

static int vt_recv(nic_t *self, unsigned char *buf, unsigned int maxlen)
{
    vt_dev_t *d = (vt_dev_t *)self->ctx;
    unsigned short u = vused(d, 0)->idx;
    unsigned int upos, id, len, apos;

    if (u == d->used_idx[0])
        return 0;
    upos = d->used_idx[0] % d->ring_num[0];
    id = vused(d, 0)->ring[upos].id % VQ_SIZE;
    len = vused(d, 0)->ring[upos].len;
    if (len > VT_HDR_LEN + FRAME_MAX)
        len = VT_HDR_LEN + FRAME_MAX;
    d->used_idx[0]++;
    /* The device writes a 10-byte virtio_net_hdr ahead of the Ethernet frame. */
    if (len > VT_HDR_LEN)
        len -= VT_HDR_LEN;
    else
        len = 0;
    if (len > maxlen)
        len = maxlen;
    if (len > FRAME_MAX)
        len = FRAME_MAX;
    if (len > 0)
        memcpy(buf, d->rx_buf[id] + VT_HDR_LEN, len);

    vdesc(d, 0)[id].addr = (unsigned int)(unsigned int)d->rx_buf[id];
    vdesc(d, 0)[id].len = FRAME_MAX;
    vdesc(d, 0)[id].flags = VRING_DESC_F_WRITE;
    apos = d->avail_idx[0] % d->ring_num[0];
    vavail(d, 0)->ring[apos] = (unsigned short)id;
    d->avail_idx[0]++;
    vavail(d, 0)->idx = d->avail_idx[0];
    notify(d, 0);
    return (int)len;
}

int virtio_net_probe(nic_t *out)
{
    while (pci_find_next(&g_bus, &g_dev, &g_func, 0x1AF4u)) {
        unsigned int b = g_bus, dv = g_dev, fn = g_func;
        unsigned int ids, bar0, cmd, status, k, valid;
        vt_dev_t *d;

        g_func++;
        ids = pci_read32(b, dv, fn, 0x00);
        if ((ids >> 16) != 0x1000u)
            continue;
        if (g_count >= VT_MAX)
            return 0;
        bar0 = pci_read32(b, dv, fn, 0x10);
        d = &g_devs[g_count];
        memset(d, 0, sizeof(*d));
        if (bar0 & 1u)
            d->io = (unsigned short)(bar0 & 0xFFFCu);
        else {
            unsigned int addr = bar0 & 0xFFFFF000u;
            if (addr == 0 || addr >= 0xFFF00000u)
                continue;
            d->bar0 = (volatile unsigned char *)(unsigned int)addr;
        }
        cmd = pci_read32(b, dv, fn, 0x04);
        pci_write32(b, dv, fn, 0x04, cmd | 0x0007u);

        /* Device status is an accumulated bitmask, not a bitwise OR. */
        wr8(d, VT_DEVICE_STATUS, 0);        /* RESET */
        wr8(d, VT_DEVICE_STATUS, 1);        /* ACKNOWLEDGE */
        wr8(d, VT_DEVICE_STATUS, 3);        /* + DRIVER */
        wr32(d, VT_GUEST_FEATURES, 0);
        if (setup_queue(d, 0) != 0 || setup_queue(d, 1) != 0)
            continue;
        wr8(d, VT_DEVICE_STATUS, 11);       /* + FEATURES_OK (0x08) */
        status = rd8(d, VT_DEVICE_STATUS);
        if ((status & 8u) == 0)
            continue;
        wr8(d, VT_DEVICE_STATUS, 15);       /* + DRIVER_OK (0x04) */
        (void)rd8(d, VT_ISR);
        notify(d, 0);                       /* kick the posted RX descriptors */

        /* Legacy virtio-pci config starts at BAR0 + 0x14; virtio-net's
         * first config field is the 6-byte station MAC. */
        valid = 0;
        for (k = 0; k < 6u; k++)
            out->mac[k] = rd8(d, VT_CONFIG + k);
        for (k = 0; k < 6u; k++) {
            if (out->mac[k] != 0 && out->mac[k] != 0xFFu)
                valid = 1;
        }
        if (!valid) {
            out->mac[0] = 0x52;
            out->mac[1] = 0x54;
            out->mac[2] = 0x00;
            out->mac[3] = (unsigned char)(0x40 + g_count);
            out->mac[4] = 0x00;
            out->mac[5] = (unsigned char)(0x10 + g_count);
        }
        out->ctx = d;
        out->send = vt_send;
        out->recv = vt_recv;
        out->bus = b;
        out->dev = dv;
        out->func = fn;
        out->pci_ids = ids;
        copy_str(out->name, sizeof(out->name), "virtio-net");
        g_count++;
        return 1;
    }
    return 0;
}
