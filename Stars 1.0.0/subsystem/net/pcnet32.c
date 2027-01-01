/* Polling-mode AMD PCnet-PCI II (Am79C970A) driver */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

#define PCNET_MAX 2
#define RX_RING 16
#define TX_RING 8
#define FRAME_MAX 1536

#define CSR0  0
#define CSR1  1
#define CSR2  2
#define CSR12 12
#define CSR13 13
#define CSR14 14
#define BCR_SWS 20

#define CSR0_INIT 0x0001u
#define CSR0_STRT 0x0002u
#define CSR0_STOP 0x0004u
#define CSR0_TDMD 0x0008u
#define CSR0_IDON 0x0100u
#define CSR0_INTR 0x7F00u

#define DESC_OWN  0x8000u
#define DESC_STP  0x0200u
#define DESC_ENP  0x0100u

typedef struct __attribute__((packed)) {
    unsigned int   addr;
    unsigned short bcnt;
    unsigned short status;
    unsigned int   misc;
    unsigned int   res;
} pcnet_desc_t;

typedef struct __attribute__((packed)) {
    unsigned short mode;        /* 0x00 */
    unsigned char  rlen;        /* 0x02, high nibble = log2(RX_RING) */
    unsigned char  tlen;        /* 0x03, high nibble = log2(TX_RING) */
    unsigned short padr[3];     /* 0x04, station address */
    unsigned short res;         /* 0x0A */
    unsigned short ladrf[4];    /* 0x0C, logical address filter */
    unsigned int   rdra;        /* 0x14, RX descriptor ring address */
    unsigned int   tdra;        /* 0x18, TX descriptor ring address */
} pcnet_initblk32_t;

typedef struct {
    unsigned short io;
    pcnet_initblk32_t initblk __attribute__((aligned(16)));
    pcnet_desc_t rx_desc[RX_RING] __attribute__((aligned(16)));
    pcnet_desc_t tx_desc[TX_RING] __attribute__((aligned(16)));
    unsigned char rx_buf[RX_RING][FRAME_MAX] __attribute__((aligned(16)));
    unsigned char tx_buf[TX_RING][FRAME_MAX] __attribute__((aligned(16)));
    unsigned int rx_next;
    unsigned int tx_next;
} pcnet_dev_t __attribute__((aligned(16)));

static pcnet_dev_t g_devs[PCNET_MAX] __attribute__((aligned(16)));
static unsigned int g_count = 0;
static unsigned int g_bus = 0, g_dev = 0, g_func = 0;

