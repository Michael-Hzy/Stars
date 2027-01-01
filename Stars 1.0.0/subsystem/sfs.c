/* Stars SFS: original Star File System.
 *
 * Core idea:
 *   A volume is a contiguous span of sectors on the boot medium. Two mirrored
 *   Beacon sectors carry the generation and geometry. A Sector Map bitmap marks
 *   allocated sectors. Directory Pages hold named file and folder records.
 *   Trail Pages hold extent runs; every file is a constellation of contiguous
 *   sector runs. There is no FAT chain, no inode array and no copied layout
 *   from any other filesystem. All relative sector numbers are offsets from
 *   SFS_VOLUME_LBA.
 *
 * Directory model:
 *   The root Directory Page is fixed at sfs_dir_head. A folder record points
 *   to another Directory Page chain. Every Directory Page stores its parent
 *   Directory Page so "goto .." can climb back toward the root. Directory
 *   chains grow by allocating extra Directory Pages and linking their next
 *   fields. Deleting a folder releases its whole subtree recursively.
 */
#include "subsystem/sfs.h"
#include "subsystem/mm.h"
#include "subsystem/string.h"
#include "subsystem/output.h"

#define SFS_BLOCK             512u
#define SFS_IO_BUF_PHYS       0x50000u
#define SFS_MAGIC             "STARSFS1"
#define SFS_DIR_MAGIC         "SFDR"
#define SFS_TRAIL_MAGIC       "SFTR"
#define SFS_VERSION           1u
#define SFS_MAP_BITS          4096u
#define SFS_MAX_TRAIL_PAGES   (SFS_MAX_EXTENTS / SFS_TRAIL_EXTENTS)
#define SFS_MAX_DEPTH         16u

/* Beacon sector offsets */
#define SFS_SUP_MAGIC         0u
#define SFS_SUP_VERSION       8u
#define SFS_SUP_VOLUME_LBA    12u
#define SFS_SUP_TOTAL         16u
#define SFS_SUP_MAP_START     20u
#define SFS_SUP_MAP_SECTORS   24u
#define SFS_SUP_DIR_HEAD      28u
#define SFS_SUP_FREE          32u
#define SFS_SUP_HINT          36u
#define SFS_SUP_GEN           40u
#define SFS_SUP_CSUM          44u

/* Directory page offsets */
#define SFS_DIR_MAGIC_OFF     0u
#define SFS_DIR_NEXT_OFF      4u
#define SFS_DIR_COUNT_OFF     8u
#define SFS_DIR_CSUM_OFF      12u
#define SFS_DIR_PARENT_OFF    16u
#define SFS_DIR_ENTRY_BASE    32u
#define SFS_DIR_ENTRY_SIZE    40u

/* Directory record offsets and flags */
#define SFS_ENT_NAME          0u
#define SFS_ENT_SIZE          24u
#define SFS_ENT_HEAD          28u
#define SFS_ENT_FLAGS         32u
#define SFS_ENT_CSUM          34u
#define SFS_ENT_FILE          1u
#define SFS_ENT_FOLDER        2u

/* Trail page offsets */
#define SFS_TRAIL_MAGIC_OFF   0u
#define SFS_TRAIL_NEXT_OFF    4u
#define SFS_TRAIL_COUNT_OFF   8u
#define SFS_TRAIL_CSUM_OFF    12u
#define SFS_TRAIL_ENTRY_BASE  32u
#define SFS_TRAIL_ENTRY_SIZE  8u

typedef struct {
    unsigned int start;
    unsigned int sectors;
} sfs_extent_t;

typedef struct {
    unsigned int page_rel;
    unsigned int idx;
    unsigned int size;
    unsigned int head;
    unsigned int flags;
} sfs_entry_t;

static unsigned char sfs_page[SFS_BLOCK];
static unsigned char sfs_freemap[SFS_MAX_MAP_BYTES];
static unsigned char sfs_filebuf[SFS_MAX_FILE_BYTES + 1u];

static unsigned int sfs_total = 0;
static unsigned int sfs_map_start = 2;
static unsigned int sfs_map_sectors = 0;
static unsigned int sfs_dir_head = 0;
static unsigned int sfs_free = 0;
static unsigned int sfs_hint = 0;
static unsigned int sfs_generation = 0;
static unsigned int sfs_cwd = 0;
static int sfs_loaded = 0;

static unsigned int rd16(const unsigned char *p, unsigned int off)
{
    return (unsigned int)p[off] | ((unsigned int)p[off + 1u] << 8);
}

static unsigned int rd32(const unsigned char *p, unsigned int off)
{
    return (unsigned int)p[off]
         | ((unsigned int)p[off + 1u] << 8)
         | ((unsigned int)p[off + 2u] << 16)
         | ((unsigned int)p[off + 3u] << 24);
}

static void wr16(unsigned char *p, unsigned int off, unsigned int v)
{
    p[off] = (unsigned char)(v & 0xFFu);
    p[off + 1u] = (unsigned char)((v >> 8) & 0xFFu);
}

static void wr32(unsigned char *p, unsigned int off, unsigned int v)
{
    p[off] = (unsigned char)(v & 0xFFu);
    p[off + 1u] = (unsigned char)((v >> 8) & 0xFFu);
    p[off + 2u] = (unsigned char)((v >> 16) & 0xFFu);
    p[off + 3u] = (unsigned char)((v >> 24) & 0xFFu);
}

static unsigned int sfs_hash_bytes(const unsigned char *p, unsigned int len)
{
    unsigned int h = 0x811C9DC5u;
    unsigned int i;
    for (i = 0; i < len; i++) {
        h ^= (unsigned int)p[i];
        h *= 0x01000193u;
    }
    return h;
}

static unsigned int sfs_hash_skip(const unsigned char *p, unsigned int csum_off)
{
    unsigned int h = 0x811C9DC5u;
    unsigned int i;
    for (i = 0; i < SFS_BLOCK; i++) {
        if (i >= csum_off && i < csum_off + 4u)
            continue;
        h ^= (unsigned int)p[i];
        h *= 0x01000193u;
    }
    return h;
}

static unsigned int sfs_name_hash(const char *name)
{
    unsigned int len = (unsigned int)strlen(name);
    if (len >= SFS_NAME_LEN)
        len = SFS_NAME_LEN - 1u;
    return sfs_hash_bytes((const unsigned char *)name, len);
}

/* ---- Low-level block I/O through the shared BIOS disk thunk ---- */

static int sfs_bios_rw(unsigned int abs_lba, int write)
{
    memcpy((void *)SFS_IO_BUF_PHYS, sfs_page, SFS_BLOCK);
    if (mm_bios_disk(abs_lba, (void *)SFS_IO_BUF_PHYS, 1, write) != 0)
        return -1;
    if (!write)
        memcpy(sfs_page, (void *)SFS_IO_BUF_PHYS, SFS_BLOCK);
    return 0;
}

