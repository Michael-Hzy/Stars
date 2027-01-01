/* Stars network subsystem: multi-NIC probe, DHCP, ARP, DNS, ICMP ping,
 * TCP/HTTP client, automatic timezone discovery and the shell 'net' command.
 * All comments are plain ASCII. */
#include "subsystem/net/net.h"
#include "subsystem/net/nic.h"
#include "subsystem/rtc/rtc.h"
#include "subsystem/keyboard.h"
#include "subsystem/string.h"
#include "subsystem/output.h"

#define FRAME_MAX 1536
#define HTTP_MAX  8192
#define TICK_HZ   64u

static unsigned char g_frame[FRAME_MAX];
static unsigned char g_reply[FRAME_MAX];
static unsigned char g_http[HTTP_MAX + 1];
static unsigned int  g_http_len = 0;

static unsigned char g_ip[4], g_mask[4], g_gw[4], g_dns[4];
static unsigned char g_mac[6], g_gw_mac[6];
static unsigned int  g_xid = 0x5A7E1234u;
static unsigned int  g_local_port = 24711u;
static unsigned int  g_seq = 0x12345678u;
static unsigned int  g_their_seq = 0;
static unsigned int  g_dhcp_opts = 282u; /* eth14 + ip20 + udp8 + bootp236 + magic4 */
static int           g_nic_ready = 0;
static unsigned char g_saved_reg_a, g_saved_reg_b;

#define DNS_CACHE_MAX 8
static char          g_dns_name[DNS_CACHE_MAX][48];
static unsigned char g_dns_addr[DNS_CACHE_MAX][4];
static unsigned int  g_dns_used = 0;

static inline unsigned char cmos_read(unsigned char reg)
{
    unsigned char val;
    __asm__ volatile ("outb %0, %1" : : "a"(reg), "Nd"((unsigned short)0x70));
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"((unsigned short)0x71));
    return val;
}

static inline void cmos_write(unsigned char reg, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(reg), "Nd"((unsigned short)0x70));
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"((unsigned short)0x71));
}

/* Clear PIE before changing the rate, then re-enable it: the MC146818
 * rearms its periodic timer on the PIE 0->1 transition. */
static void net_ticks_fast(void)
{
    __asm__ volatile ("cli");
    while (cmos_read(0x8A) & 0x80u)
        ;
    g_saved_reg_a = cmos_read(0x8A);
    g_saved_reg_b = cmos_read(0x8B);
    cmos_write(0x8B, (unsigned char)(g_saved_reg_b & ~0x40u));
    cmos_write(0x8A, (unsigned char)((g_saved_reg_a & 0xF0u) | 0x0Au));
    cmos_write(0x8B, (unsigned char)(g_saved_reg_b | 0x40u));
    (void)cmos_read(0x0C);
    __asm__ volatile ("sti");
}

static void net_ticks_restore(void)
{
    __asm__ volatile ("cli");
    cmos_write(0x8B, (unsigned char)(g_saved_reg_b & ~0x40u));
    cmos_write(0x8A, g_saved_reg_a);
    cmos_write(0x8B, g_saved_reg_b);
    (void)cmos_read(0x0C);
    __asm__ volatile ("sti");
}

static void print_str(const char *s)
{
    ssm_call("output", OUTPUT_CMD_PRINT, (void *)s);
}

static int parse_ip(const char *s, unsigned char ip[4])
{
    unsigned int part = 0, dots = 0, i;
    if (!s || !*s)
        return -1;
    for (i = 0; *s; s++, i++) {
        if (*s >= '0' && *s <= '9') {
            part = part * 10u + (unsigned int)(*s - '0');
            if (part > 255u)
                return -1;
        } else if (*s == '.') {
            if (dots >= 3 || i == 0 || part > 255u)
                return -1;
            ip[dots++] = (unsigned char)part;
            part = 0;
            i = 0;
        } else {
            return -1;
        }
    }
    if (dots != 3 || i == 0 || part > 255u)
        return -1;
    ip[3] = (unsigned char)part;
    return 0;
}

static int parse_ip_list(const char *s, unsigned char ips[4][4],
                         unsigned int max)
{
    unsigned int n = 0;
    while (*s && n < max) {
        const char *p = s;
        char tmp[24];
        unsigned int len;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        len = (unsigned int)(p - s);
        if (len == 0 || len >= sizeof(tmp))
            return -1;
        memcpy(tmp, s, len);
        tmp[len] = '\0';
        if (parse_ip(tmp, ips[n]) != 0)
            return -1;
        n++;
        while (*p == ' ' || *p == '\t')
            p++;
        s = p;
    }
    return (int)n;
}

static void format_ip(const unsigned char ip[4], char *out)
{
    unsigned int i = 0, k;
    for (k = 0; k < 4; k++) {
        unsigned int v = ip[k];
        if (v >= 100u)
            out[i++] = (char)('0' + v / 100u);
        if (v >= 10u)
            out[i++] = (char)('0' + (v / 10u) % 10u);
        out[i++] = (char)('0' + v % 10u);
        if (k < 3)
            out[i++] = '.';
    }
    out[i] = '\0';
}

static void format_mac(const unsigned char mac[6], char *out)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned int i = 0, k;
    for (k = 0; k < 6; k++) {
        out[i++] = hex[(mac[k] >> 4) & 0xFu];
        out[i++] = hex[mac[k] & 0xFu];
        if (k < 5)
            out[i++] = ':';
    }
    out[i] = '\0';
}

static void format_uint(unsigned int v, char *out)
{
    char tmp[12];
    unsigned int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n--)
        *out++ = tmp[n];
    *out = '\0';
}

static int http_transaction(const unsigned char dst[4],
                            const unsigned char mac[6],
                            const char *host, const char *path,
                            unsigned short port, unsigned int timeout);

static int parse_uint(const char *s, unsigned int *out)
{
    unsigned int v = 0;
    if (!s || !*s)
        return -1;
    while (*s) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10u + (unsigned int)(*s - '0');
        s++;
    }
    *out = v;
    return 0;
}

static unsigned short checksum16(const unsigned char *buf, unsigned int len)
{
    unsigned int sum = 0, i = 0;
    while (i + 1 < len) {
        sum += ((unsigned int)buf[i] << 8) | buf[i + 1];
        i += 2;
    }
    if (i < len)
        sum += (unsigned int)buf[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (unsigned short)(~sum & 0xFFFFu);
}

static void put16(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)((v >> 8) & 0xFFu);
    p[1] = (unsigned char)(v & 0xFFu);
}

static unsigned int get16(const unsigned char *p)
{
    return ((unsigned int)p[0] << 8) | p[1];
}

static void put32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)((v >> 24) & 0xFFu);
    p[1] = (unsigned char)((v >> 16) & 0xFFu);
    p[2] = (unsigned char)((v >> 8) & 0xFFu);
    p[3] = (unsigned char)(v & 0xFFu);
}

static unsigned int get32(const unsigned char *p)
{
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | p[3];
}

static void set_eth(unsigned char *f, const unsigned char *dst,
                    unsigned short type)
{
    memcpy(f, dst, 6);
    memcpy(f + 6, g_mac, 6);
    put16(f + 12, type);
}

