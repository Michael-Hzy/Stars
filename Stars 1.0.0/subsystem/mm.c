/* Stars memory manager: E820 physical page allocator, 4 MiB identity paging,
 * demand-paged kernel heap (malloc/free/realloc) and automatic disk swapping.
 *
 * Memory policy:
 *   E820 is parsed first. Only the first 64 MiB of usable RAM is handed to the
 *   kernel; all other usable RAM is left untouched (reserved in the bitmap).
 *   When kernel pool usage exceeds 80%, inactive heap pages are automatically
 *   evicted to the last 256 sectors of the boot disk (32 x 4 KiB swap slots)
 *   through a real-mode BIOS thunk so USB, IDE and floppy media behave alike.
 *
 * Virtual layout:
 *   0x00000000..0xBFFFFFFF : identity 4 MiB large pages (kernel, BSS, LFB)
 *   0xC0000000..0xCFFFFFFF : 256 MiB demand-paged heap, swappable
 *   0xD0000000..0xFFFFFFFF : identity 4 MiB large pages (high LFB / MMIO) */
#include "subsystem/mm.h"
#include "subsystem/string.h"
#include "subsystem/idt/idt.h"
#include "subsystem/output.h"

#define E820_COUNT_ADDR 0x7000u
#define E820_DATA_ADDR  0x7004u
#define MM_RESERVE_LOW  0x01000000u      /* first 16 MiB: BIOS, stack, kernel */
#define MM_TOTAL_PAGES  0x100000u        /* 4 GiB / 4 KiB */
#define MM_SWAP_BIT     0x200u           /* PTE bit 9: page resides on disk */
#define MM_BOUNCE_ADDR  0x50000u         /* old JPEG buffer, clear of BIOS stacks */
#define MM_ALIGN        16u

extern unsigned char __bss_end[];
extern int mm_bios_disk_thunk(unsigned int lba, unsigned int buf_phys,
                              unsigned int sectors, int write);
extern void mm_bios_disk_geometry(unsigned int *spt, unsigned int *heads,
                                  unsigned int *cyls);
extern unsigned int mm_bios_disk_size(void);
extern int mm_disk_watchdog_fired(void);
extern unsigned int mm_disk_last_status(void);

#define MM_CHUNK_MAGIC 0x4D4D4348u       /* "MMCH" */

typedef struct mm_chunk {
    unsigned int size;                   /* total bytes, 16-byte aligned */
    unsigned int flags;                  /* bit0 = allocated, bit1 = heap end */
    struct mm_chunk *next;               /* free list link */
    unsigned int magic;                  /* allocation sanity check */
} mm_chunk_t;

static unsigned char g_pfn_used[MM_TOTAL_PAGES / 8];
static unsigned int g_ram_pages = 0;
static unsigned int g_free_pages = 0;
static unsigned int g_paging_on = 0;
static unsigned int g_in_swap = 0;

static unsigned int g_pd[1024] __attribute__((aligned(4096)));
static unsigned char g_heap_commit[MM_HEAP_PAGES / 8];
static unsigned int g_heap_break = MM_HEAP_VBASE + MM_PAGE_SIZE;
static mm_chunk_t *g_free_list = 0;

static unsigned int g_swap_map[MM_SWAP_PAGES];
static unsigned int g_swap_used = 0;
static unsigned int g_swap_high = MM_SWAP_HIGH; /* usage percentage threshold */
static unsigned int g_pool_pages = 0;
static unsigned int g_e820_count = 0;
static unsigned int g_clock_hand = 0;
static unsigned int g_heap_alloc_pages = 0;
static unsigned int g_disk_spt = 18;
static unsigned int g_disk_heads = 2;
static unsigned int g_disk_cyls = 80;
static unsigned int g_disk_sectors = 2880;

static void mm_probe_disk(void)
{
    unsigned int spt = 0, heads = 0, cyls = 0;
    mm_bios_disk_geometry(&spt, &heads, &cyls);
    if (spt == 0 || heads == 0 || cyls == 0)
        return;
    g_disk_spt = spt;
    g_disk_heads = heads;
    g_disk_cyls = cyls;
    g_disk_sectors = mm_bios_disk_size();
}