static int sfs_io_rel(unsigned int rel, unsigned char *buf, int write)
{
    if (rel >= sfs_total)
        return -1;
    if (buf != sfs_page)
        memcpy(sfs_page, buf, SFS_BLOCK);
    if (sfs_bios_rw(SFS_VOLUME_LBA + rel, write) != 0)
        return -1;
    if (!write && buf != sfs_page)
        memcpy(buf, sfs_page, SFS_BLOCK);
    return 0;
}

/* ---- Sector Map bitmap ---- */

static int sfs_bit_get(unsigned int rel)
{
    if (rel >= sfs_total)
        return 1;
    return (int)((sfs_freemap[rel >> 3] >> (rel & 7u)) & 1u);
}

static void sfs_bit_set(unsigned int rel, unsigned int used)
{
    unsigned char mask = (unsigned char)(1u << (rel & 7u));
    if (used)
        sfs_freemap[rel >> 3] |= mask;
    else
        sfs_freemap[rel >> 3] &= (unsigned char)~mask;
}

static void sfs_mark_range(unsigned int start, unsigned int len, int used)
{
    unsigned int i;
    for (i = 0; i < len; i++) {
        unsigned int rel = start + i;
        int old = sfs_bit_get(rel);
        if (used && !old) {
            sfs_bit_set(rel, 1);
            sfs_free--;
        } else if (!used && old) {
            sfs_bit_set(rel, 0);
            sfs_free++;
        }
    }
}

static int sfs_load_map(void)
{
    unsigned int i;
    if (sfs_map_sectors * SFS_BLOCK > SFS_MAX_MAP_BYTES)
        return -1;
    for (i = 0; i < sfs_map_sectors; i++) {
        if (sfs_io_rel(sfs_map_start + i, sfs_freemap + i * SFS_BLOCK, 0) != 0)
            return -1;
    }
    return 0;
}

static int sfs_save_map(void)
{
    unsigned int i;
    for (i = 0; i < sfs_map_sectors; i++) {
        if (sfs_io_rel(sfs_map_start + i, sfs_freemap + i * SFS_BLOCK, 1) != 0)
            return -1;
    }
    return 0;
}

static int sfs_find_free_run(unsigned int start, unsigned int max_len,
                             unsigned int *out_start, unsigned int *out_len)
{
    unsigned int i, rel, best_start = 0, best_len = 0;
    unsigned int reserved_end = sfs_map_start + sfs_map_sectors;
    if (sfs_total == 0 || max_len == 0)
        return -1;
    start %= sfs_total;
    for (i = 0; i < sfs_total; i++) {
        rel = (start + i) % sfs_total;
        if (rel < reserved_end) {
            best_len = 0;
            continue;
        }
        if (!sfs_bit_get(rel)) {
            if (best_len == 0)
                best_start = rel;
            best_len++;
            if (best_len >= max_len)
                break;
        } else {
            best_len = 0;
        }
    }
    if (best_len == 0)
        return -1;
    *out_start = best_start;
    *out_len = best_len;
    return 0;
}

static int sfs_alloc_one(unsigned int *out)
{
    unsigned int start, len;
    if (sfs_find_free_run(sfs_hint, 1, &start, &len) != 0)
        return -1;
    sfs_mark_range(start, 1, 1);
    sfs_hint = (start + 1u) % sfs_total;
    *out = start;
    return 0;
}

static void sfs_free_one(unsigned int rel)
{
    if (rel >= sfs_total)
        return;
    sfs_mark_range(rel, 1, 0);
}

/* ---- Beacon sectors ---- */

static int sfs_super_read(unsigned int rel, unsigned char *sb,
                          unsigned int *out_gen)
{
    /* Read the beacon sector directly by absolute LBA: sfs_total is still 0
     * before the volume is mounted, so sfs_io_rel cannot be used here. */
    if (rel > 1)
        return -1;
    if (sfs_bios_rw(SFS_VOLUME_LBA + rel, 0) != 0)
        return -1;
    memcpy(sb, sfs_page, SFS_BLOCK);
    if (memcmp(sb + SFS_SUP_MAGIC, SFS_MAGIC, 8) != 0)
        return -1;
    if (rd32(sb, SFS_SUP_CSUM) != sfs_hash_skip(sb, SFS_SUP_CSUM))
        return -1;
    if (rd32(sb, SFS_SUP_VERSION) != SFS_VERSION)
        return -1;
    if (rd32(sb, SFS_SUP_VOLUME_LBA) != SFS_VOLUME_LBA)
        return -1;
    if (rd32(sb, SFS_SUP_TOTAL) == 0 ||
        rd32(sb, SFS_SUP_TOTAL) > SFS_MAX_VOLUME_SECTORS)
        return -1;
    if (rd32(sb, SFS_SUP_MAP_START) != 2)
        return -1;
    if (rd32(sb, SFS_SUP_MAP_SECTORS) == 0 ||
        rd32(sb, SFS_SUP_MAP_SECTORS) > (SFS_MAX_MAP_BYTES / SFS_BLOCK))
        return -1;
    if (rd32(sb, SFS_SUP_DIR_HEAD) !=
        2u + rd32(sb, SFS_SUP_MAP_SECTORS))
        return -1;
    *out_gen = rd32(sb, SFS_SUP_GEN);
    return 0;
}

static int sfs_write_super(void)
{
    unsigned char sb[SFS_BLOCK];
    memset(sb, 0, sizeof(sb));
    memcpy(sb + SFS_SUP_MAGIC, SFS_MAGIC, 8);
    wr32(sb, SFS_SUP_VERSION, SFS_VERSION);
    wr32(sb, SFS_SUP_VOLUME_LBA, SFS_VOLUME_LBA);
    wr32(sb, SFS_SUP_TOTAL, sfs_total);
    wr32(sb, SFS_SUP_MAP_START, sfs_map_start);
    wr32(sb, SFS_SUP_MAP_SECTORS, sfs_map_sectors);
    wr32(sb, SFS_SUP_DIR_HEAD, sfs_dir_head);
    wr32(sb, SFS_SUP_FREE, sfs_free);
    wr32(sb, SFS_SUP_HINT, sfs_hint);
    wr32(sb, SFS_SUP_GEN, sfs_generation);
    wr32(sb, SFS_SUP_CSUM, sfs_hash_skip(sb, SFS_SUP_CSUM));
    if (sfs_io_rel(0, sb, 1) != 0)
        return -1;
    return sfs_io_rel(1, sb, 1);
}

static int sfs_commit(void)
{
    if (sfs_save_map() != 0)
        return -1;
    sfs_generation++;
    return sfs_write_super();
}