static void set_ip(unsigned char *f, unsigned int proto,
                   const unsigned char dst[4], unsigned int payload,
                   unsigned short id)
{
    put16(f + 16, 20 + payload);
    put16(f + 18, id);
    put16(f + 20, 0);
    f[22] = 64;
    f[23] = (unsigned char)proto;
    put16(f + 24, 0);
    memcpy(f + 26, g_ip, 4);
    memcpy(f + 30, dst, 4);
    f[14] = 0x45;
    f[15] = 0;
    put16(f + 24, checksum16(f + 14, 20));
}

static void set_udp(unsigned char *f, unsigned short sport,
                    unsigned short dport, unsigned int payload)
{
    put16(f + 34, sport);
    put16(f + 36, dport);
    put16(f + 38, 8 + payload);
    put16(f + 40, 0);
}

static void set_udp_checksum(unsigned char *f, unsigned int udp_len)
{
    unsigned int sum = 0, i;
    unsigned short csum;
    sum += ((unsigned int)f[26] << 8) | f[27];
    sum += ((unsigned int)f[28] << 8) | f[29];
    sum += ((unsigned int)f[30] << 8) | f[31];
    sum += ((unsigned int)f[32] << 8) | f[33];
    sum += 17u;
    sum += udp_len;
    for (i = 0; i < udp_len; i += 2) {
        unsigned int hi = (unsigned int)f[34 + i] << 8;
        unsigned int lo = (i + 1 < udp_len) ? f[34 + i + 1] : 0;
        sum += hi | lo;
    }
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    csum = (unsigned short)((~sum) & 0xFFFFu);
    if (csum == 0)
        csum = 0xFFFFu;
    put16(f + 40, csum);
}

static void set_tcp_checksum(unsigned char *f, unsigned int tcp_len,
                             const unsigned char dst[4])
{
    unsigned char pseudo[12];
    unsigned int sum = 0, i;
    memcpy(pseudo, g_ip, 4);
    memcpy(pseudo + 4, dst, 4);
    pseudo[8] = 0;
    pseudo[9] = 6;
    put16(pseudo + 10, tcp_len);
    for (i = 0; i < 12; i += 2)
        sum += ((unsigned int)pseudo[i] << 8) | pseudo[i + 1];
    for (i = 0; i < tcp_len; i += 2) {
        unsigned int hi = (unsigned int)f[34 + i] << 8;
        unsigned int lo = (i + 1 < tcp_len) ? f[34 + i + 1] : 0;
        sum += hi | lo;
    }
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    put16(f + 34 + 16, (~sum) & 0xFFFFu);
}

static void set_tcp(unsigned char *f, const unsigned char dst[4],
                    unsigned short dport, unsigned short flags,
                    const unsigned char *data, unsigned int len)
{
    unsigned int doff = 20;
    memset(f + 34, 0, 60 - 34);
    put16(f + 34, g_local_port);
    put16(f + 36, dport);
    put32(f + 38, g_seq);
    put32(f + 42, g_their_seq);
    f[46] = (unsigned char)((doff / 4) << 4);
    f[47] = (unsigned char)flags;
    put16(f + 48, 4096);
    if (len && data)
        memcpy(f + 54, data, len);
    set_ip(f, 6, dst, doff + len, g_xid & 0xFFFFu);
    set_tcp_checksum(f, doff + len, dst);
}

/* Receive one frame of the given EtherType within timeout ticks.
 * ARP requests for our own address are answered transparently. */
static int wait_ethertype(unsigned short type, unsigned int timeout)
{
    unsigned int t0 = rtc_ticks();
    unsigned int spins = 0;

    for (;;) {
        int n = nic_recv(g_reply, sizeof(g_reply));
        if (n >= 14 && get16(g_reply + 12) == type)
            return n;
        if (type != 0x0806u && n >= 42 &&
            get16(g_reply + 12) == 0x0806u &&
            get16(g_reply + 20) == 1u &&
            memcmp(g_reply + 38, g_ip, 4) == 0) {
            unsigned char *f = g_frame;
            memset(f, 0, 42);
            set_eth(f, g_reply + 22, 0x0806u);
            put16(f + 14, 1); put16(f + 16, 0x0800u);
            f[18] = 6; f[19] = 4;
            put16(f + 20, 2);
            memcpy(f + 22, g_mac, 6);
            memcpy(f + 28, g_ip, 4);
            memcpy(f + 32, g_reply + 22, 6);
            memcpy(f + 38, g_reply + 28, 4);
            nic_send(f, 42);
        }
        if (rtc_ticks() - t0 > timeout || ++spins > 4000000u)
            return 0;
        __asm__ volatile ("pause");
    }
}

static int wait_udp(unsigned short sport, unsigned short dport,
                    unsigned int timeout)
{
    unsigned int t0 = rtc_ticks();
    for (;;) {
        int n = wait_ethertype(0x0800u, 8u);
        if (n > 0 && n >= 42 && g_reply[23] == 17 &&
            get16(g_reply + 34) == sport &&
            get16(g_reply + 36) == dport)
            return n;
        if (rtc_ticks() - t0 > timeout)
            return 0;
    }
}

static int dhcp_option(const unsigned char *opts, unsigned int len,
                       unsigned char code, unsigned char *out,
                       unsigned int maxlen)
{
    unsigned int i = 0;
    while (i + 2 <= len) {
        unsigned char c = opts[i];
        unsigned int n = opts[i + 1];
        if (c == 0xFFu)
            break;
        if (c == 0)
            i += 2;
        else {
            if (i + 2 + n > len)
                break;
            if (c == code) {
                unsigned int k;
                if (n > maxlen)
                    n = maxlen;
                for (k = 0; k < n; k++)
                    out[k] = opts[i + 2 + k];
                return (int)n;
            }
            i += 2 + n;
        }
    }
    return -1;
}

static void build_dhcp(unsigned char *f, unsigned char msgtype)
{
    static const unsigned char bcast[6] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    unsigned int len;

    /* Clear the whole BOOTP header and option area: g_frame is reused for
     * ARP/HTTP frames, and stale bytes here confuse some DHCP servers. */
    memset(f, 0, g_dhcp_opts + 64);
    set_eth(f, bcast, 0x0800u);
    memset(f + 26, 0, 4);
    memset(f + 30, 0xFF, 4);
    set_udp(f, 68, 67, 0);
    f[42] = 1; f[43] = 1; f[44] = 6;
    put32(f + 46, g_xid);
    put16(f + 50, 0);         /* secs at BOOTP+8 */
    put16(f + 52, 0x8000u);   /* flags at BOOTP+10: broadcast reply */
    memcpy(f + 70, g_mac, 6);
    put32(f + g_dhcp_opts - 4, 0x63825363u);

    len = g_dhcp_opts;
    f[len++] = 53; f[len++] = 1; f[len++] = msgtype;
    if (msgtype == 1) {
        f[len++] = 55; f[len++] = 3;
        f[len++] = 1; f[len++] = 3; f[len++] = 6;
    } else if (msgtype == 3) {
        f[len++] = 50; f[len++] = 4;
        memcpy(f + len, g_ip, 4); len += 4;
        f[len++] = 54; f[len++] = 4;
        memcpy(f + len, g_gw, 4); len += 4;
    }
    f[len++] = 255;
    set_udp(f, 68, 67, len - 42);
    set_ip(f, 17, f + 30, 8 + (len - 42), g_xid & 0xFFFFu);
    set_udp_checksum(f, 8 + (len - 42));
    nic_send(f, 14 + 20 + 8 + (len - 42));
}

