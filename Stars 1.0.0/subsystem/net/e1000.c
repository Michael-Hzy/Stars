/* Polling-mode Intel 8254x / e1000 family driver (multi-card capable) */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

#define E1000_RING 32
#define E1000_MTU  2048
#define E1000_MAX  4

#define REG_CTRL    0x00000
#define REG_STATUS  0x00008
#define REG_EECD    0x00010
#define REG_EERD    0x00014
#define REG_IMC     0x000D8
#define REG_RCTL    0x00100
#define REG_TCTL    0x00400
#define REG_RDBAL   0x02800
#define REG_RDBAH   0x02804
#define REG_RDLEN   0x02808
#define REG_RDH     0x02810
#define REG_RDT     0x02818
#define REG_TDBAL   0x03800
#define REG_TDBAH   0x03804
#define REG_TDLEN   0x03808
#define REG_TDH     0x03810
#define REG_TDT     0x03818
#define REG_RAL0    0x05400
#define REG_RAH0    0x05404

typedef struct {
    volatile unsigned int *mmio;
    unsigned char rx_desc[E1000_RING * 16] __attribute__((aligned(16)));
    unsigned char tx_desc[E1000_RING * 16] __attribute__((aligned(16)));
    unsigned char rx_buf[E1000_RING][E1000_MTU] __attribute__((aligned(16)));
    unsigned char tx_buf[E1000_RING][E1000_MTU] __attribute__((aligned(16)));
    unsigned int  rx_next;
    unsigned int  tx_next;
} e1000_dev_t;

static e1000_dev_t g_devs[E1000_MAX];
static unsigned int g_dev_count = 0;
static unsigned int g_scan_bus = 0, g_scan_dev = 0, g_scan_func = 0;

static inline unsigned int rd(e1000_dev_t *d, unsigned int off)
{
    return d->mmio[off >> 2];
}

static inline void wr(e1000_dev_t *d, unsigned int off, unsigned int val)
{
    d->mmio[off >> 2] = val;
}

static int is_e1000(unsigned int vendor, unsigned int device)
{
    if (vendor != 0x8086u)
        return 0;
    switch (device) {
    case 0x100Eu: case 0x100Fu: case 0x101Du: case 0x1026u:
    case 0x105Eu: case 0x107Cu: case 0x10B5u: case 0x153Au:
    case 0x10EAu: case 0x10D3u: case 0x10F5u: case 0x150Cu:
        return 1;
    default:
        return 0;
    }
}

static void set_desc_addr(unsigned char *desc, unsigned int addr)
{
    unsigned int i;
    for (i = 0; i < 4; i++)
        desc[i] = (unsigned char)((addr >> (i * 8)) & 0xFFu);
    for (i = 4; i < 8; i++)
        desc[i] = 0;
}