int sfs_mount(void)
{
    unsigned char sb0[SFS_BLOCK], sb1[SFS_BLOCK];
    unsigned char *chosen;
    unsigned int gen0 = 0, gen1 = 0;
    unsigned int total, map_sectors, dir_head, i;

    if (sfs_loaded)
        return 0;
    gen0 = 0;
    gen1 = 0;
    {
        int ok0 = sfs_super_read(0, sb0, &gen0);
        int ok1 = sfs_super_read(1, sb1, &gen1);
        /* sfs_super_read returns 0 on success and -1 on failure. */
        if (ok0 != 0 && ok1 != 0)
            return -1;
        if (ok0 == 0 && (ok1 != 0 || gen0 >= gen1))
            chosen = sb0;
        else
            chosen = sb1;
    }
    total = rd32(chosen, SFS_SUP_TOTAL);
    if (total == 0)
        return -1;
    map_sectors = rd32(chosen, SFS_SUP_MAP_SECTORS);
    dir_head = rd32(chosen, SFS_SUP_DIR_HEAD);
    if (map_sectors != ((total + SFS_MAP_BITS - 1u) / SFS_MAP_BITS))
        return -1;
    if (dir_head == 0 || dir_head >= total)
        return -1;
    if (rd32(chosen, SFS_SUP_FREE) > total - dir_head - 1u)
        return -1;

    sfs_total = total;
    sfs_map_start = 2;
    sfs_map_sectors = map_sectors;
    sfs_dir_head = dir_head;
    sfs_free = rd32(chosen, SFS_SUP_FREE);
    sfs_hint = rd32(chosen, SFS_SUP_HINT) % sfs_total;
    sfs_generation = rd32(chosen, SFS_SUP_GEN);
    if (sfs_load_map() != 0)
        return -1;
    for (i = 0; i <= dir_head; i++) {
        if (!sfs_bit_get(i))
            return -1;
    }
    sfs_cwd = sfs_dir_head;
    sfs_loaded = 1;
    return 0;
}

/* ---- Directory Pages ---- */

static unsigned char *sfs_dir_entry(unsigned char *pg, unsigned int idx)
{
    return pg + SFS_DIR_ENTRY_BASE + idx * SFS_DIR_ENTRY_SIZE;
}

static unsigned int sfs_dir_recount(const unsigned char *pg)
{
    unsigned int i, n = 0;
    for (i = 0; i < SFS_DIR_ENTRIES; i++) {
        if (pg[SFS_DIR_ENTRY_BASE + i * SFS_DIR_ENTRY_SIZE] != 0)
            n++;
    }
    return n;
}

static int sfs_dir_read(unsigned int rel, unsigned char *pg)
{
    unsigned int count;
    if (sfs_io_rel(rel, pg, 0) != 0)
        return -1;
    if (memcmp(pg + SFS_DIR_MAGIC_OFF, SFS_DIR_MAGIC, 4) != 0)
        return -1;
    if (rd32(pg, SFS_DIR_CSUM_OFF) != sfs_hash_skip(pg, SFS_DIR_CSUM_OFF))
        return -1;
    count = rd16(pg, SFS_DIR_COUNT_OFF);
    if (count > SFS_DIR_ENTRIES)
        return -1;
    if (count != sfs_dir_recount(pg))
        return -1;
    return 0;
}

static int sfs_dir_write(unsigned int rel, unsigned char *pg)
{
    memcpy(pg + SFS_DIR_MAGIC_OFF, SFS_DIR_MAGIC, 4);
    wr16(pg, SFS_DIR_COUNT_OFF, sfs_dir_recount(pg));
    wr32(pg, SFS_DIR_CSUM_OFF, sfs_hash_skip(pg, SFS_DIR_CSUM_OFF));
    return sfs_io_rel(rel, pg, 1);
}

static int sfs_dir_init_page(unsigned int rel, unsigned int parent)
{
    unsigned char pg[SFS_BLOCK];
    memset(pg, 0, sizeof(pg));
    wr32(pg, SFS_DIR_PARENT_OFF, parent);
    return sfs_dir_write(rel, pg);
}

static int sfs_dir_parent(unsigned int rel, unsigned int *out)
{
    unsigned char pg[SFS_BLOCK];
    if (out == 0 || rel == 0)
        return -1;
    if (sfs_dir_read(rel, pg) != 0)
        return -1;
    *out = rd32(pg, SFS_DIR_PARENT_OFF);
    return 0;
}

static void sfs_fill_entry(unsigned char *e, const char *name,
                           unsigned int size, unsigned int head,
                           unsigned int flags)
{
    unsigned int len = (unsigned int)strlen(name);
    memset(e, 0, SFS_DIR_ENTRY_SIZE);
    memcpy(e + SFS_ENT_NAME, name, len);
    wr32(e, SFS_ENT_SIZE, size);
    wr32(e, SFS_ENT_HEAD, head);
    wr16(e, SFS_ENT_FLAGS, flags);
    wr16(e, SFS_ENT_CSUM, sfs_name_hash(name) & 0xFFFFu);
}

/* Returns 0 when found, 1 when absent, -1 on I/O or format error. */
static int sfs_dir_lookup(unsigned int dir_head, const char *name,
                          sfs_entry_t *out)
{
    unsigned int cur = dir_head, guard = 0;
    unsigned int name_csum;
    if (dir_head == 0 || !name)
        return -1;
    name_csum = sfs_name_hash(name);
    while (cur) {
        unsigned char pg[SFS_BLOCK];
        unsigned int i, count;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        count = rd16(pg, SFS_DIR_COUNT_OFF);
        for (i = 0; i < count; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            if (e[SFS_ENT_NAME] == 0)
                continue;
            if (rd16(e, SFS_ENT_CSUM) == (name_csum & 0xFFFFu) &&
                strcmp((const char *)(e + SFS_ENT_NAME), name) == 0) {
                if (out) {
                    out->page_rel = cur;
                    out->idx = i;
                    out->size = rd32(e, SFS_ENT_SIZE);
                    out->head = rd32(e, SFS_ENT_HEAD);
                    out->flags = rd16(e, SFS_ENT_FLAGS);
                }
                return 0;
            }
        }
        cur = rd32(pg, SFS_DIR_NEXT_OFF);
    }
    return 1;
}

static int sfs_dir_append_in(unsigned int dir_head, const char *name,
                             unsigned int size, unsigned int head,
                             unsigned int flags)
{
    unsigned char pg[SFS_BLOCK];
    unsigned int cur = dir_head, guard = 0, last = 0, parent = 0, new_rel = 0;

    if (dir_head == 0 || sfs_dir_parent(dir_head, &parent) != 0)
        return -1;
    while (cur) {
        unsigned int i;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        for (i = 0; i < SFS_DIR_ENTRIES; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            if (e[SFS_ENT_NAME] == 0) {
                sfs_fill_entry(e, name, size, head, flags);
                return sfs_dir_write(cur, pg);
            }
        }
        last = cur;
        cur = rd32(pg, SFS_DIR_NEXT_OFF);
    }
    if (last == 0 || sfs_alloc_one(&new_rel) != 0)
        return -1;
    if (sfs_dir_read(last, pg) != 0) {
        sfs_free_one(new_rel);
        return -1;
    }
    wr32(pg, SFS_DIR_NEXT_OFF, new_rel);
    if (sfs_dir_write(last, pg) != 0) {
        sfs_free_one(new_rel);
        return -1;
    }
    memset(pg, 0, sizeof(pg));
    wr32(pg, SFS_DIR_PARENT_OFF, parent);
    sfs_fill_entry(sfs_dir_entry(pg, 0), name, size, head, flags);
    if (sfs_dir_write(new_rel, pg) != 0) {
        if (sfs_dir_read(last, pg) == 0) {
            wr32(pg, SFS_DIR_NEXT_OFF, 0);
            sfs_dir_write(last, pg);
        }
        sfs_free_one(new_rel);
        return -1;
    }
    return 0;
}