/* Wait for a DHCP reply with our transaction ID and the expected message
 * type. Unrelated UDP traffic must never starve the retransmit loop. */
static int wait_dhcp_reply(unsigned int xid, unsigned char msgtype,
                           unsigned int timeout)
{
    unsigned int t0 = rtc_ticks();
    unsigned char mt = 0;

    for (;;) {
        int n = wait_udp(67u, 68u, 8u);
        if (n >= (int)g_dhcp_opts &&
            get32(g_reply + 46) == xid &&
            dhcp_option(g_reply + g_dhcp_opts, (unsigned int)n - g_dhcp_opts,
                        53, &mt, 1) == 1 && mt == msgtype)
            return n;
        if (rtc_ticks() - t0 > timeout)
            return 0;
    }
}

static int net_dhcp(unsigned int timeout)
{
    unsigned char server[4], mask[4], router[4];
    unsigned int t0 = rtc_ticks(), last_send = t0;
    int n;

    memset(g_ip, 0, 4);
    memset(g_gw, 0, 4);
    memset(g_dns, 0, 4);
    memset(g_gw_mac, 0, 6);
    g_dns_used = 0;
    g_xid = 0x5A7E1234u + rtc_ticks();

    build_dhcp(g_frame, 1);          /* Discover */
    last_send = rtc_ticks();
    for (;;) {
        n = wait_dhcp_reply(g_xid, 2, 24u);
        if (n > 0)
            break;
        if (rtc_ticks() - t0 > timeout)
            return -1;
        if (rtc_ticks() - last_send >= 24u) {
            build_dhcp(g_frame, 1);
            last_send = rtc_ticks();
        }
    }

    memcpy(g_ip, g_reply + 58, 4);
    if (dhcp_option(g_reply + g_dhcp_opts, (unsigned int)n - g_dhcp_opts,
                    1, mask, 4) == 4)
        memcpy(g_mask, mask, 4);
    else
        memcpy(g_mask, "\xFF\xFF\xFF\x00", 4);
    if (dhcp_option(g_reply + g_dhcp_opts, (unsigned int)n - g_dhcp_opts,
                    3, router, 4) < 4)
        return -1;
    if (dhcp_option(g_reply + g_dhcp_opts, (unsigned int)n - g_dhcp_opts,
                    6, g_dns, 4) < 4)
        memcpy(g_dns, router, 4);
    if (dhcp_option(g_reply + g_dhcp_opts, (unsigned int)n - g_dhcp_opts,
                    54, server, 4) < 0)
        memcpy(server, g_reply + 62, 4);   /* BOOTP siaddr fallback */
    if ((server[0] | server[1] | server[2] | server[3]) == 0)
        memcpy(server, router, 4);
    memcpy(g_gw, router, 4);

    memcpy(g_gw, server, 4);         /* use DHCP server id as request target */
    build_dhcp(g_frame, 3);          /* Request */
    last_send = rtc_ticks();
    for (;;) {
        n = wait_dhcp_reply(g_xid, 5, 24u);
        if (n > 0)
            break;
        if (rtc_ticks() - t0 > timeout)
            return -1;
        if (rtc_ticks() - last_send >= 24u) {
            build_dhcp(g_frame, 3);
            last_send = rtc_ticks();
        }
    }
    /* Restore the router offered in the Discover/Offer phase. */
    memcpy(g_gw, router, 4);
    return 0;
}

/* ARP resolution with a cached gateway MAC when resolving the router. */
static int arp_resolve(const unsigned char ip[4], unsigned char mac[6],
                       unsigned int timeout)
{
    static const unsigned char bcast[6] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    unsigned int t0 = rtc_ticks();
    unsigned char *f = g_frame;

    if (memcmp(ip, g_gw, 4) == 0 && g_gw_mac[0] != 0) {
        memcpy(mac, g_gw_mac, 6);
        return 0;
    }
    memset(f, 0, 42);
    set_eth(f, bcast, 0x0806u);
    put16(f + 14, 1); put16(f + 16, 0x0800u);
    f[18] = 6; f[19] = 4;
    put16(f + 20, 1);
    memcpy(f + 22, g_mac, 6);
    memcpy(f + 28, g_ip, 4);
    memcpy(f + 38, ip, 4);
    nic_send(f, 42);

    for (;;) {
        int n = wait_ethertype(0x0806u, 8u);
        if (n >= 42 && get16(g_reply + 20) == 2u &&
            memcmp(g_reply + 28, ip, 4) == 0) {
            memcpy(mac, g_reply + 22, 6);
            if (memcmp(ip, g_gw, 4) == 0)
                memcpy(g_gw_mac, mac, 6);
            return 0;
        }
        if (rtc_ticks() - t0 > timeout)
            return -1;
    }
}

/* Choose the next-hop MAC using the subnet mask: on-link destinations are
 * resolved directly, off-link destinations go through the gateway. */
static int route_mac(const unsigned char ip[4], unsigned char mac[6],
                     unsigned int timeout)
{
    unsigned int i;
    for (i = 0; i < 4u; i++) {
        if ((ip[i] & g_mask[i]) != (g_ip[i] & g_mask[i]))
            return arp_resolve(g_gw, mac, timeout);
    }
    if (memcmp(ip, g_ip, 4) == 0) {
        memcpy(mac, g_mac, 6);
        return 0;
    }
    return arp_resolve(ip, mac, timeout);
}

/* When a virtual DNS forwarder is silent, resolve through the same HTTP
 * transport that has already been proven reachable on the local link. */
static int dns_http_fallback(const char *name, unsigned char ip[4])
{
    static const unsigned char resolver[4] = { 208, 95, 112, 1 };
    static const char key[] = "\"query\":\"";
    char path[160], addr[24];
    unsigned int k = 0, i, kl = sizeof(key) - 1;
    const char *p = "/json/";

    for (i = 0; p[i] && k + 1 < sizeof(path); i++) path[k++] = p[i];
    for (i = 0; name[i] && k + 1 < sizeof(path); i++) path[k++] = name[i];
    p = "?fields=query,status";
    for (i = 0; p[i] && k + 1 < sizeof(path); i++) path[k++] = p[i];
    path[k] = '\0';

    if (http_transaction(resolver, g_gw_mac, "ip-api.com", path, 80u, 240u) != 0)
        return -1;
    for (k = 0; k + kl <= g_http_len; k++) {
        unsigned int start, len = 0;
        if (memcmp(g_http + k, key, kl) != 0)
            continue;
        start = k + kl;
        while (start + len < g_http_len && g_http[start + len] != '"' &&
               len + 1 < sizeof(addr)) {
            addr[len] = (char)g_http[start + len];
            len++;
        }
        addr[len] = '\0';
        if (parse_ip(addr, ip) == 0)
            return 0;
    }
    return -1;
}

static int dns_cache_get(const char *name, unsigned char ip[4])
{
    unsigned int i;
    for (i = 0; i < g_dns_used; i++) {
        if (strcasecmp(g_dns_name[i], name) == 0) {
            memcpy(ip, g_dns_addr[i], 4);
            return 0;
        }
    }
    return -1;
}

