/* Polling-mode VMware vmxnet3 driver (multi-card capable) */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

#define VX_MAX       4
#define VX_RING      32
#define VX_DATASZ    128
#define VX_FRAME_MAX 1536

/* BAR1 command/configuration registers */
#define VX_REG_VRRS  0x00u
#define VX_REG_UVRS  0x08u
#define VX_REG_DSAL  0x10u
#define VX_REG_DSAH  0x18u
#define VX_REG_CMD   0x20u
#define VX_REG_MACL  0x28u
#define VX_REG_MACH  0x30u
#define VX_REG_ICR   0x38u
#define VX_REG_ECR   0x40u

/* BAR0 producer registers */
#define VX_REG_TXPROD  0x600u
#define VX_REG_RXPROD  0x800u
#define VX_REG_RXPROD2 0xA00u

#define VX_CMD_ACTIVATE 0xCAFE0000u
#define VX_MAGIC_REV1   3133079265u
#define VX_INIT_GEN     1u

#define VX_TXD_GEN_SHIFT 14
#define VX_TXD_EOP       (1u << 12)
#define VX_TXD_CQ        (1u << 13)
#define VX_RXD_GEN_SHIFT 31
#define VX_COMP_GEN_SHIFT 31
#define VX_RCD_EOP       (1u << 14)
#define VX_RCD_SOP       (1u << 15)
#define VX_RCD_ERR       (1u << 14)
#define VX_RCD_LEN_MASK  0x3FFFu

typedef struct __attribute__((packed)) {
    unsigned int addr;
    unsigned int addr_hi;
    unsigned int dword2;
    unsigned int dword3;
} vx_txdesc_t;          /* 16 bytes */

typedef struct __attribute__((packed)) {
    unsigned int dword0;
    unsigned int ext2;
    unsigned int ext3;
    unsigned int dword3;
} vx_txcomp_t;          /* 16 bytes */

typedef struct __attribute__((packed)) {
    unsigned int addr;
    unsigned int addr_hi;
    unsigned int dword2;
    unsigned int ext1;
} vx_rxdesc_t;          /* 16 bytes */

typedef struct __attribute__((packed)) {
    unsigned int dword0;     /* rxdIdx[11:0], eop[14], sop[15], rqID[16:25] */
    unsigned int rssHash;
    unsigned int dword2;     /* len[13:0], err[14], ts[15], tci[31:16] */
    unsigned int dword3;
    unsigned int dword4;
    unsigned int dword5;     /* gen[31], type[30:24], ... */
} vx_rxcomp_t;          /* 24 bytes */

typedef struct __attribute__((packed)) {
    unsigned int txNumDeferred;
    unsigned int txThreshold;
    unsigned long long reserved;
} vx_txctrl_t;          /* 16 bytes */

typedef struct __attribute__((packed)) {
    unsigned int txRingBasePA;
    unsigned int txRingBasePA_hi;
    unsigned int dataRingBasePA;
    unsigned int dataRingBasePA_hi;
    unsigned int compRingBasePA;
    unsigned int compRingBasePA_hi;
    unsigned int ddPA;
    unsigned int ddPA_hi;
    unsigned int reserved;
    unsigned int reserved_hi;
    unsigned int txRingSize;
    unsigned int dataRingSize;
    unsigned int compRingSize;
    unsigned int ddLen;
    unsigned char intrIdx;
    unsigned char pad1;
    unsigned short txDataRingDescSize;
    unsigned char pad2[4];
} vx_txconf_t;          /* 64 bytes */

typedef struct __attribute__((packed)) {
    unsigned char updateRxProd;
    unsigned char pad[7];
    unsigned long long reserved;
} vx_rxctrl_t;          /* 16 bytes */

typedef struct __attribute__((packed)) {
    unsigned int rxRingBasePA[2];
    unsigned int rxRingBasePA_hi[2];
    unsigned int compRingBasePA;
    unsigned int compRingBasePA_hi;
    unsigned int ddPA;
    unsigned int ddPA_hi;
    unsigned int rxDataRingBasePA;
    unsigned int rxDataRingBasePA_hi;
    unsigned int rxRingSize[2];
    unsigned int compRingSize;
    unsigned int ddLen;
    unsigned char intrIdx;
    unsigned char pad1;
    unsigned short rxDataRingDescSize;
    unsigned char pad2[4];
} vx_rxconf_t;          /* 64 bytes */