static int sfs_dir_set_in(unsigned int dir_head, const char *name,
                          unsigned int size, unsigned int head,
                          unsigned int flags)
{
    sfs_entry_t e;
    int r = sfs_dir_lookup(dir_head, name, &e);
    if (r == 1)
        return sfs_dir_append_in(dir_head, name, size, head, flags);
    if (r != 0)
        return -1;
    if (sfs_dir_read(e.page_rel, sfs_page) != 0)
        return -1;
    sfs_fill_entry(sfs_dir_entry(sfs_page, e.idx), name, size, head, flags);
    return sfs_dir_write(e.page_rel, sfs_page);
}

static int sfs_dir_remove_in(unsigned int dir_head, const char *name)
{
    sfs_entry_t e;
    int r = sfs_dir_lookup(dir_head, name, &e);
    if (r != 0)
        return -1;
    if (sfs_dir_read(e.page_rel, sfs_page) != 0)
        return -1;
    memset(sfs_dir_entry(sfs_page, e.idx), 0, SFS_DIR_ENTRY_SIZE);
    return sfs_dir_write(e.page_rel, sfs_page);
}

static int sfs_count_tree(unsigned int dir_head, unsigned int *files,
                          unsigned int *folders, unsigned int depth)
{
    unsigned int cur = dir_head, guard = 0;
    if (depth > SFS_MAX_DEPTH)
        return -1;
    while (cur) {
        unsigned char pg[SFS_BLOCK];
        unsigned int i, count;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        count = rd16(pg, SFS_DIR_COUNT_OFF);
        for (i = 0; i < count; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            unsigned int flags;
            if (e[SFS_ENT_NAME] == 0)
                continue;
            flags = rd16(e, SFS_ENT_FLAGS);
            if (flags == SFS_ENT_FILE) {
                (*files)++;
            } else if (flags == SFS_ENT_FOLDER) {
                (*folders)++;
                if (sfs_count_tree(rd32(e, SFS_ENT_HEAD), files, folders,
                                   depth + 1u) != 0)
                    return -1;
            } else {
                return -1;
            }
        }
        cur = rd32(pg, SFS_DIR_NEXT_OFF);
    }
    return 0;
}

/* ---- Trail Pages and extent runs ---- */

static int sfs_alloc_extents(unsigned int sectors, sfs_extent_t *ext,
                             unsigned int *out_count)
{
    unsigned int scan = sfs_hint, remaining = sectors, n = 0;
    *out_count = 0;
    while (remaining > 0) {
        unsigned int start, len, take;
        if (sfs_find_free_run(scan, remaining, &start, &len) != 0) {
            while (n > 0) {
                n--;
                sfs_mark_range(ext[n].start, ext[n].sectors, 0);
            }
            return -1;
        }
        take = len < remaining ? len : remaining;
        sfs_mark_range(start, take, 1);
        ext[n].start = start;
        ext[n].sectors = take;
        n++;
        remaining -= take;
        scan = (start + take) % sfs_total;
    }
    sfs_hint = (ext[n - 1u].start + ext[n - 1u].sectors) % sfs_total;
    *out_count = n;
    return 0;
}

static void sfs_free_extents(const sfs_extent_t *ext, unsigned int count)
{
    unsigned int i;
    for (i = 0; i < count; i++)
        sfs_mark_range(ext[i].start, ext[i].sectors, 0);
}

static int sfs_walk_trail(unsigned int head, sfs_extent_t *ext,
                          unsigned int max_ext, unsigned int *out_ext_count,
                          unsigned int *trail_rels, unsigned int max_trails,
                          unsigned int *out_trail_count)
{
    unsigned int cur = head, guard = 0;
    unsigned int ec = 0, tc = 0;
    *out_ext_count = 0;
    *out_trail_count = 0;
    while (cur) {
        unsigned char pg[SFS_BLOCK];
        unsigned int j, count;
        if (++guard > sfs_total)
            return -1;
        if (tc >= max_trails)
            return -1;
        if (trail_rels)
            trail_rels[tc] = cur;
        tc++;
        if (sfs_io_rel(cur, pg, 0) != 0)
            return -1;
        if (memcmp(pg + SFS_TRAIL_MAGIC_OFF, SFS_TRAIL_MAGIC, 4) != 0)
            return -1;
        if (rd32(pg, SFS_TRAIL_CSUM_OFF) !=
            sfs_hash_skip(pg, SFS_TRAIL_CSUM_OFF))
            return -1;
        count = rd16(pg, SFS_TRAIL_COUNT_OFF);
        if (count > SFS_TRAIL_EXTENTS)
            return -1;
        for (j = 0; j < count; j++) {
            unsigned int off = SFS_TRAIL_ENTRY_BASE + j * SFS_TRAIL_ENTRY_SIZE;
            sfs_extent_t e;
            e.start = rd32(pg, off);
            e.sectors = rd32(pg, off + 4u);
            if (e.start >= sfs_total || e.sectors == 0 ||
                e.sectors > sfs_total - e.start)
                return -1;
            if (ec >= max_ext)
                return -1;
            ext[ec++] = e;
        }
        cur = rd32(pg, SFS_TRAIL_NEXT_OFF);
    }
    *out_ext_count = ec;
    *out_trail_count = tc;
    return 0;
}

static int sfs_write_trail(const unsigned int *trail_rels,
                           unsigned int trail_count,
                           const sfs_extent_t *ext, unsigned int ext_count)
{
    unsigned char pg[SFS_BLOCK];
    unsigned int i;
    for (i = 0; i < trail_count; i++) {
        unsigned int base = i * SFS_TRAIL_EXTENTS;
        unsigned int j, count = ext_count - base;
        if (count > SFS_TRAIL_EXTENTS)
            count = SFS_TRAIL_EXTENTS;
        memset(pg, 0, sizeof(pg));
        memcpy(pg + SFS_TRAIL_MAGIC_OFF, SFS_TRAIL_MAGIC, 4);
        wr32(pg, SFS_TRAIL_NEXT_OFF,
             i + 1u < trail_count ? trail_rels[i + 1u] : 0u);
        wr16(pg, SFS_TRAIL_COUNT_OFF, count);
        for (j = 0; j < count; j++) {
            unsigned int off = SFS_TRAIL_ENTRY_BASE + j * SFS_TRAIL_ENTRY_SIZE;
            wr32(pg, off, ext[base + j].start);
            wr32(pg, off + 4u, ext[base + j].sectors);
        }
        wr32(pg, SFS_TRAIL_CSUM_OFF, sfs_hash_skip(pg, SFS_TRAIL_CSUM_OFF));
        if (sfs_io_rel(trail_rels[i], pg, 1) != 0)
            return -1;
    }
    return 0;
}