static void dns_cache_put(const char *name, const unsigned char ip[4])
{
    unsigned int i = g_dns_used < DNS_CACHE_MAX ? g_dns_used++ : 0;
    unsigned int k, n = strlen(name);
    if (n >= sizeof(g_dns_name[i]))
        n = sizeof(g_dns_name[i]) - 1;
    for (k = 0; k < n; k++)
        g_dns_name[i][k] = name[k];
    g_dns_name[i][n] = '\0';
    memcpy(g_dns_addr[i], ip, 4);
}

static int dns_query(const char *name, unsigned char ip[4],
                     unsigned int timeout)
{
    unsigned char dns_mac[6];
    unsigned char *f = g_frame;
    unsigned int len, n, i, answer, ancount, pos;
    unsigned short qid = (unsigned short)(g_xid & 0xFFFFu);

    if (dns_cache_get(name, ip) == 0)
        return 0;
    if (memcmp(g_dns, g_gw, 4) == 0)
        memcpy(dns_mac, g_gw_mac, 6);
    else if (arp_resolve(g_dns, dns_mac, timeout) != 0)
        return -1;

    memset(f, 0, 54);
    set_eth(f, dns_mac, 0x0800u);
    set_udp(f, 41000, 53, 0);
    put16(f + 42, qid);
    put16(f + 44, 0x0100u);
    put16(f + 46, 1);
    put16(f + 48, 0); put16(f + 50, 0); put16(f + 52, 0);

    len = 54;
    {
        const char *pname = name;
        for (;;) {
            const char *dot = pname;
            while (*dot && *dot != '.')
                dot++;
            if ((unsigned int)(dot - pname) > 63)
                return -1;
            f[len++] = (unsigned char)(dot - pname);
            for (i = 0; pname + i < dot; i++)
                f[len++] = (unsigned char)pname[i];
            if (*dot == '.') {
                pname = dot + 1;
                if (!*pname)
                    break;
            } else {
                break;
            }
        }
    }
    f[len++] = 0;
    put16(f + len, 1); len += 2;   /* QTYPE = A */
    put16(f + len, 1); len += 2;   /* QCLASS = IN */

    set_ip(f, 17, g_dns, 8 + (len - 42), qid);
    set_udp_checksum(f, 8 + (len - 42));
    nic_send(f, 14 + 20 + 8 + (len - 42));

    for (;;) {
        n = wait_udp(53, 41000, timeout);
        if (!n)
            break;
        if (get16(g_reply + 42) != qid || (g_reply[44] & 0x80u) == 0)
            continue;
        ancount = get16(g_reply + 48);
        pos = 54;
        while (pos < (unsigned int)n && g_reply[pos] != 0) {
            if ((g_reply[pos] & 0xC0u) == 0xC0u) { pos += 2; break; }
            pos += 1 + g_reply[pos];
        }
        if (pos < (unsigned int)n && g_reply[pos] == 0)
            pos += 1;
        pos += 4;

        for (answer = 0; answer < ancount && pos + 10 < (unsigned int)n;
             answer++) {
            unsigned int rlen, rtype;
            if ((g_reply[pos] & 0xC0u) == 0xC0u)
                pos += 2;
            else {
                while (pos < (unsigned int)n && g_reply[pos] != 0) {
                    if ((g_reply[pos] & 0xC0u) == 0xC0u) { pos += 2; break; }
                    pos += 1 + g_reply[pos];
                }
                pos++;
            }
            if (pos + 10 > (unsigned int)n)
                break;
            rtype = get16(g_reply + pos);
            rlen = get16(g_reply + pos + 8);
            pos += 10;
            if (rtype == 1u && rlen == 4u && pos + 4 <= (unsigned int)n) {
                memcpy(ip, g_reply + pos, 4);
                dns_cache_put(name, ip);
                return 0;
            }
            pos += rlen;
        }
    }
    if (dns_http_fallback(name, ip) != 0)
        return -1;
    dns_cache_put(name, ip);
    return 0;
}

static int icmp_echo(const unsigned char dst[4], unsigned char mac[6],
                     unsigned int seq, unsigned int timeout)
{
    unsigned char *f = g_frame;
    unsigned int n, off, t0, len = 24;
    unsigned short id = 0x5354u; /* "ST" */

    memset(f, 0, 14 + 20 + len);
    set_eth(f, mac, 0x0800u);
    set_ip(f, 1, dst, len, (unsigned short)(0x1000u + seq));
    f[34] = 8; f[35] = 0;        /* Echo Request */
    put16(f + 36, 0);            /* checksum placeholder */
    put16(f + 38, id);
    put16(f + 40, (unsigned short)seq);
    f[42] = 'S'; f[43] = 't'; f[44] = 'a'; f[45] = 'r';
    f[46] = 's'; f[47] = '!';
    put16(f + 36, (unsigned int)checksum16(f + 34, len));

    t0 = rtc_ticks();
    nic_send(f, 14 + 20 + len);
    for (;;) {
        n = wait_ethertype(0x0800u, 4u);
        off = 14 + ((unsigned int)(g_reply[14] & 0x0Fu) * 4u);
        if (n > 0 && (unsigned int)n >= off + 8u && g_reply[23] == 1 &&
            g_reply[off] == 0 && get16(g_reply + off + 4) == id &&
            get16(g_reply + off + 6) == (unsigned short)seq)
            return (int)(rtc_ticks() - t0);
        if (rtc_ticks() - t0 > timeout)
            return -1;
    }
}

static int net_ping(const unsigned char dst[4], unsigned int count)
{
    unsigned char mac[6];
    unsigned int seq;
    int replies = 0, ticks;
    char line[96];

    if (arp_resolve(dst, mac, 96u) != 0) {
        print_str("ERR: ARP failed for target\n");
        return -1;
    }
    for (seq = 1; seq <= count; seq++) {
        ticks = icmp_echo(dst, mac, seq, 96u);
        if (ticks >= 0) {
            unsigned int ms = (unsigned int)(ticks * 1000u / TICK_HZ);
            format_ip(dst, line);
            print_str("Reply from ");
            print_str(line);
            print_str(": seq=");
            format_uint(seq, line);
            print_str(line);
            print_str(" time=");
            format_uint(ms, line);
            print_str(line);
            print_str("ms\n");
            replies++;
        } else {
            print_str("Request timed out\n");
        }
    }
    format_uint((unsigned int)replies, line);
    print_str("Ping: ");
    print_str(line);
    print_str(" received, ");
    format_uint(count, line);
    print_str(line);
    print_str(" sent\n");
    return replies > 0 ? 0 : -1;
}