typedef struct __attribute__((packed)) {
    unsigned int version;
    unsigned int gos;
    unsigned int revSpt;
    unsigned int uptSpt;
} vx_driverinfo_t;      /* 16 bytes */

typedef struct __attribute__((packed)) {
    vx_driverinfo_t driverInfo;
    unsigned long long uptFeatures;
    unsigned long long ddPA;
    unsigned long long queueDescPA;
    unsigned int ddLen;
    unsigned int queueDescLen;
    unsigned int mtu;
    unsigned short maxNumRxSG;
    unsigned char numTxQueues;
    unsigned char numRxQueues;
    unsigned int reserved[4];
} vx_miscconf_t;        /* 72 bytes */

typedef struct __attribute__((packed)) {
    unsigned char autoMask;
    unsigned char numIntrs;
    unsigned char eventIntrIdx;
    unsigned char modLevels[25];
    unsigned int intrCtrl;
    unsigned int reserved[2];
} vx_intrconf_t;        /* 40 bytes */

typedef struct __attribute__((packed)) {
    unsigned int rxMode;
    unsigned short mfTableLen;
    unsigned short pad1;
    unsigned long long mfTablePA;
    unsigned int vfTable[256];
} vx_rxfilter_t;        /* 1040 bytes */

typedef struct __attribute__((packed)) {
    unsigned int confVer;
    unsigned int confLen;
    unsigned long long confPA;
} vx_varconf_t;         /* 16 bytes */

typedef struct __attribute__((packed)) {
    vx_miscconf_t misc;
    vx_intrconf_t intrConf;
    vx_rxfilter_t rxFilterConf;
    vx_varconf_t rssConfDesc;
    vx_varconf_t pmConfDesc;
    vx_varconf_t pluginConfDesc;
} vx_devread_t;         /* 1208 bytes */

typedef struct __attribute__((packed)) {
    unsigned int magic;
    unsigned int size;
    vx_devread_t devRead;
    unsigned int ecr;
    unsigned int reserved;
    unsigned int cu[4];
} vx_shared_t;          /* 1232 bytes */

typedef struct {
    unsigned int io0, io1;
    unsigned int bar0_is_io, bar1_is_io;
    vx_shared_t shared __attribute__((aligned(8)));
    unsigned char qdesc[512] __attribute__((aligned(128)));
    vx_txdesc_t tx_desc[VX_RING] __attribute__((aligned(8)));
    vx_txcomp_t tx_comp[VX_RING] __attribute__((aligned(8)));
    unsigned char data_ring[VX_RING * VX_DATASZ] __attribute__((aligned(8)));
    vx_rxdesc_t rx_desc[VX_RING] __attribute__((aligned(8)));
    vx_rxcomp_t rx_comp[VX_RING] __attribute__((aligned(8)));
    unsigned char tx_buf[VX_RING][VX_FRAME_MAX];
    unsigned char rx_buf[VX_RING][VX_FRAME_MAX];
    unsigned int tx_prod, tx_gen, tx_comp_idx, tx_comp_gen, tx_deferred;
    unsigned int rx_fill, rx_gen, rx_comp_idx, rx_comp_gen;
} vx_dev_t;

/* Compile-time layout checks against the hardware specification. */
typedef char vx_chk_txdesc[(sizeof(vx_txdesc_t) == 16) ? 1 : -1];
typedef char vx_chk_txcomp[(sizeof(vx_txcomp_t) == 16) ? 1 : -1];
typedef char vx_chk_rxdesc[(sizeof(vx_rxdesc_t) == 16) ? 1 : -1];
typedef char vx_chk_rxcomp[(sizeof(vx_rxcomp_t) == 24) ? 1 : -1];
typedef char vx_chk_txconf[(sizeof(vx_txconf_t) == 64) ? 1 : -1];
typedef char vx_chk_rxconf[(sizeof(vx_rxconf_t) == 64) ? 1 : -1];
typedef char vx_chk_misc[(sizeof(vx_miscconf_t) == 72) ? 1 : -1];
typedef char vx_chk_intr[(sizeof(vx_intrconf_t) == 40) ? 1 : -1];
typedef char vx_chk_rxfilter[(sizeof(vx_rxfilter_t) == 1040) ? 1 : -1];

static vx_dev_t g_devs[VX_MAX];
static unsigned int g_dev_count = 0;
static unsigned int g_scan_bus = 0, g_scan_dev = 0, g_scan_func = 0;