static int sfs_free_chain(unsigned int head)
{
    sfs_extent_t ext[SFS_MAX_EXTENTS];
    unsigned int trails[SFS_MAX_TRAIL_PAGES];
    unsigned int ec = 0, tc = 0, i;
    if (head == 0)
        return 0;
    if (sfs_walk_trail(head, ext, SFS_MAX_EXTENTS, &ec,
                       trails, SFS_MAX_TRAIL_PAGES, &tc) != 0)
        return -1;
    sfs_free_extents(ext, ec);
    for (i = 0; i < tc; i++)
        sfs_free_one(trails[i]);
    return 0;
}

/* ---- File data ---- */

static int sfs_write_data(const sfs_extent_t *ext, unsigned int count,
                          const unsigned char *data, unsigned int size)
{
    unsigned int done = 0, ei = 0, off = 0;
    while (done < size && ei < count) {
        unsigned int run_bytes = ext[ei].sectors * SFS_BLOCK;
        unsigned int take = run_bytes - off;
        if (take > size - done)
            take = size - done;
        if (take > SFS_BLOCK)
            take = SFS_BLOCK;
        memset(sfs_page, 0, SFS_BLOCK);
        memcpy(sfs_page, data + done, take);
        if (sfs_io_rel(ext[ei].start + off / SFS_BLOCK, sfs_page, 1) != 0)
            return -1;
        done += take;
        off += take;
        if (off == run_bytes) {
            ei++;
            off = 0;
        }
    }
    return done == size ? 0 : -1;
}

static int sfs_read_data(const sfs_extent_t *ext, unsigned int count,
                         unsigned char *out, unsigned int size)
{
    unsigned int done = 0, ei = 0, off = 0;
    while (done < size && ei < count) {
        unsigned int run_bytes = ext[ei].sectors * SFS_BLOCK;
        unsigned int take = run_bytes - off;
        if (take > size - done)
            take = size - done;
        if (take > SFS_BLOCK)
            take = SFS_BLOCK;
        if (sfs_io_rel(ext[ei].start + off / SFS_BLOCK, sfs_page, 0) != 0)
            return -1;
        memcpy(out + done, sfs_page, take);
        done += take;
        off += take;
        if (off == run_bytes) {
            ei++;
            off = 0;
        }
    }
    return done == size ? 0 : -1;
}

/* ---- Public file, folder and navigation operations ---- */

static int sfs_valid_name(const char *name)
{
    unsigned int i, len;
    if (!name)
        return 0;
    len = (unsigned int)strlen(name);
    if (len == 0 || len >= SFS_NAME_LEN)
        return 0;
    if (len == 1 && name[0] == '.')
        return 0;
    if (len == 2 && name[0] == '.' && name[1] == '.')
        return 0;
    for (i = 0; i < len; i++) {
        char c = name[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok)
            return 0;
    }
    return 1;
}

int sfs_format(void)
{
    unsigned int cap = mm_bios_disk_capacity();
    unsigned char pg[SFS_BLOCK];
    unsigned int total, map_sectors, i;

    if (cap <= SFS_VOLUME_LBA + MM_SWAP_SECTORS + 64u)
        return -1;
    total = cap - SFS_VOLUME_LBA - MM_SWAP_SECTORS;
    if (total > SFS_MAX_VOLUME_SECTORS)
        total = SFS_MAX_VOLUME_SECTORS;
    map_sectors = (total + SFS_MAP_BITS - 1u) / SFS_MAP_BITS;
    if (map_sectors == 0 || map_sectors > (SFS_MAX_MAP_BYTES / SFS_BLOCK))
        return -1;
    if (total < 2u + map_sectors + 32u)
        return -1;

    sfs_total = total;
    sfs_map_start = 2;
    sfs_map_sectors = map_sectors;
    sfs_dir_head = 2u + map_sectors;
    sfs_hint = sfs_dir_head + 1u;
    if (sfs_hint >= sfs_total)
        sfs_hint = sfs_map_start + sfs_map_sectors;
    sfs_generation = 1;
    sfs_loaded = 0;
    sfs_cwd = sfs_dir_head;

    memset(sfs_freemap, 0, sizeof(sfs_freemap));
    for (i = 0; i <= sfs_dir_head; i++)
        sfs_bit_set(i, 1);
    sfs_free = total - sfs_dir_head - 1u;

    if (sfs_save_map() != 0)
        return -1;
    memset(pg, 0, sizeof(pg));
    wr32(pg, SFS_DIR_PARENT_OFF, 0);
    if (sfs_dir_write(sfs_dir_head, pg) != 0)
        return -1;
    if (sfs_write_super() != 0)
        return -1;
    sfs_loaded = 1;
    sfs_cwd = sfs_dir_head;
    return 0;
}

int sfs_write_file(const char *name, const unsigned char *data,
                   unsigned int size)
{
    sfs_extent_t ext[SFS_MAX_EXTENTS];
    unsigned int trails[SFS_MAX_TRAIL_PAGES];
    unsigned int ext_count = 0, trail_count = 0, i;
    unsigned int old_head = 0;
    sfs_entry_t e;
    int found;

    if (sfs_mount() != 0)
        return -1;
    if (!sfs_valid_name(name) || size > SFS_MAX_FILE_BYTES || !data)
        return -1;
    if (sfs_cwd == 0)
        sfs_cwd = sfs_dir_head;
    found = sfs_dir_lookup(sfs_cwd, name, &e);
    if (found == 0) {
        if (e.flags != SFS_ENT_FILE)
            return -1;
        old_head = e.head;
    } else if (found != 1) {
        return -1;
    }

    if (size > 0) {
        unsigned int sectors = (size + SFS_BLOCK - 1u) / SFS_BLOCK;
        if (sfs_alloc_extents(sectors, ext, &ext_count) != 0)
            return -1;
        trail_count = (ext_count + SFS_TRAIL_EXTENTS - 1u) / SFS_TRAIL_EXTENTS;
        for (i = 0; i < trail_count; i++) {
            if (sfs_alloc_one(&trails[i]) != 0) {
                while (i > 0)
                    sfs_free_one(trails[--i]);
                sfs_free_extents(ext, ext_count);
                return -1;
            }
        }
        if (sfs_write_data(ext, ext_count, data, size) != 0 ||
            sfs_write_trail(trails, trail_count, ext, ext_count) != 0) {
            for (i = 0; i < trail_count; i++)
                sfs_free_one(trails[i]);
            sfs_free_extents(ext, ext_count);
            return -1;
        }
    }
    if (sfs_dir_set_in(sfs_cwd, name, size,
                       trail_count ? trails[0] : 0u, SFS_ENT_FILE) != 0) {
        for (i = 0; i < trail_count; i++)
            sfs_free_one(trails[i]);
        sfs_free_extents(ext, ext_count);
        return -1;
    }
    if (sfs_commit() != 0)
        return -1;
    if (old_head) {
        if (sfs_free_chain(old_head) != 0)
            return -1;
        if (sfs_commit() != 0)
            return -1;
    }
    return 0;
}