static int tcp_connect(const unsigned char dst[4], const unsigned char mac[6],
                       unsigned short port, unsigned int timeout)
{
    unsigned int t0 = rtc_ticks(), n, off;
    unsigned char *f = g_frame;

    g_local_port++;
    if (g_local_port < 1024u || g_local_port > 65000u)
        g_local_port = 24711u;
    g_their_seq = 0;
    g_seq = 0x12345678u;

    memset(f, 0, 54);
    set_eth(f, mac, 0x0800u);
    set_tcp(f, dst, port, 0x02u, 0, 0);  /* SYN */
    nic_send(f, 14 + 20 + 20);
    g_seq++;

    for (;;) {
        n = wait_ethertype(0x0800u, 8u);
        if (n > 0 && g_reply[23] == 6 &&
            get16(g_reply + 34) == port &&
            get16(g_reply + 36) == g_local_port) {
            off = 14 + (unsigned int)(g_reply[14] & 0x0Fu) * 4u;
            if (off + 20 <= (unsigned int)n &&
                (g_reply[off + 13] & 0x12u) == 0x12u) {
                g_their_seq = get32(g_reply + off + 4) + 1;
                /* ACK the SYN-ACK */
                memset(f, 0, 54);
                set_eth(f, mac, 0x0800u);
                set_tcp(f, dst, port, 0x10u, 0, 0);
                nic_send(f, 14 + 20 + 20);
                return 0;
            }
        }
        if (rtc_ticks() - t0 > timeout)
            return -1;
    }
}

static void tcp_close_send(const unsigned char dst[4],
                           const unsigned char mac[6],
                           unsigned short port)
{
    unsigned char *f = g_frame;
    memset(f, 0, 54);
    set_eth(f, mac, 0x0800u);
    set_tcp(f, dst, port, 0x11u, 0, 0); /* FIN | ACK */
    nic_send(f, 14 + 20 + 20);
    g_seq++;
}

/* Send a single HTTP GET and collect the response body into g_http.
 * Returns 0 on a complete HTTP response, -1 on timeout/connection failure. */
static int http_transaction(const unsigned char dst[4],
                            const unsigned char mac[6],
                            const char *host, const char *path,
                            unsigned short port, unsigned int timeout)
{
    char req[512], hostport[120];
    unsigned char *f = g_frame;
    unsigned int t0 = rtc_ticks(), n, off, content_len = 0;
    int have_len = 0, got_header_end = 0;
    unsigned int req_len, hp = 0, i;

    if (port != 80u) {
        for (i = 0; host[i] && hp + 1 < sizeof(hostport); i++)
            hostport[hp++] = host[i];
        hostport[hp++] = ':';
        {
            char pnum[12];
            format_uint(port, pnum);
            for (i = 0; pnum[i] && hp + 1 < sizeof(hostport); i++)
                hostport[hp++] = pnum[i];
        }
        hostport[hp] = '\0';
        host = hostport;
    }

    /* Build request safely without snprintf (freestanding). */
    {
        unsigned int k = 0, i;
        const char *p = "GET ";
        for (i = 0; p[i]; i++) req[k++] = p[i];
        for (i = 0; path[i] && k + 1 < sizeof(req); i++) req[k++] = path[i];
        p = " HTTP/1.1\r\nHost: ";
        for (i = 0; p[i] && k + 1 < sizeof(req); i++) req[k++] = p[i];
        for (i = 0; host[i] && k + 1 < sizeof(req); i++) req[k++] = host[i];
        p = "\r\nConnection: close\r\nUser-Agent: Stars/1.0\r\n\r\n";
        for (i = 0; p[i] && k + 1 < sizeof(req); i++) req[k++] = p[i];
        req[k] = '\0';
    }
    req_len = (unsigned int)strlen(req);

    if (tcp_connect(dst, mac, port, 120u) != 0)
        return -1;

    memset(f, 0, 54);
    set_eth(f, mac, 0x0800u);
    set_tcp(f, dst, port, 0x18u, (const unsigned char *)req, req_len);
    nic_send(f, 14 + 20 + 20 + req_len);
    g_seq += req_len;

    g_http_len = 0;
    memset(g_http, 0, sizeof(g_http));
    t0 = rtc_ticks();   /* give the response its own full timeout */

    while (rtc_ticks() - t0 <= timeout) {
        int fin = 0;
        n = wait_ethertype(0x0800u, 8u);
        if (n <= 0)
            continue;
        if (g_reply[23] != 6 || get16(g_reply + 34) != port ||
            get16(g_reply + 36) != g_local_port)
            continue;
        off = 14 + (unsigned int)(g_reply[14] & 0x0Fu) * 4u;
        if (off + 20 > (unsigned int)n)
            continue;
        if (get32(g_reply + off + 4) != g_their_seq)
            continue;
        if (g_reply[off + 13] & 0x01u)
            fin = 1;
        {
            unsigned int ihl = (unsigned int)(g_reply[14] & 0x0Fu) * 4u;
            unsigned int ip_total = get16(g_reply + 16);
            unsigned int seg;
            if (ip_total <= ihl + 20u)
                continue;
            seg = ip_total - ihl - 20u;
            if (seg > 0 && seg <= 1460u) {
                unsigned int src = off + 20;
                unsigned int i;
                for (i = 0; i < seg && g_http_len + 1 < HTTP_MAX; i++) {
                    unsigned char c = g_reply[src + i];
                    g_http[g_http_len++] = c;
                    g_http[g_http_len] = '\0';
                }
                g_their_seq += seg;
                /* ACK received segment */
                memset(f, 0, 54);
                set_eth(f, mac, 0x0800u);
                set_tcp(f, dst, port, 0x10u, 0, 0);
                nic_send(f, 14 + 20 + 20);
            }
        }
        if (!have_len) {
            static const char key[] = "Content-Length:";
            unsigned int kl = sizeof(key) - 1, k;
            for (k = 0; k + kl <= g_http_len; k++) {
                unsigned int v = 0, j;
                if (strncasecmp((const char *)g_http + k, key, kl) != 0)
                    continue;
                j = k + kl;
                while (j < g_http_len && g_http[j] == ' ')
                    j++;
                while (j < g_http_len && g_http[j] >= '0' && g_http[j] <= '9') {
                    v = v * 10u + (unsigned int)(g_http[j] - '0');
                    j++;
                }
                content_len = v;
                have_len = 1;
                break;
            }
        }
        if (!got_header_end) {
            static const char end[] = "\r\n\r\n";
            unsigned int el = sizeof(end) - 1, k;
            for (k = 0; k + el <= g_http_len; k++) {
                if (memcmp(g_http + k, end, el) == 0) {
                    got_header_end = 1;
                    break;
                }
            }
        }
        if (got_header_end && have_len) {
            unsigned int hdr = 0;
            while (hdr + 3 < g_http_len &&
                   !(g_http[hdr] == '\r' && g_http[hdr + 1] == '\n' &&
                     g_http[hdr + 2] == '\r' && g_http[hdr + 3] == '\n'))
                hdr++;
            if (hdr + 4 <= g_http_len &&
                g_http_len >= hdr + 4 + content_len) {
                tcp_close_send(dst, mac, port);
                return 0;
            }
        }
        if (fin) {
            tcp_close_send(dst, mac, port);
            return 0;
        }
    }
    if (g_http_len > 0) {
        tcp_close_send(dst, mac, port);
        return 0;
    }
    return -1;
}

