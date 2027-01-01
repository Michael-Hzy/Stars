/* Stars SFS: original Star File System layout and command contract. */
#ifndef STARS_SFS_H
#define STARS_SFS_H

#include "sub_system_manager.h"

/* Boot-image map on the boot medium:
 *   LBA 0                boot sector
 *   LBA 1..256           stage2 load window (boot.asm loads 256 sectors)
 *   LBA 257..1023        boot animation image plus slack
 *   LBA 1024..end-257    SFS volume (capacity capped for the in-RAM sector map)
 *   last 256 sectors     automatic swap area
 *
 * SFS is deliberately independent of FAT, ext, ISO9660 and Unix inodes.
 * Its original on-disk objects are:
 *   - two Beacon sectors (generation-stamped superblocks)
 *   - one or more Sector Map sectors (raw allocation bitmap)
 *   - Directory Pages (12 fixed records each, chained by relative sector)
 *     with file and folder records, parent links and nested directory chains
 *   - Trail Pages (extent runs chained by relative sector)
 */
#define SFS_VOLUME_LBA         1024u
#define SFS_MAX_VOLUME_SECTORS 65536u
#define SFS_MAX_MAP_BYTES      (SFS_MAX_VOLUME_SECTORS / 8u)
#define SFS_NAME_LEN           24u
#define SFS_DIR_ENTRIES        12u
#define SFS_TRAIL_EXTENTS      60u
#define SFS_MAX_EXTENTS        240u
#define SFS_MAX_FILE_BYTES     65536u

enum {
    SFS_CMD_INIT = 0,
    SFS_CMD_FORMAT,
    SFS_CMD_LIST,
    SFS_CMD_READ,
    SFS_CMD_CREATE_FOLDER,
    SFS_CMD_WRITE,
    SFS_CMD_DELETE,
    SFS_CMD_GOTO,
    SFS_CMD_AUDIT,
    SFS_CMD_SHELL
};

#define SFS_DELETE_ANY         0
#define SFS_DELETE_FILE        1
#define SFS_DELETE_FOLDER      2

int sfs_create_folder(const char *name);
int sfs_goto_folder(const char *name);
int sfs_delete_item(const char *name, int expected);
int sfs_path(char *buf, unsigned int cap);

extern const subsystem_t sfs_subsystem;

#endif