static inline unsigned short inw16(unsigned short port)
{
    unsigned short v;
    __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outw16(unsigned short port, unsigned short v)
{
    __asm__ volatile ("outw %0, %1" : : "a"(v), "Nd"(port));
}

/* On PCnet-PCI II the first 16 bytes of the I/O BAR are the APROM/EEPROM;
 * the RDP, RAP and BDP registers live at BAR0 + 0x10, 0x12 and 0x16. */
static inline unsigned short csr_read(pcnet_dev_t *d, unsigned short rap)
{
    outw16((unsigned short)(d->io + 0x12u), rap);
    return inw16((unsigned short)(d->io + 0x10u));
}

static inline void csr_write(pcnet_dev_t *d, unsigned short rap,
                             unsigned short val)
{
    outw16((unsigned short)(d->io + 0x12u), rap);
    outw16((unsigned short)(d->io + 0x10u), val);
}

static inline void bcr_write(pcnet_dev_t *d, unsigned short reg,
                             unsigned short val)
{
    outw16((unsigned short)(d->io + 0x12u), reg);
    outw16((unsigned short)(d->io + 0x16u), val);
}

static unsigned short buf_bcnt(unsigned int len)
{
    /* Low 12 bits are the two's complement of the buffer length. */
    return (unsigned short)(0xF000u | ((4096u - len) & 0x0FFFu));
}

static void rx_desc_reset(pcnet_dev_t *d, unsigned int i)
{
    d->rx_desc[i].addr = (unsigned int)(unsigned int)d->rx_buf[i];
    d->rx_desc[i].bcnt = buf_bcnt(FRAME_MAX);
    d->rx_desc[i].status = DESC_OWN;
    d->rx_desc[i].misc = 0;
    d->rx_desc[i].res = 0;
}

static int pcnet_send(nic_t *self, const unsigned char *frame,
                      unsigned int len)
{
    pcnet_dev_t *d = (pcnet_dev_t *)self->ctx;
    unsigned int i, slot = TX_RING;

    if (len == 0 || len > FRAME_MAX)
        return -1;
    for (i = 0; i < TX_RING; i++) {
        unsigned int idx = (d->tx_next + i) % TX_RING;
        if ((d->tx_desc[idx].status & DESC_OWN) == 0) {
            slot = idx;
            break;
        }
    }
    if (slot == TX_RING)
        return -1;
    memcpy(d->tx_buf[slot], frame, len);
    d->tx_desc[slot].addr = (unsigned int)(unsigned int)d->tx_buf[slot];
    d->tx_desc[slot].bcnt = buf_bcnt(len);
    d->tx_desc[slot].status = DESC_OWN | DESC_STP | DESC_ENP;
    d->tx_desc[slot].misc = 0;
    d->tx_desc[slot].res = 0;
    d->tx_next = (slot + 1) % TX_RING;
    csr_write(d, CSR0, CSR0_TDMD);
    return 0;
}

static int pcnet_recv(nic_t *self, unsigned char *buf, unsigned int maxlen)
{
    pcnet_dev_t *d = (pcnet_dev_t *)self->ctx;
    unsigned int i, slot = RX_RING, len;

    for (i = 0; i < RX_RING; i++) {
        unsigned int idx = (d->rx_next + i) % RX_RING;
        if ((d->rx_desc[idx].status & DESC_OWN) == 0 &&
            (d->rx_desc[idx].status & DESC_ENP)) {
            slot = idx;
            break;
        }
    }
    if (slot == RX_RING)
        return 0;
    len = d->rx_desc[slot].misc & 0x0FFFu;
    if (len >= 4u)
        len -= 4u;                 /* hardware appends a 4-byte FCS */
    if (len > maxlen)
        len = maxlen;
    if (len > FRAME_MAX)
        len = FRAME_MAX;
    if (len > 0)
        memcpy(buf, d->rx_buf[slot], len);
    rx_desc_reset(d, slot);
    d->rx_next = (slot + 1) % RX_RING;
    return (int)len;
}

int pcnet32_probe(nic_t *out)
{
    while (pci_find_next(&g_bus, &g_dev, &g_func, 0x1022u)) {
        unsigned int b = g_bus, dv = g_dev, fn = g_func;
        unsigned int ids, bar0, cmd, i, spin;
        unsigned short m0, m1, m2;
        pcnet_dev_t *d;

        g_func++;
        ids = pci_read32(b, dv, fn, 0x00);
        if ((ids >> 16) != 0x2000u && (ids >> 16) != 0x2621u)
            continue;
        if (((pci_read32(b, dv, fn, 0x08) >> 16) & 0xFFFFu) != 0x0200u)
            continue;
        if (g_count >= PCNET_MAX)
            return 0;
        bar0 = pci_read32(b, dv, fn, 0x10);
        if (!(bar0 & 1u))
            continue;              /* this driver uses the 16-bit I/O window */
        cmd = pci_read32(b, dv, fn, 0x04);
        pci_write32(b, dv, fn, 0x04, cmd | 0x0007u);

        d = &g_devs[g_count];
        memset(d, 0, sizeof(*d));
        d->io = (unsigned short)(bar0 & 0xFFFCu);

        /* The 6-byte station address is shadowed into CSR12, CSR13, CSR14. */
        m0 = csr_read(d, CSR12);
        m1 = csr_read(d, CSR13);
        m2 = csr_read(d, CSR14);
        out->mac[0] = (unsigned char)(m0 & 0xFFu);
        out->mac[1] = (unsigned char)(m0 >> 8);
        out->mac[2] = (unsigned char)(m1 & 0xFFu);
        out->mac[3] = (unsigned char)(m1 >> 8);
        out->mac[4] = (unsigned char)(m2 & 0xFFu);
        out->mac[5] = (unsigned char)(m2 >> 8);

        csr_write(d, CSR0, CSR0_STOP);
        /* Software style 2: 32-bit init block, 16-byte descriptors. */
        bcr_write(d, BCR_SWS, 0x0302u);

        d->initblk.mode = 0;       /* mode: accept unicast + broadcast */
        d->initblk.rlen = (unsigned char)(4u << 4);   /* log2(RX_RING) = 4 */
        d->initblk.tlen = (unsigned char)(3u << 4);   /* log2(TX_RING) = 3 */
        d->initblk.padr[0] = (unsigned short)(out->mac[0] | (out->mac[1] << 8));
        d->initblk.padr[1] = (unsigned short)(out->mac[2] | (out->mac[3] << 8));
        d->initblk.padr[2] = (unsigned short)(out->mac[4] | (out->mac[5] << 8));
        d->initblk.res = 0;
        for (i = 0; i < 4u; i++)
            d->initblk.ladrf[i] = 0;
        d->initblk.rdra = (unsigned int)(unsigned int)d->rx_desc;
        d->initblk.tdra = (unsigned int)(unsigned int)d->tx_desc;

        csr_write(d, CSR1, (unsigned short)((unsigned int)(unsigned int)&d->initblk & 0xFFFFu));
        csr_write(d, CSR2, (unsigned short)((unsigned int)(unsigned int)&d->initblk >> 16));
        csr_write(d, CSR0, CSR0_INIT);
        for (spin = 0; spin < 10000u; spin++) {
            if (csr_read(d, CSR0) & CSR0_IDON)
                break;
        }
        if (!(csr_read(d, CSR0) & CSR0_IDON))
            continue;
        csr_write(d, CSR0, CSR0_INTR);

        for (i = 0; i < RX_RING; i++)
            rx_desc_reset(d, i);
        for (i = 0; i < TX_RING; i++) {
            d->tx_desc[i].addr = (unsigned int)(unsigned int)d->tx_buf[i];
            d->tx_desc[i].bcnt = buf_bcnt(FRAME_MAX);
            d->tx_desc[i].status = 0;
            d->tx_desc[i].misc = 0;
            d->tx_desc[i].res = 0;
        }
        d->rx_next = 0;
        d->tx_next = 0;
        csr_write(d, CSR0, CSR0_STRT);

        out->ctx = d;
        out->send = pcnet_send;
        out->recv = pcnet_recv;
        out->bus = b;
        out->dev = dv;
        out->func = fn;
        out->pci_ids = ids;
        copy_str(out->name, sizeof(out->name), "pcnet32");
        g_count++;
        return 1;
    }
    return 0;
}