static void html_to_text(const char *html, unsigned int len)
{
    char out[192];
    unsigned int i = 0, line_chars = 0;
    int skip = 0;
    unsigned int n = 0;

#define HTML_NEWLINE() do { \
        if (n > 0 && out[n - 1] != '\n' && n + 2 < sizeof(out)) \
            out[n++] = '\n'; \
        line_chars = 0; \
    } while (0)

    while (i < len) {
        unsigned char c = (unsigned char)html[i];
        if (c == '<') {
            unsigned int j = i + 1, k;
            while (j < len && html[j] != '>')
                j++;
            if (j >= len)
                break;
            k = j - i + 1;
            if (k >= 8 && strncasecmp(html + i, "<script", 7) == 0) skip = 1;
            else if (k >= 9 && strncasecmp(html + i, "</script", 8) == 0) skip = 0;
            else if (k >= 7 && strncasecmp(html + i, "<style", 6) == 0) skip = 1;
            else if (k >= 8 && strncasecmp(html + i, "</style", 7) == 0) skip = 0;
            else if (k >= 6 && strncasecmp(html + i, "<title", 6) == 0) {
                /* Show the page title prominently. */
                if (n + 8 < sizeof(out)) { out[n++] = '['; }
            } else if (k >= 7 && strncasecmp(html + i, "</title", 7) == 0) {
                if (n + 1 < sizeof(out)) { out[n++] = ']'; }
            } else if (k >= 3 && (strncasecmp(html + i, "<br", 3) == 0 ||
                                  strncasecmp(html + i, "<p", 2) == 0 ||
                                  strncasecmp(html + i, "<div", 4) == 0 ||
                                  strncasecmp(html + i, "<tr", 3) == 0 ||
                                  strncasecmp(html + i, "<li", 3) == 0 ||
                                  strncasecmp(html + i, "<h1", 3) == 0 ||
                                  strncasecmp(html + i, "<h2", 3) == 0 ||
                                  strncasecmp(html + i, "<h3", 3) == 0)) {
                HTML_NEWLINE();
            } else if (j > i + 1 && html[i + 1] == '/') {
                /* Closing block tags end a visual line. */
                if (strncasecmp(html + i, "</p", 3) == 0 ||
                    strncasecmp(html + i, "</div", 5) == 0 ||
                    strncasecmp(html + i, "</tr", 4) == 0 ||
                    strncasecmp(html + i, "</li", 4) == 0 ||
                    strncasecmp(html + i, "</h1", 4) == 0 ||
                    strncasecmp(html + i, "</h2", 4) == 0 ||
                    strncasecmp(html + i, "</h3", 4) == 0)
                    HTML_NEWLINE();
            }
            i = j + 1;
            continue;
        }
        if (!skip && c >= 32 && c < 127) {
            if (c == ' ' && (n == 0 || out[n - 1] == ' ' || out[n - 1] == '\n')) {
                i++;
                continue;
            }
            if (c == ' ' && line_chars >= 96) {
                out[n++] = '\n';
                line_chars = 0;
            } else if (n + 2 < sizeof(out)) {
                out[n++] = (char)c;
                if (c == '\n')
                    line_chars = 0;
                else
                    line_chars++;
            }
        }
        i++;
    }
    out[n] = '\0';
#undef HTML_NEWLINE

    /* Print with simple paging so long pages remain readable. */
    {
        unsigned int row = 0, p = 0;
        while (out[p]) {
            unsigned int q = p;
            while (out[q] && out[q] != '\n')
                q++;
            if (row >= 22) {
                print_str("-- more (any key, q to quit) --\n");
                {
                    int c;
                    do {
                        while ((c = keyboard_getchar()) < 0)
                            __asm__ volatile ("hlt");
                    } while (c == '\n' || c == '\r');
                    if (c == 'q' || c == 'Q' || c == 27)
                        return;
                }
                row = 0;
            }
            out[q] = '\0';
            print_str(out + p);
            print_str("\n");
            row++;
            p = q + 1;
        }
    }
}

/* Perform one HTTP GET and return the header length (>= 0) or -1 on error. */
static int http_fetch_once(const char *host, const char *path,
                           unsigned short port, unsigned int *status_out)
{
    unsigned char ip[4], mac[6];
    unsigned int hdr = 0, status_line = 0, status = 0;
    char line[64];
    int rc;

    if (parse_ip(host, ip) != 0) {
        if (dns_query(host, ip, 80u) != 0) {
            print_str("ERR: DNS lookup failed\n");
            return -1;
        }
    }
    if (route_mac(ip, mac, 96u) != 0) {
        print_str("ERR: ARP failed for web host\n");
        return -1;
    }
    rc = http_transaction(ip, mac, host, path, port, 360u);
    if (rc != 0) {
        print_str("ERR: HTTP request failed\n");
        return -1;
    }
    while (hdr + 3 < g_http_len &&
           !(g_http[hdr] == '\r' && g_http[hdr + 1] == '\n' &&
             g_http[hdr + 2] == '\r' && g_http[hdr + 3] == '\n'))
        hdr++;
    while (status_line < hdr && g_http[status_line] != ' ')
        status_line++;
    while (status_line < hdr && g_http[status_line] == ' ')
        status_line++;
    while (status_line < hdr && g_http[status_line] >= '0' &&
           g_http[status_line] <= '9') {
        status = status * 10u + (unsigned int)(g_http[status_line] - '0');
        status_line++;
    }
    format_uint(status, line);
    print_str("HTTP ");
    print_str(line);
    print_str(" (");
    format_uint(g_http_len, line);
    print_str(line);
    print_str(" bytes)\n");
    if (status_out)
        *status_out = status;
    return (int)hdr;
}

/* Build a full URL from a host, an optional port and a redirect Location. */
static void http_build_url(char *dst, unsigned int limit, const char *host,
                           unsigned short port, const char *loc)
{
    unsigned int n = 0;
    const char *p = "http://";

    while (*p && n + 1 < limit)
        dst[n++] = *p++;
    p = host;
    while (*p && n + 1 < limit)
        dst[n++] = *p++;
    if (port != 80u) {
        char num[12];
        format_uint(port, num);
        if (n + 1 < limit)
            dst[n++] = ':';
        p = num;
        while (*p && n + 1 < limit)
            dst[n++] = *p++;
    }
    if (loc[0] != '/' && n + 1 < limit)
        dst[n++] = '/';
    p = loc;
    while (*p && n + 1 < limit)
        dst[n++] = *p++;
    dst[n] = '\0';
}

