#ifndef STARS_NIC_H
#define STARS_NIC_H

/* Unified polling-mode network interface abstraction.
 * Every driver fills a nic_t record; the protocol stack only sees nic_t. */
#define NIC_MAX 8
#define NIC_FRAME_MAX 1536

typedef struct nic_s nic_t;

struct nic_s {
    char          name[16];
    unsigned char mac[6];
    unsigned int  bus;
    unsigned int  dev;
    unsigned int  func;
    unsigned int  pci_ids;       /* (vendor << 16) | device */
    unsigned int  link_up;
    unsigned int  tx_frames;
    unsigned int  rx_frames;
    void         *ctx;
    int         (*send)(nic_t *self, const unsigned char *frame,
                        unsigned int len);
    int         (*recv)(nic_t *self, unsigned char *buf,
                        unsigned int maxlen);
};

void         copy_str(char *dst, unsigned int limit, const char *src);

/* PCI configuration helpers shared by all NIC drivers */
unsigned int pci_read32(unsigned int bus, unsigned int dev,
                        unsigned int func, unsigned int reg);
void         pci_write32(unsigned int bus, unsigned int dev,
                         unsigned int func, unsigned int reg,
                         unsigned int val);
unsigned int pci_find_next(unsigned int *bus, unsigned int *dev,
                           unsigned int *func, unsigned int vendor);

/* Driver probe entry points: fill one nic_t, return 1 if a card was added. */
int e1000_probe(nic_t *out);
int rtl8139_probe(nic_t *out);
int pcnet32_probe(nic_t *out);
int virtio_net_probe(nic_t *out);
int vmxnet3_probe(nic_t *out);

/* Global NIC registry */
void   nic_init(void);
int    nic_count(void);
nic_t *nic_at(unsigned int idx);
nic_t *nic_active(void);
void   nic_select(unsigned int idx);
int    nic_send(const unsigned char *frame, unsigned int len);
int    nic_recv(unsigned char *buf, unsigned int maxlen);

#endif
