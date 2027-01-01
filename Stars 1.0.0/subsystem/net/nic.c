/* PCI helper routines and the global NIC registry */
#include "subsystem/net/nic.h"
#include "subsystem/string.h"

unsigned int pci_read32(unsigned int bus, unsigned int dev,
                        unsigned int func, unsigned int reg)
{
    unsigned int addr = 0x80000000u | (bus << 16) | (dev << 11) |
                        (func << 8) | (reg & 0xFCu);
    __asm__ volatile ("outl %0, %1" : : "a"(addr), "Nd"((unsigned short)0xCF8));
    __asm__ volatile ("inl %1, %0" : "=a"(addr) : "Nd"((unsigned short)0xCFC));
    return addr;
}

void pci_write32(unsigned int bus, unsigned int dev,
                 unsigned int func, unsigned int reg, unsigned int val)
{
    unsigned int addr = 0x80000000u | (bus << 16) | (dev << 11) |
                        (func << 8) | (reg & 0xFCu);
    __asm__ volatile ("outl %0, %1" : : "a"(addr), "Nd"((unsigned short)0xCF8));
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"((unsigned short)0xCFC));
}

/* Scan forward from *bus:*dev:*func for the next PCI device of vendor.
 * Returns 1 when found and advances the cursor; 0 when the scan is done. */
unsigned int pci_find_next(unsigned int *bus, unsigned int *dev,
                           unsigned int *func, unsigned int vendor)
{
    unsigned int b = *bus, d = *dev, f = *func;

    while (b < 4u) {
        unsigned int id;
        if (f > 7u) {
            f = 0;
            d++;
        }
        if (d > 31u) {
            d = 0;
            b++;
            continue;
        }
        id = pci_read32(b, d, f, 0x00);
        if ((id & 0xFFFFu) == vendor && (id & 0xFF000000u) != 0 &&
            (id & 0xFFFF0000u) != 0xFFFF0000u) {
            *bus = b;
            *dev = d;
            *func = f;
            return 1;
        }
        f++;
    }
    *bus = b;
    *dev = d;
    *func = f;
    return 0;
}

static nic_t g_nics[NIC_MAX];
static unsigned int g_nic_count = 0;
static unsigned int g_active = 0;

void copy_str(char *dst, unsigned int limit, const char *src)
{
    unsigned int i = 0;
    while (i + 1 < limit && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

void nic_init(void)
{
    memset(g_nics, 0, sizeof(g_nics));
    g_nic_count = 0;
    g_active = 0;

#define RUN_PROBE(fn) do {                                            \
        while (g_nic_count < NIC_MAX &&                               \
               fn(&g_nics[g_nic_count]) == 1)                         \
            g_nic_count++;                                            \
    } while (0)

    RUN_PROBE(e1000_probe);
    RUN_PROBE(rtl8139_probe);
    RUN_PROBE(pcnet32_probe);
    RUN_PROBE(virtio_net_probe);
    RUN_PROBE(vmxnet3_probe);

#undef RUN_PROBE
}

int nic_count(void)
{
    return (int)g_nic_count;
}

nic_t *nic_at(unsigned int idx)
{
    if (idx >= g_nic_count)
        return 0;
    return &g_nics[idx];
}

nic_t *nic_active(void)
{
    if (g_nic_count == 0)
        return 0;
    return &g_nics[g_active];
}

void nic_select(unsigned int idx)
{
    if (idx < g_nic_count)
        g_active = idx;
}

int nic_send(const unsigned char *frame, unsigned int len)
{
    nic_t *n = nic_active();
    if (!n || !n->send)
        return -1;
    return n->send(n, frame, len);
}

int nic_recv(unsigned char *buf, unsigned int maxlen)
{
    nic_t *n = nic_active();
    if (!n || !n->recv)
        return 0;
    return n->recv(n, buf, maxlen);
}