int sfs_read_file(const char *name, unsigned char *out, unsigned int cap,
                  unsigned int *out_size)
{
    sfs_extent_t ext[SFS_MAX_EXTENTS];
    unsigned int trails[SFS_MAX_TRAIL_PAGES];
    sfs_entry_t e;
    unsigned int size, ec = 0, tc = 0, sectors = 0, i;

    if (!out || !out_size || sfs_mount() != 0 || sfs_cwd == 0)
        return -1;
    if (sfs_dir_lookup(sfs_cwd, name, &e) != 0)
        return -1;
    if (e.flags != SFS_ENT_FILE)
        return -1;
    size = e.size;
    if (size > cap)
        return -1;
    *out_size = size;
    if (size == 0)
        return 0;
    if (sfs_walk_trail(e.head, ext, SFS_MAX_EXTENTS, &ec,
                       trails, SFS_MAX_TRAIL_PAGES, &tc) != 0)
        return -1;
    for (i = 0; i < ec; i++)
        sectors += ext[i].sectors;
    if (sectors < (size + SFS_BLOCK - 1u) / SFS_BLOCK)
        return -1;
    return sfs_read_data(ext, ec, out, size);
}

static int sfs_delete_tree(unsigned int dir_head, unsigned int depth)
{
    unsigned int cur = dir_head, guard = 0;
    if (depth > SFS_MAX_DEPTH)
        return -1;
    while (cur) {
        unsigned char pg[SFS_BLOCK];
        unsigned int i, count, next;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        next = rd32(pg, SFS_DIR_NEXT_OFF);
        count = rd16(pg, SFS_DIR_COUNT_OFF);
        for (i = 0; i < count; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            unsigned int flags, head;
            if (e[SFS_ENT_NAME] == 0)
                continue;
            flags = rd16(e, SFS_ENT_FLAGS);
            head = rd32(e, SFS_ENT_HEAD);
            if (flags == SFS_ENT_FILE) {
                if (sfs_free_chain(head) != 0)
                    return -1;
            } else if (flags == SFS_ENT_FOLDER) {
                if (sfs_delete_tree(head, depth + 1u) != 0)
                    return -1;
            } else {
                return -1;
            }
        }
        sfs_free_one(cur);
        cur = next;
    }
    return 0;
}

int sfs_delete_item(const char *name, int expected)
{
    sfs_entry_t e;
    if (sfs_mount() != 0)
        return -1;
    if (!name || name[0] == '\0' || sfs_cwd == 0)
        return -1;
    if (strcmp(name, "/") == 0 || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0)
        return -1;
    if (sfs_dir_lookup(sfs_cwd, name, &e) != 0)
        return -1;
    if (expected != SFS_DELETE_ANY && expected != (int)e.flags)
        return -1;
    if (e.flags == SFS_ENT_FILE) {
        if (sfs_free_chain(e.head) != 0)
            return -1;
    } else if (e.flags == SFS_ENT_FOLDER) {
        if (e.head == sfs_cwd)
            return -1;
        if (sfs_delete_tree(e.head, 0) != 0)
            return -1;
    } else {
        return -1;
    }
    if (sfs_dir_remove_in(sfs_cwd, name) != 0)
        return -1;
    return sfs_commit();
}

int sfs_remove_file(const char *name)
{
    return sfs_delete_item(name, SFS_DELETE_FILE);
}

int sfs_create_folder(const char *name)
{
    unsigned int new_dir = 0;
    sfs_entry_t e;

    if (sfs_mount() != 0)
        return -1;
    if (!sfs_valid_name(name) || sfs_cwd == 0)
        return -1;
    if (strcasecmp(name, "Stars") == 0)
        return -1;
    if (sfs_dir_lookup(sfs_cwd, name, &e) == 0)
        return -1;
    if (sfs_alloc_one(&new_dir) != 0)
        return -1;
    if (sfs_dir_init_page(new_dir, sfs_cwd) != 0) {
        sfs_free_one(new_dir);
        return -1;
    }
    if (sfs_dir_set_in(sfs_cwd, name, 0, new_dir, SFS_ENT_FOLDER) != 0) {
        sfs_free_one(new_dir);
        return -1;
    }
    return sfs_commit();
}

int sfs_goto_folder(const char *name)
{
    sfs_entry_t e;
    unsigned int parent = 0;

    if (sfs_mount() != 0 || !name || sfs_cwd == 0)
        return -1;
    if (strcasecmp(name, "Stars") == 0 ||
        strcmp(name, "/") == 0 || strcmp(name, ".") == 0) {
        sfs_cwd = sfs_dir_head;
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        if (sfs_dir_parent(sfs_cwd, &parent) != 0)
            return -1;
        if (parent == 0) {
            if (sfs_cwd != sfs_dir_head)
                sfs_cwd = sfs_dir_head;
            return 0;
        }
        sfs_cwd = parent;
        return 0;
    }
    if (sfs_dir_lookup(sfs_cwd, name, &e) != 0)
        return -1;
    if (e.flags != SFS_ENT_FOLDER || e.head == 0)
        return -1;
    sfs_cwd = e.head;
    return 0;
}

/* ---- Inspection and self-test ---- */

static void sfs_append(char *buf, unsigned int cap, const char *s)
{
    unsigned int len = (unsigned int)strlen(buf);
    unsigned int i = 0;
    if (len >= cap)
        return;
    while (s[i] && len + 1u < cap)
        buf[len++] = s[i++];
    buf[len] = '\0';
}

static void sfs_append_uint(char *buf, unsigned int cap, unsigned int v)
{
    char tmp[12];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    while (n > 0) {
        char one[2] = { tmp[--n], '\0' };
        sfs_append(buf, cap, one);
    }
}

static int sfs_find_folder_by_head(unsigned int dir_head,
                                   unsigned int child_head, char *out)
{
    unsigned int cur = dir_head, guard = 0;
    while (cur) {
        unsigned char pg[SFS_BLOCK];
        unsigned int i, count;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        count = rd16(pg, SFS_DIR_COUNT_OFF);
        for (i = 0; i < count; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            if (e[SFS_ENT_NAME] == 0)
                continue;
            if (rd16(e, SFS_ENT_FLAGS) == SFS_ENT_FOLDER &&
                rd32(e, SFS_ENT_HEAD) == child_head) {
                memcpy(out, (const char *)(e + SFS_ENT_NAME),
                       strlen((const char *)(e + SFS_ENT_NAME)) + 1u);
                return 0;
            }
        }
        cur = rd32(pg, SFS_DIR_NEXT_OFF);
    }
    return -1;
}

static int sfs_format_cwd(char *buf, unsigned int cap)
{
    char names[SFS_MAX_DEPTH][SFS_NAME_LEN];
    unsigned int n = 0, cur = sfs_cwd, guard = 0, i;
    if (!buf || cap == 0)
        return -1;
    buf[0] = '\0';
    if (cur == 0 || cur == sfs_dir_head) {
        sfs_append(buf, cap, "Stars");
        return 0;
    }
    while (cur != sfs_dir_head && n < SFS_MAX_DEPTH) {
        unsigned char pg[SFS_BLOCK];
        unsigned int parent;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        parent = rd32(pg, SFS_DIR_PARENT_OFF);
        if (parent == 0 || parent == cur)
            return -1;
        if (sfs_find_folder_by_head(parent, cur, names[n]) != 0)
            return -1;
        n++;
        cur = parent;
    }
    if (cur != sfs_dir_head)
        return -1;
    sfs_append(buf, cap, "Stars");
    for (i = n; i > 0; i--) {
        sfs_append(buf, cap, "/");
        sfs_append(buf, cap, names[i - 1u]);
    }
    return 0;
}

