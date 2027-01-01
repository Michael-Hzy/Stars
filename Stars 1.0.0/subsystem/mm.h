/* Stars memory management: physical pages, paging, heap and automatic swap */
#ifndef STARS_MM_H
#define STARS_MM_H

#include <stddef.h>

#define MM_PAGE_SIZE   4096u
#define MM_POOL_MB     64u                /* kernel owns at most 64 MiB of RAM */
#define MM_POOL_PAGES  (MM_POOL_MB * 256u)
#define MM_SWAP_HIGH   80u                /* swap when pool usage exceeds 80% */
#define MM_HEAP_VBASE  0xC0000000u
#define MM_HEAP_PAGES  65536u             /* 256 MiB virtual heap */
#define MM_HEAP_SIZE   (MM_HEAP_PAGES * MM_PAGE_SIZE)
#define MM_SWAP_SECTORS 256u              /* last 256 sectors of the boot disk */
#define MM_SWAP_SEC    8u                 /* 8 sectors = 4 KiB page */
#define MM_SWAP_PAGES  (MM_SWAP_SECTORS / MM_SWAP_SEC)  /* 32 4 KiB slots */

void  mm_init(void);                      /* early E820 map + page bitmap */
void  mm_enable_paging(void);             /* 4 MiB identity + paged heap */
unsigned int mm_ram_pages(void);          /* E820 usable pages */
unsigned int mm_pool_pages(void);         /* pages granted to the 64 MiB pool */
unsigned int mm_pool_used(void);          /* allocated pages in the pool */
unsigned int mm_free_pages_count(void);
unsigned int mm_swap_used(void);
unsigned int mm_heap_used(void);
unsigned int mm_e820_count(void);
int  mm_e820_entry(unsigned int idx, char *buf, unsigned int cap);

void *mm_alloc_pages(unsigned int count);
void  mm_free_pages(void *ptr, unsigned int count);
void  mm_reserve_pages(unsigned int phys, unsigned int count);
void  mm_map_mmio(unsigned int phys, unsigned int size);

void *malloc(size_t n);
void *calloc(size_t n, size_t m);
void *realloc(void *p, size_t n);
void  free(void *p);

void mm_page_fault(void *regs);
int  mm_bios_disk(unsigned int lba, void *phys_buf, unsigned int sectors,
                  int write);
void mm_bios_disk_geometry(unsigned int *spt, unsigned int *heads,
                           unsigned int *cyls);
unsigned int mm_bios_disk_capacity(void);
unsigned int mm_swap_lba(void);
void mm_stats(char *buf, unsigned int cap);

#endif