static inline unsigned int bar_read(vx_dev_t *d, unsigned int bar,
                                    unsigned int off)
{
    unsigned int val = 0;
    if (bar == 0u) {
        if (d->bar0_is_io)
            __asm__ volatile ("inl %1, %0" : "=a"(val)
                              : "Nd"((unsigned short)(d->io0 + off)));
        else
            val = *(volatile unsigned int *)(d->io0 + off);
    } else {
        if (d->bar1_is_io)
            __asm__ volatile ("inl %1, %0" : "=a"(val)
                              : "Nd"((unsigned short)(d->io1 + off)));
        else
            val = *(volatile unsigned int *)(d->io1 + off);
    }
    return val;
}

static inline void bar_write(vx_dev_t *d, unsigned int bar,
                             unsigned int off, unsigned int val)
{
    if (bar == 0u) {
        if (d->bar0_is_io)
            __asm__ volatile ("outl %0, %1" : : "a"(val),
                              "Nd"((unsigned short)(d->io0 + off)));
        else
            *(volatile unsigned int *)(d->io0 + off) = val;
    } else {
        if (d->bar1_is_io)
            __asm__ volatile ("outl %0, %1" : : "a"(val),
                              "Nd"((unsigned short)(d->io1 + off)));
        else
            *(volatile unsigned int *)(d->io1 + off) = val;
    }
}

static inline unsigned int pa_lo(const void *p)
{
    return (unsigned int)(unsigned int)p;
}

#define SET_PTR64(s, field, p) do { \
        (s)->field = pa_lo(p);      \
        (s)->field##_hi = 0;        \
    } while (0)

static void rx_desc_fill(vx_dev_t *d, unsigned int idx, unsigned int gen)
{
    vx_rxdesc_t *r = &d->rx_desc[idx];
    r->addr = pa_lo(d->rx_buf[idx]);
    r->addr_hi = 0;
    r->dword2 = (VX_FRAME_MAX & 0x3FFFu) | (gen << VX_RXD_GEN_SHIFT);
    r->ext1 = 0;
}

static void tx_reclaim(vx_dev_t *d)
{
    while (d->tx_deferred > 0) {
        vx_txcomp_t *c = &d->tx_comp[d->tx_comp_idx];
        if (((c->dword3 >> VX_COMP_GEN_SHIFT) & 1u) != d->tx_comp_gen)
            break;
        d->tx_deferred--;
        d->tx_comp_idx++;
        if (d->tx_comp_idx == VX_RING) {
            d->tx_comp_idx = 0;
            d->tx_comp_gen ^= 1u;
        }
    }
}

static int vx_send(nic_t *self, const unsigned char *frame, unsigned int len)
{
    vx_dev_t *d = (vx_dev_t *)self->ctx;
    vx_txdesc_t *t;
    unsigned int idx, gen;

    if (len > VX_FRAME_MAX)
        return -1;
    tx_reclaim(d);
    if (d->tx_deferred >= VX_RING - 2u)
        return -1;

    idx = d->tx_prod;
    gen = (d->tx_gen ^ 1u) << VX_TXD_GEN_SHIFT;
    t = &d->tx_desc[idx];
    memcpy(d->tx_buf[idx], frame, len);
    t->addr = pa_lo(d->tx_buf[idx]);
    t->addr_hi = 0;
    t->dword2 = (len & 0x3FFFu) | gen;
    t->dword3 = VX_TXD_EOP | VX_TXD_CQ;

    d->tx_prod++;
    d->tx_deferred++;
    if (d->tx_prod == VX_RING) {
        d->tx_prod = 0;
        d->tx_gen ^= 1u;
    }
    ((vx_txctrl_t *)d->qdesc)->txNumDeferred = 0;
    bar_write(d, 0, VX_REG_TXPROD, d->tx_prod);
    return 0;
}