static int net_http_url(const char *url)
{
    char cur[256], hostbuf[96], pathbuf[160], loc[160];
    unsigned int hop;
    unsigned short port = 80u;
    int hdr;

    copy_str(cur, sizeof(cur), url);
    for (hop = 0; hop < 4u; hop++) {
        const char *host = cur, *path = "/", *p;
        unsigned int i, hl, pl, status = 0;

        if (strncasecmp(host, "http://", 7) == 0)
            host += 7;
        else if (strncasecmp(host, "https://", 8) == 0) {
            print_str("ERR: HTTPS not supported\n");
            return -1;
        }
        p = host;
        while (*p && *p != '/' && *p != ':')
            p++;
        hl = (unsigned int)(p - host);
        if (hl == 0 || hl >= sizeof(hostbuf)) {
            print_str("ERR: bad URL\n");
            return -1;
        }
        for (i = 0; i < hl; i++)
            hostbuf[i] = host[i];
        hostbuf[hl] = '\0';
        port = 80u;
        if (*p == ':') {
            unsigned int pv = 0, digits = 0;
            p++;
            while (*p >= '0' && *p <= '9') {
                pv = pv * 10u + (unsigned int)(*p - '0');
                digits++;
                p++;
            }
            if (digits == 0 || pv == 0 || pv > 65535u) {
                print_str("ERR: bad port\n");
                return -1;
            }
            port = (unsigned short)pv;
        }
        if (*p == '/')
            path = p;
        pl = 0;
        while (path[pl] && pl + 1 < sizeof(pathbuf))
            pl++;
        for (i = 0; i < pl; i++)
            pathbuf[i] = path[i];
        pathbuf[pl] = '\0';

        hdr = http_fetch_once(hostbuf, pathbuf, port, &status);
        if (hdr < 0)
            return -1;

        if (status == 301u || status == 302u || status == 303u ||
            status == 307u) {
            static const char key[] = "Location:";
            unsigned int kl = sizeof(key) - 1, k;
            loc[0] = '\0';
            for (k = 0; k + kl < (unsigned int)hdr; k++) {
                unsigned int s, d;
                if (strncasecmp((const char *)g_http + k, key, kl) != 0)
                    continue;
                s = k + kl;
                while (s < (unsigned int)hdr &&
                       (g_http[s] == ' ' || g_http[s] == '\t'))
                    s++;
                d = 0;
                while (s < (unsigned int)hdr && g_http[s] != '\r' &&
                       g_http[s] != '\n' && d + 1 < sizeof(loc))
                    loc[d++] = (char)g_http[s++];
                loc[d] = '\0';
                break;
            }
            if (loc[0]) {
                print_str("Redirect: ");
                print_str(loc);
                print_str("\n");
                if (strncasecmp(loc, "https://", 8) == 0) {
                    print_str("ERR: HTTPS not supported\n");
                    return -1;
                }
                if (strncasecmp(loc, "http://", 7) == 0)
                    copy_str(cur, sizeof(cur), loc);
                else
                    http_build_url(cur, sizeof(cur), hostbuf, port, loc);
                continue;
            }
        }
        if ((unsigned int)hdr + 4 < g_http_len)
            html_to_text((const char *)g_http + hdr + 4,
                         g_http_len - (unsigned int)hdr - 4);
        return 0;
    }
    print_str("ERR: too many redirects\n");
    return -1;
}

/* Extract a quoted JSON string field from the last HTTP response. */
static int json_get_str(const char *key, char *out, unsigned int limit)
{
    char pat[48];
    unsigned int kl = strlen(key), k, n;

    if (kl + 3 >= sizeof(pat) || limit == 0)
        return -1;
    pat[0] = '"';
    for (k = 0; k < kl; k++)
        pat[1 + k] = key[k];
    pat[1 + kl] = '"';
    pat[2 + kl] = ':';
    pat[3 + kl] = '"';
    kl += 4;

    for (k = 0; k + kl <= g_http_len; k++) {
        if (memcmp(g_http + k, pat, kl) != 0)
            continue;
        n = k + kl;
        k = 0;
        while (n < g_http_len && g_http[n] != '"' && k + 1 < limit) {
            out[k++] = (char)g_http[n++];
        }
        out[k] = '\0';
        return (int)k;
    }
    out[0] = '\0';
    return -1;
}

/* Extract a numeric or boolean JSON field from the last HTTP response. */
static int json_get_value(const char *key, int *out)
{
    char pat[48];
    unsigned int kl = strlen(key), k, n;
    int neg = 0, val = 0, digits = 0;

    if (kl + 3 >= sizeof(pat))
        return -1;
    pat[0] = '"';
    for (k = 0; k < kl; k++)
        pat[1 + k] = key[k];
    pat[1 + kl] = '"';
    pat[2 + kl] = ':';
    kl += 3;

    for (k = 0; k + kl <= g_http_len; k++) {
        if (memcmp(g_http + k, pat, kl) != 0)
            continue;
        n = k + kl;
        while (n < g_http_len && (g_http[n] == ' ' || g_http[n] == '\t'))
            n++;
        if (n + 4 <= g_http_len && memcmp(g_http + n, "true", 4) == 0) {
            *out = 1;
            return 0;
        }
        if (n + 5 <= g_http_len && memcmp(g_http + n, "false", 5) == 0) {
            *out = 0;
            return 0;
        }
        if (n < g_http_len && g_http[n] == '-') {
            neg = 1;
            n++;
        }
        while (n < g_http_len && g_http[n] >= '0' && g_http[n] <= '9') {
            val = val * 10 + (int)(g_http[n] - '0');
            digits++;
            n++;
        }
        if (digits > 0) {
            *out = neg ? -val : val;
            return 0;
        }
    }
    return -1;
}

static int apply_location_response(void)
{
    rtc_location_t loc;
    char st[16];
    int offset_sec = 0, dst = 0;

    memset(&loc, 0, sizeof(loc));
    if (json_get_str("status", st, sizeof(st)) == 0 &&
        strcmp(st, "fail") == 0)
        return -1;
    if (json_get_str("timezone", loc.iana, sizeof(loc.iana)) <= 0)
        return -1;
    json_get_str("city", loc.city, sizeof(loc.city));
    json_get_str("country", loc.country, sizeof(loc.country));
    if (json_get_value("offset", &offset_sec) != 0)
        return -1;
    json_get_value("dst", &dst);
    loc.offset_min = offset_sec / 60;
    loc.dst = dst ? 1 : 0;
    ssm_call("rtc", RTC_CMD_SET_LOCATION, &loc);
    return 0;
}

/* Automatic city/timezone discovery using the network location service. */
static int net_autozone_run(void)
{
    static const unsigned char ipapi[4] = { 208, 95, 112, 1 };
    static const char query[] =
        "/json?fields=status,timezone,offset,dst,city,country";
    unsigned char ip[4], mac[6];

    /* Bounded timeouts so a missing DHCP server or offline host never stalls
     * entry into the shell; the explicit "net" command still uses full retries. */
    if (net_dhcp(160u) != 0)
        return -1;
    if (arp_resolve(g_gw, g_gw_mac, 64u) != 0)
        return -1;

    /* Primary path: direct IP through the gateway, no DNS dependency. */
    if (http_transaction(ipapi, g_gw_mac, "ip-api.com", query, 80u, 120u) == 0 &&
        apply_location_response() == 0)
        return 0;

    /* Fallback: resolve the service name through the DHCP DNS server. */
    if (dns_query("ip-api.com", ip, 64u) != 0)
        return -1;
    if (route_mac(ip, mac, 64u) != 0)
        return -1;
    if (http_transaction(ip, mac, "ip-api.com", query, 80u, 120u) != 0)
        return -1;
    return apply_location_response();
}

static int net_autozone(void)
{
    int rc;
    net_ticks_fast();
    if (!g_nic_ready) {
        nic_init();
        nic_select(0);
        if (nic_active())
            memcpy(g_mac, nic_active()->mac, 6);
        g_nic_ready = 1;
    }
    if (!nic_active()) {
        net_ticks_restore();
        return -1;
    }
    rc = net_autozone_run();
    net_ticks_restore();
    return rc;
}