static void read_eeprom_mac(e1000_dev_t *d, unsigned char mac[6])
{
    unsigned int i;
    unsigned int words[3];
    unsigned int ral = rd(d, REG_RAL0);
    unsigned int rah = rd(d, REG_RAH0);
    int ok = 1;

    /* Both QEMU and VMware preload the station address into RAL0/RAH0. */
    if ((ral | rah) != 0u) {
        mac[0] = (unsigned char)(ral & 0xFFu);
        mac[1] = (unsigned char)((ral >> 8) & 0xFFu);
        mac[2] = (unsigned char)((ral >> 16) & 0xFFu);
        mac[3] = (unsigned char)((ral >> 24) & 0xFFu);
        mac[4] = (unsigned char)(rah & 0xFFu);
        mac[5] = (unsigned char)((rah >> 8) & 0xFFu);
        return;
    }
    for (i = 0; i < 3; i++) {
        unsigned int spins = 0;
        wr(d, REG_EERD, (i << 2) | 1u);
        while (!(rd(d, REG_EERD) & 2u)) {
            if (++spins > 20000u) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            break;
        words[i] = (rd(d, REG_EERD) >> 16) & 0xFFFFu;
        wr(d, REG_EERD, 0);
    }
    if (ok) {
        mac[0] = (unsigned char)(words[0] & 0xFFu);
        mac[1] = (unsigned char)(words[0] >> 8);
        mac[2] = (unsigned char)(words[1] & 0xFFu);
        mac[3] = (unsigned char)(words[1] >> 8);
        mac[4] = (unsigned char)(words[2] & 0xFFu);
        mac[5] = (unsigned char)(words[2] >> 8);
    } else {
        mac[0] = (unsigned char)(ral & 0xFFu);
        mac[1] = (unsigned char)((ral >> 8) & 0xFFu);
        mac[2] = (unsigned char)((ral >> 16) & 0xFFu);
        mac[3] = (unsigned char)((ral >> 24) & 0xFFu);
        mac[4] = (unsigned char)(rah & 0xFFu);
        mac[5] = (unsigned char)((rah >> 8) & 0xFFu);
    }
}

static int e1000_send(nic_t *self, const unsigned char *frame,
                      unsigned int len)
{
    e1000_dev_t *d = (e1000_dev_t *)self->ctx;
    unsigned char *desc;
    unsigned int tail;

    if (!d->mmio || len == 0 || len > E1000_MTU)
        return -1;
    tail = d->tx_next % E1000_RING;
    /* If the ring is full, wait for hardware to retire an older descriptor
     * rather than overwriting a frame that has not been sent yet. */
    if ((tail + 1) % E1000_RING == (rd(d, REG_TDH) % E1000_RING)) {
        unsigned int spins = 0;
        while ((tail + 1) % E1000_RING == (rd(d, REG_TDH) % E1000_RING)) {
            if (++spins > 2000000u)
                return -1;
        }
    }
    memcpy(d->tx_buf[tail], frame, len);
    desc = d->tx_desc + tail * 16;
    desc[8] = (unsigned char)(len & 0xFFu);
    desc[9] = (unsigned char)((len >> 8) & 0xFFu);
    desc[10] = 0;
    desc[11] = 0x03u;   /* EOP | insert FCS */
    desc[12] = 0;
    __asm__ volatile ("sfence" ::: "memory");
    d->tx_next = (tail + 1);
    wr(d, REG_TDT, (tail + 1) % E1000_RING);
    self->tx_frames++;
    return 0;
}

static int e1000_recv(nic_t *self, unsigned char *buf, unsigned int maxlen)
{
    e1000_dev_t *d = (e1000_dev_t *)self->ctx;
    unsigned int idx = d->rx_next;
    unsigned int checked, len;
    unsigned char *desc;

    if (!d->mmio)
        return 0;
    for (checked = 0; checked < E1000_RING; checked++) {
        desc = d->rx_desc + idx * 16;
        if (desc[12] & 0x01u)
            break;
        idx = (idx + 1) % E1000_RING;
    }
    if (checked == E1000_RING)
        return 0;
    len = (unsigned int)desc[8] | ((unsigned int)desc[9] << 8);
    if (len > maxlen)
        len = maxlen;
    memcpy(buf, d->rx_buf[idx], len);
    desc[12] = 0;
    /* Return the consumed descriptor to the NIC; RDT is the last owned one. */
    __asm__ volatile ("sfence" ::: "memory");
    wr(d, REG_RDT, idx);
    d->rx_next = (idx + 1) % E1000_RING;
    self->rx_frames++;
    return (int)len;
}

int e1000_probe(nic_t *out)
{
    unsigned int ids;

    /* Continue from the last PCI slot examined by this driver. */
    while (g_scan_bus < 4u &&
           pci_find_next(&g_scan_bus, &g_scan_dev, &g_scan_func, 0x8086u)) {
        unsigned int b = g_scan_bus, dv = g_scan_dev, fn = g_scan_func;
        unsigned int bar0, cmd, i;
        e1000_dev_t *d;

        g_scan_func++;

        ids = pci_read32(b, dv, fn, 0x00);
        if (!is_e1000(0x8086u, ids >> 16))
            continue;
        bar0 = pci_read32(b, dv, fn, 0x10);
        if ((bar0 & 1u) != 0)
            continue;
        bar0 &= 0xFFFFF000u;
        if (bar0 == 0 || bar0 >= 0xFFF00000u)
            continue;
        if (g_dev_count >= E1000_MAX)
            return 0;

        d = &g_devs[g_dev_count];
        memset(d, 0, sizeof(*d));
        cmd = pci_read32(b, dv, fn, 0x04);
        pci_write32(b, dv, fn, 0x04, cmd | 0x0007u);
        d->mmio = (volatile unsigned int *)(unsigned int)bar0;

        wr(d, REG_IMC, 0xFFFFFFFFu);
        wr(d, REG_RCTL, 0);
        wr(d, REG_TCTL, 0);
        wr(d, REG_CTRL, rd(d, REG_CTRL) | (1u << 26));
        for (i = 0; i < 2000000u; i++) {
            if (!(rd(d, REG_CTRL) & (1u << 26)))
                break;
        }
        /* Set SLU and clear ILOS, then let the PHY settle on VMware. */
        wr(d, REG_CTRL, (rd(d, REG_CTRL) & ~((1u << 26) | (1u << 7))) |
                        (1u << 6));
        for (i = 0; i < 200000u; i++) {
            if (rd(d, REG_STATUS) & 0x02u)
                break;
        }
        /* VMware's 82545EM virtual PHY does not always finish autoneg;
         * force 1000Mbps full duplex if SLU alone leaves the link down. */
        if (!(rd(d, REG_STATUS) & 0x02u)) {
            wr(d, REG_CTRL, (rd(d, REG_CTRL) & ~(1u << 26)) |
                            (1u << 6) | (1u << 11) | (1u << 12));
            for (i = 0; i < 200000u; i++) {
                if (rd(d, REG_STATUS) & 0x02u)
                    break;
            }
        }
        out->link_up = (rd(d, REG_STATUS) & 0x02u) ? 1u : 0u;
        read_eeprom_mac(d, out->mac);

        wr(d, REG_RAL0, (unsigned int)out->mac[0] |
                        ((unsigned int)out->mac[1] << 8) |
                        ((unsigned int)out->mac[2] << 16) |
                        ((unsigned int)out->mac[3] << 24));
        wr(d, REG_RAH0, (unsigned int)out->mac[4] |
                        ((unsigned int)out->mac[5] << 8) | 0x80000000u);

        for (i = 0; i < E1000_RING; i++) {
            set_desc_addr(d->rx_desc + i * 16,
                          (unsigned int)(unsigned int)d->rx_buf[i]);
            set_desc_addr(d->tx_desc + i * 16,
                          (unsigned int)(unsigned int)d->tx_buf[i]);
            d->rx_desc[i * 16 + 12] = 0;
            d->tx_desc[i * 16 + 12] = 0;
        }
        __asm__ volatile ("sfence" ::: "memory");
        wr(d, REG_RDBAL, (unsigned int)(unsigned int)d->rx_desc);
        wr(d, REG_RDBAH, 0);
        wr(d, REG_RDLEN, E1000_RING * 16);
        wr(d, REG_RDH, 0);
        wr(d, REG_RDT, 0);

        wr(d, REG_TDBAL, (unsigned int)(unsigned int)d->tx_desc);
        wr(d, REG_TDBAH, 0);
        wr(d, REG_TDLEN, E1000_RING * 16);
        wr(d, REG_TDH, 0);
        wr(d, REG_TDT, 0);

        /* EN | UPE | MPE | BAM | SECRC, 2048-byte RX buffers. */
        wr(d, REG_RCTL, (1u << 1) | (1u << 3) | (1u << 4) |
                        (1u << 15) | (1u << 26));
        wr(d, REG_TCTL, (1u << 1) | (1u << 3) |
                        (0x10u << 4) | (0x40u << 12));
        /* Datasheet receive init: hand descriptors to hardware one by one. */
        for (i = 1; i < E1000_RING; i++)
            wr(d, REG_RDT, i);

        out->ctx = d;
        out->send = e1000_send;
        out->recv = e1000_recv;
        out->bus = b;
        out->dev = dv;
        out->func = fn;
        out->pci_ids = ids;
        copy_str(out->name, sizeof(out->name), "e1000");
        g_dev_count++;
        return 1;
    }
    return 0;
}