static int vx_recv(nic_t *self, unsigned char *buf, unsigned int maxlen)
{
    vx_dev_t *d = (vx_dev_t *)self->ctx;
    vx_rxcomp_t *c;
    unsigned int idx, len, flags;

    c = &d->rx_comp[d->rx_comp_idx];
    if (((c->dword5 >> VX_COMP_GEN_SHIFT) & 1u) != d->rx_comp_gen)
        return 0;

    idx = c->dword0 & 0xFFFu;
    len = c->dword2 & VX_RCD_LEN_MASK;
    flags = c->dword0 & (VX_RCD_SOP | VX_RCD_EOP);
    if (idx < VX_RING && len > 0 && len <= maxlen &&
        len <= VX_FRAME_MAX && !(c->dword2 & VX_RCD_ERR) &&
        flags == (VX_RCD_SOP | VX_RCD_EOP))
        memcpy(buf, d->rx_buf[idx], len);
    else
        len = 0;

    /* Return the consumed buffer and hand the next slot to the device. */
    rx_desc_fill(d, d->rx_fill, d->rx_gen);
    d->rx_fill++;
    if (d->rx_fill == VX_RING) {
        d->rx_fill = 0;
        d->rx_gen ^= 1u;
    }
    bar_write(d, 0, VX_REG_RXPROD, d->rx_fill);
    bar_write(d, 0, VX_REG_RXPROD2, 0);

    d->rx_comp_idx++;
    if (d->rx_comp_idx == VX_RING) {
        d->rx_comp_idx = 0;
        d->rx_comp_gen ^= 1u;
    }
    return (int)len;
}