static void print_link_diag(void)
{
    nic_t *a = nic_active();
    char tstr[12], rstr[12];
    if (!a)
        return;
    format_uint(a->tx_frames, tstr);
    format_uint(a->rx_frames, rstr);
    print_str("Link:    ");
    print_str(a->link_up ? "up" : "down");
    print_str("  TX: ");
    print_str(tstr);
    print_str("  RX: ");
    print_str(rstr);
    print_str("\n");
}

static void net_status(void)
{
    char ipstr[20], gwstr[20], dnsstr[20], macstr[24], idxstr[12];
    int count = nic_count(), i;

    if (!g_nic_ready)
        net_autozone();
    format_ip(g_ip, ipstr);
    format_ip(g_gw, gwstr);
    format_ip(g_dns, dnsstr);
    format_mac(g_mac, macstr);

    print_str("Network interfaces: ");
    {
        char num[12];
        format_uint((unsigned int)count, num);
        print_str(num);
        print_str("\n");
    }
    for (i = 0; i < count; i++) {
        nic_t *n = nic_at((unsigned int)i);
        char nmac[24];
        if (!n)
            continue;
        format_mac(n->mac, nmac);
        print_str("  [");
        format_uint((unsigned int)i, idxstr);
        print_str(idxstr);
        print_str("] ");
        print_str(n->name);
        print_str("  ");
        print_str(nmac);
        if (nic_active() == n)
            print_str("  (active)");
        print_str("\n");
    }
    if (count == 0) {
        print_str("  No network card detected\n");
        return;
    }
    print_str("IPv4:   ");
    print_str(ipstr);
    print_str("\nGateway: ");
    print_str(gwstr);
    print_str("\nDNS:     ");
    print_str(dnsstr);
    print_str("\nMAC:     ");
    print_str(macstr);
    print_str("\n");
    print_link_diag();
}

static void net_help(void)
{
    print_str("net              show interface and IP status\n"
              "net scan         re-probe network adapters\n"
              "net select <n>   activate adapter n\n"
              "net dhcp         run DHCP auto-configuration\n"
              "net ip <ip> <gw> [mask] [dns]  set static IPv4\n"
              "net arp <ip>     resolve an IPv4 address\n"
              "net dns <name>   resolve a domain name\n"
              "net ping <ip>    send 4 ICMP echo requests\n"
              "net http <url>   fetch and display a web page\n"
              "net zone         re-detect the local city/timezone\n"
              "net help         show this help\n");
}

static void net_shell(const char *line)
{
    const char *p = line ? line : "";
    char cmd[24], arg[128];
    unsigned int n = 0;
    unsigned char ip[4], mac[6];
    char text[32];

    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        net_status();
        return;
    }
    while (*p && *p != ' ' && *p != '\t' && n < 23)
        cmd[n++] = *p++;
    cmd[n] = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    n = 0;
    while (*p && n < 127)
        arg[n++] = *p++;
    arg[n] = '\0';

    if (strcasecmp(cmd, "help") == 0 || strcasecmp(cmd, "?") == 0) {
        net_help();
        return;
    }
    if (strcasecmp(cmd, "status") == 0) {
        net_status();
        return;
    }
    net_ticks_fast();
    if (!g_nic_ready || strcasecmp(cmd, "scan") == 0) {
        nic_init();
        nic_select(0);
        if (nic_active())
            memcpy(g_mac, nic_active()->mac, 6);
        g_nic_ready = 1;
    }
    if (!nic_active()) {
        print_str("ERR: no network adapter found\n");
        net_ticks_restore();
        return;
    }
    if (strcasecmp(cmd, "scan") == 0) {
        net_ticks_restore();
        net_status();
        return;
    }
    if (strcasecmp(cmd, "select") == 0) {
        unsigned int idx = 0;
        if (parse_uint(arg, &idx) != 0 || nic_at(idx) == 0) {
            print_str("ERR: bad adapter index\n");
        } else {
            nic_select(idx);
            memcpy(g_mac, nic_active()->mac, 6);
            print_str("Active adapter: ");
            print_str(nic_active()->name);
            print_str("\n");
        }
    } else if (strcasecmp(cmd, "dhcp") == 0) {
        if (net_dhcp(576u) != 0) {
            print_str("ERR: DHCP failed\n");
            print_link_diag();
        } else if (arp_resolve(g_gw, g_gw_mac, 96u) != 0) {
            print_str("ERR: gateway ARP failed\n");
            print_link_diag();
        } else {
            print_str("DHCP: ");
            format_ip(g_ip, text);
            print_str(text);
            print_str(" gateway ");
            format_ip(g_gw, text);
            print_str(text);
            print_str("\n");
        }
    } else if (strcasecmp(cmd, "ip") == 0) {
        unsigned char ips[4][4];
        int n = parse_ip_list(arg, ips, 4);
        if (n < 2) {
            print_str("ERR: use: net ip <ip> <gw> [mask] [dns]\n");
        } else {
            static const unsigned char defmask[4] = { 255, 255, 255, 0 };
            memcpy(g_ip, ips[0], 4);
            memcpy(g_gw, ips[1], 4);
            memcpy(g_mask, n >= 3 ? ips[2] : defmask, 4);
            memcpy(g_dns, n >= 4 ? ips[3] : ips[1], 4);
            memset(g_gw_mac, 0, 6);
            if (arp_resolve(g_gw, g_gw_mac, 96u) != 0)
                print_str("ERR: gateway ARP failed\n");
            else
                print_str("Static IP configured\n");
            print_link_diag();
        }
    } else if (strcasecmp(cmd, "arp") == 0) {
        if (parse_ip(arg, ip) != 0) {
            print_str("ERR: use: net arp <ip>\n");
        } else if (arp_resolve(ip, mac, 96u) == 0) {
            format_ip(ip, text);
            print_str(text);
            print_str(" -> ");
            format_mac(mac, text);
            print_str(text);
            print_str("\n");
        } else {
            print_str("ERR: ARP timeout\n");
        }
    } else if (strcasecmp(cmd, "dns") == 0) {
        if (!*arg) {
            print_str("ERR: use: net dns <domain>\n");
        } else if (dns_query(arg, ip, 80u) == 0) {
            print_str(arg);
            print_str(" -> ");
            format_ip(ip, text);
            print_str(text);
            print_str("\n");
        } else {
            print_str("ERR: DNS lookup failed\n");
        }
    } else if (strcasecmp(cmd, "ping") == 0) {
        if (parse_ip(arg, ip) != 0) {
            print_str("ERR: use: net ping <ip>\n");
        } else {
            net_ping(ip, 4);
        }
    } else if (strcasecmp(cmd, "http") == 0) {
        if (!*arg)
            print_str("ERR: use: net http <url>\n");
        else
            net_http_url(arg);
    } else if (strcasecmp(cmd, "zone") == 0) {
        if (net_autozone_run() == 0)
            print_str("Timezone updated\n");
        else
            print_str("ERR: timezone lookup failed\n");
    } else {
        print_str("ERR: unknown net command, try net help\n");
    }
    net_ticks_restore();
}

static int net_dispatch(int cmd, void *arg)
{
    if (cmd == NET_CMD_AUTOZONE)
        return net_autozone();
    if (cmd == NET_CMD_SHELL) {
        net_shell((const char *)arg);
        return SS_OK;
    }
    return SS_ERR_BAD_CMD;
}

const subsystem_t net_subsystem = { "net", net_dispatch };