int sfs_path(char *buf, unsigned int cap)
{
    if (!buf || cap == 0)
        return -1;
    if (sfs_format_cwd(buf, cap) != 0) {
        buf[0] = '\0';
        sfs_append(buf, cap, "Stars");
    }
    return 0;
}

int sfs_info(char *buf, unsigned int cap)
{
    unsigned int files = 0, folders = 0;
    if (!buf || cap == 0 || sfs_mount() != 0)
        return -1;
    buf[0] = '\0';
    if (sfs_count_tree(sfs_dir_head, &files, &folders, 0) != 0)
        return -1;
    sfs_append(buf, cap, "sfs: LBA ");
    sfs_append_uint(buf, cap, SFS_VOLUME_LBA);
    sfs_append(buf, cap, ", ");
    sfs_append_uint(buf, cap, sfs_total);
    sfs_append(buf, cap, " sectors\n");
    sfs_append_uint(buf, cap, sfs_free);
    sfs_append(buf, cap, " free, ");
    sfs_append_uint(buf, cap, files);
    sfs_append(buf, cap, " files, ");
    sfs_append_uint(buf, cap, folders);
    sfs_append(buf, cap, " folders, gen ");
    sfs_append_uint(buf, cap, sfs_generation);
    sfs_append(buf, cap, "\n");
    return 0;
}

int sfs_list(char *buf, unsigned int cap)
{
    unsigned int cur = sfs_cwd, guard = 0, shown = 0;
    unsigned char pg[SFS_BLOCK];
    unsigned int i;

    if (!buf || cap == 0 || sfs_mount() != 0 || sfs_cwd == 0)
        return -1;
    buf[0] = '\0';
    {
        char path[96];
        if (sfs_format_cwd(path, sizeof(path)) != 0)
            return -1;
        sfs_append(buf, cap, "sfs: ");
        sfs_append(buf, cap, path);
        sfs_append(buf, cap, "\n");
    }
    while (cur) {
        unsigned int count;
        if (++guard > sfs_total)
            return -1;
        if (sfs_dir_read(cur, pg) != 0)
            return -1;
        count = rd16(pg, SFS_DIR_COUNT_OFF);
        for (i = 0; i < count; i++) {
            unsigned char *e = sfs_dir_entry(pg, i);
            unsigned int name_len, flags;
            if (e[SFS_ENT_NAME] == 0)
                continue;
            if (shown >= 32) {
                sfs_append(buf, cap, "...\n");
                return 0;
            }
            flags = rd16(e, SFS_ENT_FLAGS);
            sfs_append(buf, cap, (const char *)(e + SFS_ENT_NAME));
            name_len = (unsigned int)strlen((const char *)(e + SFS_ENT_NAME));
            while (name_len < 18) {
                sfs_append(buf, cap, " ");
                name_len++;
            }
            if (flags == SFS_ENT_FOLDER) {
                sfs_append(buf, cap, "<folder>\n");
            } else if (flags == SFS_ENT_FILE) {
                sfs_append_uint(buf, cap, rd32(e, SFS_ENT_SIZE));
                sfs_append(buf, cap, " bytes\n");
            } else {
                return -1;
            }
            shown++;
        }
        cur = rd32(pg, SFS_DIR_NEXT_OFF);
    }
    if (shown == 0)
        sfs_append(buf, cap, "(empty)\n");
    return 0;
}

int sfs_test(char *buf, unsigned int cap)
{
    const char *fname = "sfs.check";
    const char *dname = "sfs.check.dir";
    sfs_entry_t e;
    unsigned int before = 0, size = 0, saved_cwd, i;
    int ok = 1;

    if (!buf || cap == 0 || sfs_mount() != 0)
        return -1;
    saved_cwd = sfs_cwd;
    if (sfs_dir_lookup(sfs_cwd, fname, &e) == 0 &&
        sfs_delete_item(fname, SFS_DELETE_FILE) != 0)
        ok = 0;
    if (sfs_dir_lookup(sfs_cwd, dname, &e) == 0 &&
        sfs_delete_item(dname, SFS_DELETE_FOLDER) != 0)
        ok = 0;
    before = sfs_free;

    for (i = 0; i < 2048u; i++)
        sfs_filebuf[i] = (unsigned char)((i * 13u) + (i >> 3));
    if (ok && sfs_write_file(fname, sfs_filebuf, 2048u) != 0)
        ok = 0;
    if (ok) {
        memset(sfs_filebuf, 0, 2048u);
        if (sfs_read_file(fname, sfs_filebuf, 2048u, &size) != 0 ||
            size != 2048u) {
            ok = 0;
        } else {
            for (i = 0; i < 2048u; i++) {
                if (sfs_filebuf[i] != (unsigned char)((i * 13u) + (i >> 3))) {
                    ok = 0;
                    break;
                }
            }
        }
    }
    if (ok && sfs_delete_item(fname, SFS_DELETE_FILE) != 0)
        ok = 0;

    if (ok && sfs_create_folder(dname) != 0)
        ok = 0;
    if (ok && sfs_goto_folder(dname) != 0)
        ok = 0;
    if (ok && sfs_write_file(fname, sfs_filebuf, 2048u) != 0)
        ok = 0;
    if (ok) {
        memset(sfs_filebuf, 0, 2048u);
        if (sfs_read_file(fname, sfs_filebuf, 2048u, &size) != 0 ||
            size != 2048u) {
            ok = 0;
        } else {
            for (i = 0; i < 2048u; i++) {
                if (sfs_filebuf[i] != (unsigned char)((i * 13u) + (i >> 3))) {
                    ok = 0;
                    break;
                }
            }
        }
    }
    if (ok && sfs_delete_item(fname, SFS_DELETE_FILE) != 0)
        ok = 0;
    if (ok && sfs_goto_folder("..") != 0)
        ok = 0;
    if (ok && sfs_delete_item(dname, SFS_DELETE_FOLDER) != 0)
        ok = 0;
    if (sfs_free != before)
        ok = 0;
    sfs_cwd = saved_cwd;

    buf[0] = '\0';
    sfs_append(buf, cap, ok ? "sfs: audit OK, 2048 bytes, " : "sfs: audit FAIL, ");
    sfs_append_uint(buf, cap, sfs_free);
    sfs_append(buf, cap, " free sectors\n");
    return ok ? 0 : -1;
}

/* ---- Shell and subsystem dispatch ---- */

static void sfs_print(const char *s)
{
    ssm_call("output", OUTPUT_CMD_PRINT, (void *)s);
}

static void sfs_split(char *rest, char **cmd, char **arg1, char **arg2)
{
    char *p = rest, *q;
    while (*p == ' ' || *p == '\t')
        p++;
    *cmd = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (*p)
        *p++ = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    *arg1 = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (*p)
        *p++ = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    *arg2 = p;
    q = p;
    while (*q)
        q++;
    while (q > p && (q[-1] == ' ' || q[-1] == '\t'))
        *--q = '\0';
}