int vmxnet3_probe(nic_t *out)
{
    unsigned int b = g_scan_bus, dv = g_scan_dev, fn = g_scan_func;
    unsigned int ids, cmd, bar0, bar1;
    vx_dev_t *d;
    vx_txconf_t *txc;
    vx_rxconf_t *rxc;
    unsigned int i, ver;

    if (g_dev_count >= VX_MAX)
        return 0;
    if (!pci_find_next(&b, &dv, &fn, 0x15ADu))
        return 0;
    g_scan_bus = b;
    g_scan_dev = dv;
    g_scan_func = fn + 1u;

    ids = pci_read32(b, dv, fn, 0x00);
    if ((ids >> 16) != 0x07B0u)
        return 0;

    bar0 = pci_read32(b, dv, fn, 0x10);
    bar1 = pci_read32(b, dv, fn, 0x14);
    if (!bar0 || !bar1)
        return 0;
    if ((bar0 & 4u) || (bar1 & 4u))
        return 0; /* 64-bit BARs are not used by vmxnet3 */

    d = &g_devs[g_dev_count];
    memset(d, 0, sizeof(*d));
    d->bar0_is_io = (bar0 & 1u) ? 1u : 0u;
    d->bar1_is_io = (bar1 & 1u) ? 1u : 0u;
    d->io0 = d->bar0_is_io ? (bar0 & ~3u) : (bar0 & ~15u);
    d->io1 = d->bar1_is_io ? (bar1 & ~3u) : (bar1 & ~15u);

    /* Enable I/O, memory and bus master. */
    cmd = pci_read32(b, dv, fn, 0x04) & 0xFFFFu;
    cmd |= 0x0007u;
    pci_write32(b, dv, fn, 0x04, cmd);

    /* Negotiate hardware and UPT revision 1. */
    ver = bar_read(d, 1, VX_REG_VRRS);
    if (!(ver & 1u))
        return 0;
    bar_write(d, 1, VX_REG_VRRS, 1u);
    ver = bar_read(d, 1, VX_REG_UVRS);
    if (!(ver & 1u))
        return 0;
    bar_write(d, 1, VX_REG_UVRS, 1u);

    /* Read the permanent MAC address. */
    {
        unsigned int macl = bar_read(d, 1, VX_REG_MACL);
        unsigned int mach = bar_read(d, 1, VX_REG_MACH);
        out->mac[0] = (unsigned char)(macl & 0xFFu);
        out->mac[1] = (unsigned char)((macl >> 8) & 0xFFu);
        out->mac[2] = (unsigned char)((macl >> 16) & 0xFFu);
        out->mac[3] = (unsigned char)((macl >> 24) & 0xFFu);
        out->mac[4] = (unsigned char)(mach & 0xFFu);
        out->mac[5] = (unsigned char)((mach >> 8) & 0xFFu);
    }

    /* Build the driver shared area. */
    memset(&d->shared, 0, sizeof(d->shared));
    d->shared.magic = VX_MAGIC_REV1;
    d->shared.size = sizeof(vx_shared_t);
    d->shared.devRead.misc.driverInfo.version = 0x01000000u;
    d->shared.devRead.misc.driverInfo.gos = 1u | (1u << 2); /* 32-bit */
    d->shared.devRead.misc.driverInfo.revSpt = 1u;
    d->shared.devRead.misc.driverInfo.uptSpt = 1u;
    d->shared.devRead.misc.ddPA = ~0ULL;
    d->shared.devRead.misc.queueDescPA = pa_lo(d->qdesc);
    d->shared.devRead.misc.queueDescLen = sizeof(d->qdesc);
    d->shared.devRead.misc.mtu = 1500u;
    d->shared.devRead.misc.maxNumRxSG = 1u;
    d->shared.devRead.misc.numTxQueues = 1u;
    d->shared.devRead.misc.numRxQueues = 1u;
    d->shared.devRead.intrConf.intrCtrl = 1u; /* disable interrupts */
    d->shared.devRead.rxFilterConf.rxMode = 0x07u; /* ucast+mcast+bcast */

    /* Fill the queue descriptor table (TX first, then RX, 256 bytes each). */
    memset(d->qdesc, 0, sizeof(d->qdesc));
    txc = (vx_txconf_t *)(d->qdesc + 16);
    rxc = (vx_rxconf_t *)(d->qdesc + 256 + 16);

    SET_PTR64(txc, txRingBasePA, d->tx_desc);
    SET_PTR64(txc, dataRingBasePA, d->data_ring);
    SET_PTR64(txc, compRingBasePA, d->tx_comp);
    SET_PTR64(txc, ddPA, 0);
    txc->txRingSize = VX_RING;
    txc->dataRingSize = VX_RING;
    txc->compRingSize = VX_RING;
    txc->ddLen = 0;
    txc->txDataRingDescSize = VX_DATASZ;

    rxc->rxRingBasePA[0] = pa_lo(d->rx_desc);
    rxc->rxRingBasePA_hi[0] = 0;
    rxc->rxRingBasePA[1] = 0;
    rxc->rxRingBasePA_hi[1] = 0;
    SET_PTR64(rxc, compRingBasePA, d->rx_comp);
    SET_PTR64(rxc, ddPA, 0);
    SET_PTR64(rxc, rxDataRingBasePA, 0);
    rxc->rxRingSize[0] = VX_RING;
    rxc->rxRingSize[1] = 0;
    rxc->compRingSize = VX_RING;
    rxc->ddLen = 0;

    /* Prepare rings: leave one RX slot unfilled to mark the full/empty edge. */
    memset(d->tx_desc, 0, sizeof(d->tx_desc));
    memset(d->tx_comp, 0, sizeof(d->tx_comp));
    memset(d->rx_desc, 0, sizeof(d->rx_desc));
    memset(d->rx_comp, 0, sizeof(d->rx_comp));
    d->tx_prod = 0;
    d->tx_gen = VX_INIT_GEN;
    d->tx_comp_idx = 0;
    d->tx_comp_gen = VX_INIT_GEN;
    d->tx_deferred = 0;
    d->rx_gen = VX_INIT_GEN;
    d->rx_comp_idx = 0;
    d->rx_comp_gen = VX_INIT_GEN;
    d->rx_fill = VX_RING - 1u;

    for (i = 0; i < VX_RING - 1u; i++)
        rx_desc_fill(d, i, VX_INIT_GEN ^ 1u);
    /* Last descriptor stays owned by the driver until we refill it. */
    d->rx_desc[VX_RING - 1u].dword2 =
        (VX_FRAME_MAX & 0x3FFFu) | (VX_INIT_GEN << VX_RXD_GEN_SHIFT);

    /* Publish the shared area and activate the device. */
    bar_write(d, 1, VX_REG_DSAL, pa_lo(&d->shared));
    bar_write(d, 1, VX_REG_DSAH, 0);
    bar_write(d, 1, VX_REG_CMD, VX_CMD_ACTIVATE);
    if (bar_read(d, 1, VX_REG_CMD) != 0)
        return 0;

    bar_write(d, 0, VX_REG_RXPROD, d->rx_fill);
    bar_write(d, 0, VX_REG_RXPROD2, 0);
    bar_write(d, 0, VX_REG_TXPROD, 0);

    copy_str(out->name, sizeof(out->name), "vmxnet3");
    out->bus = b;
    out->dev = dv;
    out->func = fn;
    out->pci_ids = ids;
    out->ctx = d;
    out->send = vx_send;
    out->recv = vx_recv;
    g_dev_count++;
    return 1;
}