static inline unsigned int read_phys32(unsigned int addr)
{
    unsigned int val;
    __asm__ volatile ("movl (%1), %0" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

static inline unsigned int save_if(void)
{
    unsigned int f;
    __asm__ volatile ("pushfl\n\tpopl %0" : "=r"(f));
    __asm__ volatile ("cli");
    return f & 0x200u;
}

static inline void restore_if(unsigned int enabled)
{
    if (enabled)
        __asm__ volatile ("sti");
}

static inline int pfn_get(unsigned int p)
{
    return (g_pfn_used[p >> 3] >> (p & 7)) & 1;
}

static inline void pfn_set(unsigned int p, int used)
{
    unsigned char mask = (unsigned char)(1u << (p & 7));
    if (used)
        g_pfn_used[p >> 3] |= mask;
    else
        g_pfn_used[p >> 3] &= (unsigned char)~mask;
}

static inline unsigned int commit_index(unsigned int vaddr)
{
    return (vaddr - MM_HEAP_VBASE) >> 12;
}

static inline int commit_get(unsigned int idx)
{
    return (g_heap_commit[idx >> 3] >> (idx & 7)) & 1;
}

static inline void commit_set(unsigned int idx)
{
    g_heap_commit[idx >> 3] |= (unsigned char)(1u << (idx & 7));
}

static unsigned int *heap_pte(unsigned int vaddr)
{
    unsigned int pd = vaddr >> 22;
    unsigned int pt_phys;
    if (pd < 768 || pd >= 832)
        return 0;
    pt_phys = g_pd[pd] & 0xFFFFF000u;
    if (!pt_phys)
        return 0;
    return (unsigned int *)(pt_phys + ((vaddr >> 12) & 1023) * 4);
}

static unsigned int alloc_pages_raw(unsigned int count)
{
    unsigned int pfn = 0, i, j;
    if (count == 0 || count > MM_TOTAL_PAGES)
        return 0;
    while (pfn <= MM_TOTAL_PAGES - count) {
        if (!pfn_get(pfn)) {
            for (i = 0; i < count; i++) {
                if (pfn_get(pfn + i))
                    break;
            }
            if (i == count) {
                for (j = 0; j < count; j++)
                    pfn_set(pfn + j, 1);
                g_free_pages -= count;
                return pfn << 12;
            }
            pfn += i + 1;
        } else {
            pfn++;
        }
    }
    return 0;
}

static void free_pages_raw(void *ptr, unsigned int count)
{
    unsigned int p = (unsigned int)ptr >> 12, i;
    if (!ptr || count == 0 || p >= MM_TOTAL_PAGES)
        return;
    if (p + count > MM_TOTAL_PAGES)
        count = MM_TOTAL_PAGES - p;
    for (i = 0; i < count; i++)
        pfn_set(p + i, 0);
    g_free_pages += count;
}

void mm_reserve_pages(unsigned int phys, unsigned int count)
{
    unsigned int p = phys >> 12, i;
    if (p >= MM_TOTAL_PAGES)
        return;
    if (p + count > MM_TOTAL_PAGES)
        count = MM_TOTAL_PAGES - p;
    for (i = 0; i < count; i++) {
        if (!pfn_get(p + i)) {
            pfn_set(p + i, 1);
            if (g_free_pages)
                g_free_pages--;
        }
    }
}

void mm_init(void)
{
    unsigned int count = read_phys32(E820_COUNT_ADDR);
    unsigned int i, j, base, low, end, limit = MM_POOL_PAGES * MM_PAGE_SIZE;

    mm_probe_disk();
    memset(g_pfn_used, 0xFF, sizeof(g_pfn_used));
    g_free_pages = 0;
    g_ram_pages = 0;
    g_pool_pages = 0;
    g_e820_count = count <= 32 ? count : 0;

    if (g_e820_count == 0)
        return;
    /* Parse E820 first. Count every usable page, but only grant pages below
     * the 64 MiB kernel window; everything past that stays idle. */
    for (i = 0; i < g_e820_count; i++) {
        unsigned int ent = E820_DATA_ADDR + i * 20;
        if (read_phys32(ent + 16) != 1)      /* Type 1 = usable RAM */
            continue;
        if (read_phys32(ent + 4) != 0)       /* above 4 GiB */
            continue;
        if (read_phys32(ent + 12) != 0)      /* length crosses 4 GiB */
            continue;
        base = read_phys32(ent);
        low  = read_phys32(ent + 8);
        if (low == 0)
            continue;
        end = base + low;
        j = (base + MM_PAGE_SIZE - 1) & ~(MM_PAGE_SIZE - 1);
        for (; j < end; j += MM_PAGE_SIZE) {
            unsigned int p = j >> 12;
            /* Bitmap starts fully reserved; release each usable E820 page
             * once so overlapping map entries cannot double-count it. */
            if (pfn_get(p)) {
                pfn_set(p, 0);
                g_ram_pages++;
                if (j < limit) {
                    g_free_pages++;
                    g_pool_pages++;
                } else {
                    pfn_set(p, 1);           /* keep RAM outside 64 MiB idle */
                }
            }
        }
    }
    /* Reserve the first 16 MiB unconditionally: IVT, BIOS data, stage2,
     * JPEG photo, protected-mode stack, kernel image and BSS all live here. */
    mm_reserve_pages(0, MM_RESERVE_LOW >> 12);
}

void mm_enable_paging(void)
{
    unsigned int i, pd_phys;
    if (g_paging_on)
        return;
    /* 4 MiB identity pages everywhere except the 256 MiB swappable heap. */
    for (i = 0; i < 1024; i++) {
        if (i >= 768 && i < 832)
            g_pd[i] = 0;
        else
            g_pd[i] = (i << 22) | 0x83u;   /* present | writable | 4 MiB */
    }
    pd_phys = (unsigned int)g_pd;
    __asm__ volatile ("mov %%cr4, %0\n\t"
                      "or $0x10, %0\n\t"
                      "mov %0, %%cr4"
                      : "=r"(i) : : "memory");
    (void)i;
    __asm__ volatile ("mov %0, %%cr3" : : "r"(pd_phys) : "memory");
    __asm__ volatile ("mov %%cr0, %0\n\t"
                      "or $0x80000000, %0\n\t"
                      "mov %0, %%cr0"
                      : "=r"(i) : : "memory");
    g_paging_on = 1;
}

unsigned int mm_ram_pages(void)   { return g_ram_pages; }
unsigned int mm_pool_pages(void)  { return g_pool_pages; }
unsigned int mm_pool_used(void)
{
    return g_pool_pages > g_free_pages ? g_pool_pages - g_free_pages : 0;
}
unsigned int mm_free_pages_count(void) { return g_free_pages; }
unsigned int mm_swap_used(void)   { return g_swap_used; }
unsigned int mm_heap_used(void)   { return g_heap_alloc_pages; }

void mm_map_mmio(unsigned int phys, unsigned int size)
{
    /* Identity 4 MiB large pages already cover all physical MMIO/LFB space. */
    (void)phys;
    (void)size;
}

/* ---- Shared BIOS block I/O: universal across floppy, IDE and USB-HDD ---- */

unsigned int mm_bios_disk_capacity(void)
{
    return g_disk_sectors;
}

unsigned int mm_swap_lba(void)
{
    if (g_disk_sectors <= MM_SWAP_SECTORS)
        return 0;
    return g_disk_sectors - MM_SWAP_SECTORS;
}

static void mm_disk_print_error(void)
{
    static const char hex[] = "0123456789ABCDEF";
    char code[5];
    unsigned int st;
    if (mm_disk_watchdog_fired()) {
        print("ERR: disk I/O timeout (code 0xE0)\n");
        return;
    }
    st = mm_disk_last_status() & 0xFFu;
    code[0] = '0';
    code[1] = 'x';
    code[2] = hex[(st >> 4) & 0x0Fu];
    code[3] = hex[st & 0x0Fu];
    code[4] = '\0';
    print("ERR: disk I/O failed (code ");
    print(code);
    print(")\n");
}

int mm_bios_disk(unsigned int lba, void *phys_buf, unsigned int sectors,
                 int write)
{
    unsigned int addr = (unsigned int)phys_buf;
    unsigned int i, attempt;
    if (sectors == 0)
        return 0;
    if (addr >= 0x00100000u || sectors > ((0x00100000u - addr) / 512u))
        return -1;
    for (i = 0; i < sectors; i++) {
        /* Physical BIOSes occasionally report a transient "not ready" or
         * controller busy status on the first access. Retry up to 3 times,
         * but never retry a watchdog timeout. */
        int timed_out = 0;
        for (attempt = 0; attempt < 3; attempt++) {
            if (mm_bios_disk_thunk(lba + i, addr + i * 512u, 1, write) == 0)
                break;
            if (mm_disk_watchdog_fired()) {
                timed_out = 1;
                break;
            }
        }
        if (attempt >= 3 || timed_out) {
            mm_disk_print_error();
            return -1;
        }
    }
    return 0;
}

/* ---- Automatic swap: BIOS disk I/O + clock page replacement ---- */

static int swap_transfer(unsigned int slot, unsigned int pa, int write)
{
    unsigned int lba = mm_swap_lba() + slot * MM_SWAP_SEC;
    unsigned int i, attempt;
    /* One sector per BIOS call: single-sector transfers work reliably
     * on both USB-HDD Legacy BIOSes and virtual floppy/IDE media. */
    for (i = 0; i < MM_SWAP_SEC; i++) {
        unsigned int off = i * 512;
        void *bounce = (void *)(MM_BOUNCE_ADDR + off);
        if (write)
            memcpy(bounce, (const void *)(pa + off), 512);
        int timed_out = 0;
        for (attempt = 0; attempt < 3; attempt++) {
            if (mm_bios_disk_thunk(lba + i, MM_BOUNCE_ADDR + off, 1,
                                   write) == 0)
                break;
            if (mm_disk_watchdog_fired()) {
                timed_out = 1;
                break;
            }
        }
        if (attempt >= 3 || timed_out)
            return -1;
        if (!write)
            memcpy((void *)(pa + off), bounce, 512);
    }
    return 0;
}

static int swap_out_one(void)
{
    unsigned int i, idx, vaddr, pa, slot;
    unsigned int *pte;
    if (g_in_swap || !g_paging_on || g_swap_used >= MM_SWAP_PAGES)
        return 0;
    g_in_swap = 1;
    for (i = 0; i < MM_HEAP_PAGES; i++) {
        idx = (g_clock_hand + i) % MM_HEAP_PAGES;
        if (!commit_get(idx))
            continue;
        vaddr = MM_HEAP_VBASE + idx * MM_PAGE_SIZE;
        pte = heap_pte(vaddr);
        if (!pte || !(*pte & 1u))
            continue;
        if (*pte & 0x20u) {                 /* second chance */
            *pte &= ~0x20u;
            continue;
        }
        slot = 0;
        while (slot < MM_SWAP_PAGES && g_swap_map[slot])
            slot++;
        if (slot >= MM_SWAP_PAGES)
            break;
        pa = *pte & 0xFFFFF000u;
        if (swap_transfer(slot, pa, 1) != 0)
            break;
        g_swap_map[slot] = vaddr;
        g_swap_used++;
        *pte = MM_SWAP_BIT | 0x2u | (slot << 12);
        __asm__ volatile ("invlpg (%0)" : : "r"(vaddr) : "memory");
        free_pages_raw((void *)pa, 1);
        g_clock_hand = (idx + 1) % MM_HEAP_PAGES;
        g_in_swap = 0;
        return 1;
    }
    g_in_swap = 0;
    return 0;
}

static unsigned int swap_in_slot(unsigned int slot)
{
    unsigned int pa;
    if (slot >= MM_SWAP_PAGES || !g_swap_map[slot] || g_in_swap)
        return 0;
    g_in_swap = 1;
    pa = alloc_pages_raw(1);
    if (pa && swap_transfer(slot, pa, 0) != 0) {
        free_pages_raw((void *)pa, 1);
        pa = 0;
    }
    if (pa) {
        g_swap_map[slot] = 0;
        g_swap_used--;
    }
    g_in_swap = 0;
    return pa;
}

/* Keep kernel pool usage below the configured percentage by moving inactive
 * heap pages to the 256-sector swap area at the tail of the boot disk. */
static void mm_auto_swap(void)
{
    unsigned int guard = 0;
    if (!g_paging_on || g_in_swap || g_swap_used >= MM_SWAP_PAGES ||
        g_pool_pages == 0)
        return;
    while (g_swap_used < MM_SWAP_PAGES && guard++ < MM_SWAP_PAGES &&
           mm_pool_used() * 100u > g_pool_pages * g_swap_high) {
        if (!swap_out_one())
            break;
    }
}

void *mm_alloc_pages(unsigned int count)
{
    void *p;
    mm_auto_swap();
    p = (void *)alloc_pages_raw(count);
    mm_auto_swap();
    return p;
}

void mm_free_pages(void *ptr, unsigned int count)
{
    free_pages_raw(ptr, count);
}

/* ---- Heap: boundary-tag free list over demand-paged virtual memory ---- */

static int heap_commit(unsigned int vaddr, unsigned int pages)
{
    unsigned int i;
    mm_auto_swap();
    for (i = 0; i < pages; i++) {
        unsigned int va = vaddr + i * MM_PAGE_SIZE;
        unsigned int pd = va >> 22;
        unsigned int idx = commit_index(va);
        if (idx >= MM_HEAP_PAGES || commit_get(idx))
            continue;
        if (!g_pd[pd]) {
            unsigned int pt = alloc_pages_raw(1);
            if (!pt)
                return -1;
            memset((void *)pt, 0, MM_PAGE_SIZE);
            g_pd[pd] = pt | 0x07u;
        }
        commit_set(idx);
        g_heap_alloc_pages++;
    }
    return 0;
}

/* Keep the free list sorted by address so free() can coalesce both neighbors. */
static void free_insert_sorted(mm_chunk_t *c)
{
    mm_chunk_t **pp = &g_free_list;
    mm_chunk_t *prev = 0, *cur;
    while (*pp && (unsigned int)*pp < (unsigned int)c)
        pp = &(*pp)->next;
    c->next = *pp;
    *pp = c;
    cur = g_free_list;
    while (cur && cur != c) {
        prev = cur;
        cur = cur->next;
    }
    if (prev && (unsigned int)((unsigned char *)prev + prev->size) ==
                 (unsigned int)c) {
        prev->size += c->size;
        prev->flags = c->flags;
        prev->next = c->next;
        c = prev;
    }
    if (c->next && (unsigned int)((unsigned char *)c + c->size) ==
                    (unsigned int)c->next) {
        mm_chunk_t *nxt = c->next;
        c->size += nxt->size;
        c->flags = nxt->flags;
        c->next = nxt->next;
    }
}

static mm_chunk_t *heap_extend(unsigned int bytes)
{
    unsigned int pages = (bytes + MM_PAGE_SIZE - 1) >> 12;
    unsigned int start = g_heap_break;
    mm_chunk_t *chunk;
    if (pages == 0)
        pages = 1;
    if (start + pages * MM_PAGE_SIZE >= MM_HEAP_VBASE + MM_HEAP_SIZE)
        return 0;
    if (heap_commit(start, pages) != 0)
        return 0;
    g_heap_break += pages * MM_PAGE_SIZE;
    chunk = (mm_chunk_t *)start;
    chunk->size = pages * MM_PAGE_SIZE;
    chunk->flags = 0;
    chunk->magic = MM_CHUNK_MAGIC;
    free_insert_sorted(chunk);
    return chunk;
}

void *malloc(size_t n)
{
    unsigned int need = (unsigned int)n + sizeof(mm_chunk_t);
    unsigned int flags;
    mm_chunk_t *c, **prev;
    if (need < sizeof(mm_chunk_t) + MM_ALIGN)
        need = sizeof(mm_chunk_t) + MM_ALIGN;
    need = (need + MM_ALIGN - 1) & ~(MM_ALIGN - 1);
    flags = save_if();

    for (;;) {
        prev = &g_free_list;
        c = g_free_list;
        while (c) {
            unsigned int sz = c->size;
            if (sz >= need) {
                unsigned int rest = sz - need;
                if (rest >= sizeof(mm_chunk_t) + MM_ALIGN) {
                    mm_chunk_t *nxt = (mm_chunk_t *)
                        ((unsigned char *)c + need);
                    nxt->size = rest;
                    nxt->flags = c->flags;
                    nxt->magic = MM_CHUNK_MAGIC;
                    nxt->next = c->next;
                    c->size = need;
                    c->flags &= ~2u;
                    *prev = nxt;
                } else {
                    *prev = c->next;
                }
                c->flags |= 1u;
                restore_if(flags);
                return (void *)(c + 1);
            }
            prev = &c->next;
            c = c->next;
        }
        if (!heap_extend(need > MM_PAGE_SIZE ? need : MM_PAGE_SIZE))
            break;
    }
    restore_if(flags);
    return 0;
}

void free(void *p)
{
    mm_chunk_t *c;
    unsigned int flags;
    if (!p)
        return;
    c = (mm_chunk_t *)p - 1;
    flags = save_if();
    if (c->magic != MM_CHUNK_MAGIC || !(c->flags & 1u)) {
        restore_if(flags);
        return;
    }
    c->flags &= ~1u;
    free_insert_sorted(c);
    restore_if(flags);
}

void *calloc(size_t n, size_t m)
{
    size_t total = n * m;
    void *p = malloc(total);
    if (p)
        memset(p, 0, total);
    return p;
}

void *realloc(void *p, size_t n)
{
    void *q;
    if (!p)
        return malloc(n);
    if (n == 0) {
        free(p);
        return 0;
    }
    q = malloc(n);
    if (!q)
        return 0;
    {
        mm_chunk_t *c = (mm_chunk_t *)p - 1;
        unsigned int old = c->size - sizeof(mm_chunk_t);
        memcpy(q, p, old < n ? old : n);
    }
    free(p);
    return q;
}

/* ---- Page fault handler: demand zero pages and swap-in ---- */

static void mm_fatal(unsigned int cr2, unsigned int err)
{
    __asm__ volatile ("cli\n\t"
                      "mov $0xEE, %%al\n\t"
                      "out %%al, $0x80"
                      : : "r"(cr2), "r"(err) : "eax");
    for (;;)
        __asm__ volatile ("hlt");
}

void mm_page_fault(void *regs)
{
    unsigned int cr2, err = ((registers_t *)regs)->err_code;
    unsigned int *pte;
    unsigned int flags, pa;
    (void)err;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    flags = save_if();
    if (!g_paging_on || cr2 < MM_HEAP_VBASE ||
        cr2 >= MM_HEAP_VBASE + MM_HEAP_SIZE ||
        !commit_get(commit_index(cr2))) {
        restore_if(flags);
        mm_fatal(cr2, err);
    }
    pte = heap_pte(cr2);
    if (!pte) {
        restore_if(flags);
        mm_fatal(cr2, err);
    }
    if (*pte & MM_SWAP_BIT) {
        pa = swap_in_slot((*pte) >> 12);
        if (!pa) {
            restore_if(flags);
            mm_fatal(cr2, err);
        }
        *pte = pa | 0x07u;
        __asm__ volatile ("invlpg (%0)" : : "r"(cr2) : "memory");
    } else if (*pte == 0) {
        pa = alloc_pages_raw(1);
        if (!pa) {
            restore_if(flags);
            mm_fatal(cr2, err);
        }
        memset((void *)pa, 0, MM_PAGE_SIZE);
        *pte = pa | 0x07u;
        __asm__ volatile ("invlpg (%0)" : : "r"(cr2) : "memory");
    } else {
        restore_if(flags);
        mm_fatal(cr2, err);
    }
    restore_if(flags);
}

/* ---- Diagnostics exposed to the shell ---- */

static void append_text(char *buf, unsigned int cap, const char *s)
{
    unsigned int len = strlen(buf);
    while (*s && len + 1 < cap)
        buf[len++] = *s++;
    buf[len] = '\0';
}

static void append_uint(char *buf, unsigned int cap, unsigned int v)
{
    char tmp[12];
    unsigned int len = strlen(buf), n = 0;
    if (len + 12 >= cap)
        return;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    while (n--)
        buf[len++] = tmp[n];
    buf[len] = '\0';
}

void mm_stats(char *buf, unsigned int cap)
{
    unsigned int used = mm_pool_used();
    unsigned int pct = g_pool_pages ? (used * 100u) / g_pool_pages : 0;
    buf[0] = '\0';
    append_text(buf, cap, "RAM ");
    append_uint(buf, cap, (g_pool_pages + 128u) >> 8);
    append_text(buf, cap, " MiB kernel pool (");
    append_uint(buf, cap, MM_POOL_MB);
    append_text(buf, cap, " MiB cap), used ");
    append_uint(buf, cap, (used + 128u) >> 8);
    append_text(buf, cap, " MiB (");
    append_uint(buf, cap, pct);
    append_text(buf, cap, "%), free ");
    append_uint(buf, cap, (g_free_pages + 128u) >> 8);
    append_text(buf, cap, " MiB, swap ");
    append_uint(buf, cap, g_swap_used);
    append_text(buf, cap, "/");
    append_uint(buf, cap, MM_SWAP_PAGES);
    append_text(buf, cap, " slots (tail ");
    append_uint(buf, cap, MM_SWAP_SECTORS);
    append_text(buf, cap, " sectors)\n");
    append_text(buf, cap, "E820 usable ");
    append_uint(buf, cap, (g_ram_pages + 128u) >> 8);
    append_text(buf, cap, " MiB, heap ");
    append_uint(buf, cap, g_heap_alloc_pages);
    append_text(buf, cap, " pages, threshold ");
    append_uint(buf, cap, g_swap_high);
    append_text(buf, cap, "%\n");
}

unsigned int mm_e820_count(void)
{
    return g_e820_count;
}

static void append_hex32(char *buf, unsigned int cap, unsigned int v)
{
    const char *d = "0123456789ABCDEF";
    char tmp[9];
    unsigned int len = strlen(buf), n;
    if (len + 9 >= cap)
        return;
    for (n = 0; n < 8; n++) {
        tmp[n] = d[(v >> 28) & 0xF];
        v <<= 4;
    }
    tmp[8] = '\0';
    memcpy(buf + len, tmp, 9);
}

static void append_size(char *buf, unsigned int cap,
                        unsigned int lo, unsigned int hi)
{
    if (hi) {
        append_uint(buf, cap, hi);
        append_text(buf, cap, " GiB+");
    } else if (lo >= 0x100000u) {
        append_uint(buf, cap, lo >> 20);
        append_text(buf, cap, " MiB");
    } else {
        append_uint(buf, cap, lo >> 10);
        append_text(buf, cap, " KiB");
    }
}

int mm_e820_entry(unsigned int idx, char *buf, unsigned int cap)
{
    unsigned int ent, base_lo, base_hi, len_lo, len_hi, type;
    const char *name;

    buf[0] = '\0';
    if (idx >= g_e820_count)
        return -1;
    ent = E820_DATA_ADDR + idx * 20;
    base_lo = read_phys32(ent);
    base_hi = read_phys32(ent + 4);
    len_lo  = read_phys32(ent + 8);
    len_hi  = read_phys32(ent + 12);
    type    = read_phys32(ent + 16);
    switch (type) {
    case 1:  name = "RAM";          break;
    case 2:  name = "reserved";     break;
    case 3:  name = "ACPI reclaim"; break;
    case 4:  name = "ACPI NVS";     break;
    case 5:  name = "bad RAM";      break;
    default: name = "unknown";      break;
    }
    append_text(buf, cap, "  ");
    append_hex32(buf, cap, base_hi);
    append_text(buf, cap, ":");
    append_hex32(buf, cap, base_lo);
    append_text(buf, cap, " - ");
    append_hex32(buf, cap, base_hi + (base_lo + len_lo < base_lo ? 1u : 0u));
    append_text(buf, cap, ":");
    append_hex32(buf, cap, base_lo + len_lo);
    append_text(buf, cap, "  ");
    append_size(buf, cap, len_lo, len_hi);
    append_text(buf, cap, "  ");
    append_text(buf, cap, name);
    append_text(buf, cap, "\n");
    return 0;
}