static char *sfs_next_token(char **p)
{
    char *s = *p, *q;
    while (*s == ' ' || *s == '\t')
        s++;
    q = s;
    while (*q && *q != ' ' && *q != '\t')
        q++;
    if (*q)
        *q++ = '\0';
    while (*q == ' ' || *q == '\t')
        q++;
    *p = q;
    return s;
}

static void sfs_shell(char *rest)
{
    char buf[512];
    char *cmd, *arg1, *arg2;
    sfs_split(rest, &cmd, &arg1, &arg2);

    if (strcasecmp(cmd, "guide") == 0 || *cmd == '\0') {
        sfs_print("sfs format                  format a fresh SFS volume\n"
                  "sfs list                    list the current folder\n"
                  "sfs read <file>             print a file\n"
                  "sfs create folder <name>    create a folder\n"
                  "sfs write <file> <text>     create or replace a text file\n"
                  "sfs delete <folder|file>    delete a folder or file\n"
                  "sfs goto <folder|..|Stars> enter a folder (Stars = root)\n");
        return;
    }
    if (strcasecmp(cmd, "format") == 0) {
        if (sfs_format() != 0) {
            sfs_print("sfs: format failed\n");
            return;
        }
        if (sfs_info(buf, sizeof(buf)) == 0)
            sfs_print(buf);
        return;
    }
    if (strcasecmp(cmd, "list") == 0) {
        if (sfs_list(buf, sizeof(buf)) != 0)
            sfs_print("sfs: not formatted or I/O error\n");
        else
            sfs_print(buf);
        return;
    }
    if (strcasecmp(cmd, "read") == 0) {
        unsigned int size = 0;
        char *target = arg1;
        if (strcasecmp(arg1, "file") == 0 && *arg2 != '\0')
            target = sfs_next_token(&arg2);
        if (sfs_read_file(target, sfs_filebuf, SFS_MAX_FILE_BYTES, &size) != 0) {
            sfs_print("sfs: read failed\n");
            return;
        }
        sfs_filebuf[size] = '\0';
        sfs_print((const char *)sfs_filebuf);
        sfs_print("\n");
        return;
    }
    if (strcasecmp(cmd, "create") == 0) {
        char *target;
        if (strcasecmp(arg1, "folder") != 0) {
            sfs_print("sfs: use create folder <name>\n");
            return;
        }
        target = sfs_next_token(&arg2);
        if (!sfs_valid_name(target) || *arg2 != '\0') {
            sfs_print("sfs: invalid folder name\n");
            return;
        }
        if (strcasecmp(target, "Stars") == 0) {
            sfs_print("sfs: Stars is reserved for the root folder\n");
            return;
        }
        if (sfs_create_folder(target) != 0)
            sfs_print("sfs: create folder failed\n");
        else
            sfs_print("sfs: folder created\n");
        return;
    }
    if (strcasecmp(cmd, "write") == 0) {
        char *target = arg1, *text = arg2;
        if (strcasecmp(arg1, "file") == 0 && *arg2 != '\0') {
            target = sfs_next_token(&text);
            if (!sfs_valid_name(target)) {
                sfs_print("sfs: invalid file name\n");
                return;
            }
        } else if (!sfs_valid_name(target)) {
            sfs_print("sfs: invalid file name\n");
            return;
        }
        if (sfs_write_file(target, (const unsigned char *)text,
                           (unsigned int)strlen(text)) != 0)
            sfs_print("sfs: write failed\n");
        else
            sfs_print("sfs: written\n");
        return;
    }
    if (strcasecmp(cmd, "delete") == 0) {
        char *target = arg1;
        int expected = SFS_DELETE_ANY;
        if ((strcasecmp(arg1, "folder") == 0 ||
             strcasecmp(arg1, "file") == 0) && *arg2 != '\0') {
            expected = strcasecmp(arg1, "folder") == 0 ?
                       SFS_DELETE_FOLDER : SFS_DELETE_FILE;
            target = sfs_next_token(&arg2);
            if (*arg2 != '\0') {
                sfs_print("sfs: invalid delete target\n");
                return;
            }
        }
        if (sfs_delete_item(target, expected) != 0)
            sfs_print("sfs: delete failed\n");
        else
            sfs_print("sfs: deleted\n");
        return;
    }
    if (strcasecmp(cmd, "goto") == 0) {
        char *target = arg1;
        if (strcasecmp(arg1, "folder") == 0 && *arg2 != '\0') {
            target = sfs_next_token(&arg2);
            if (*arg2 != '\0') {
                sfs_print("sfs: invalid folder name\n");
                return;
            }
        }
        if (sfs_goto_folder(target) != 0) {
            sfs_print("sfs: goto failed\n");
            return;
        }
        if (sfs_list(buf, sizeof(buf)) == 0)
            sfs_print(buf);
        return;
    }
    if (strcasecmp(cmd, "audit") == 0) {
        if (sfs_test(buf, sizeof(buf)) != 0)
            sfs_print("sfs: not formatted or audit failed\n");
        else
            sfs_print(buf);
        return;
    }
    sfs_print("ERR: unknown sfs command, try sfs guide\n");
}

static int sfs_dispatch(int cmd, void *arg)
{
    if (cmd == SFS_CMD_INIT) {
        sfs_mount();
        return SS_OK;
    }
    if (cmd == SFS_CMD_SHELL) {
        if (!arg)
            return SS_ERR_BAD_ARG;
        sfs_shell((char *)arg);
        return SS_OK;
    }
    if (cmd == SFS_CMD_FORMAT)
        return sfs_format() == 0 ? SS_OK : SS_ERR_BAD_ARG;
    if (cmd == SFS_CMD_LIST) {
        char buf[256];
        return sfs_list(buf, sizeof(buf)) == 0 ? SS_OK : SS_ERR_BAD_ARG;
    }
    if (cmd == SFS_CMD_READ) {
        unsigned int size = 0;
        if (!arg)
            return SS_ERR_BAD_ARG;
        return sfs_read_file((const char *)arg, sfs_filebuf,
                             SFS_MAX_FILE_BYTES, &size) == 0 ?
               SS_OK : SS_ERR_BAD_ARG;
    }
    if (cmd == SFS_CMD_CREATE_FOLDER)
        return arg && sfs_create_folder((const char *)arg) == 0 ?
               SS_OK : SS_ERR_BAD_ARG;
    if (cmd == SFS_CMD_GOTO)
        return arg && sfs_goto_folder((const char *)arg) == 0 ?
               SS_OK : SS_ERR_BAD_ARG;
    if (cmd == SFS_CMD_DELETE)
        return arg && sfs_delete_item((const char *)arg, SFS_DELETE_ANY) == 0 ?
               SS_OK : SS_ERR_BAD_ARG;
    if (cmd == SFS_CMD_AUDIT) {
        char buf[128];
        return sfs_test(buf, sizeof(buf)) == 0 ? SS_OK : SS_ERR_BAD_ARG;
    }
    return SS_ERR_BAD_CMD;
}

const subsystem_t sfs_subsystem = { "sfs", sfs_dispatch };
