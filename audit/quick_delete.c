/* Replay the open/read/unlink/read sequence on a RAM disk with ESP-IDF FatFS.
 * See quick-delete.md for the host build. No physical device is accessed. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"

enum { SECTORS = 32768, SECTOR_BYTES = 512, CLUSTER_BYTES = 4096 };
static BYTE disk[SECTORS * SECTOR_BYTES];
PARTITION VolToPart[FF_VOLUMES] = {{0, 0}};

/* Calls are interleaved on one thread. Check that FatFS releases its volume
 * and system locks between calls, including when an operation fails. */
static int locked[FF_VOLUMES + 1];
void *ff_memalloc(UINT size) { return malloc(size); }
void ff_memfree(void *ptr) { free(ptr); }
int ff_mutex_create(int i) { (void)i; return 1; }
void ff_mutex_delete(int i) { assert(!locked[i]); }
int ff_mutex_take(int i) { assert(!locked[i]); locked[i] = 1; return 1; }
void ff_mutex_give(int i) { assert(locked[i]); locked[i] = 0; }
DWORD get_fattime(void) { return (46UL << 25) | (1 << 21) | (1 << 16); }

DSTATUS disk_initialize(BYTE drive) { assert(drive == 0); return 0; }
DSTATUS disk_status(BYTE drive) { assert(drive == 0); return 0; }

DRESULT disk_read(BYTE drive, BYTE *buf, LBA_t sector, UINT count)
{
    assert(drive == 0 && sector < SECTORS && count <= SECTORS - sector);
    memcpy(buf, disk + sector * SECTOR_BYTES, count * SECTOR_BYTES);
    return RES_OK;
}

DRESULT disk_write(BYTE drive, const BYTE *buf, LBA_t sector, UINT count)
{
    assert(drive == 0 && sector < SECTORS && count <= SECTORS - sector);
    memcpy(disk + sector * SECTOR_BYTES, buf, count * SECTOR_BYTES);
    return RES_OK;
}

DRESULT disk_ioctl(BYTE drive, BYTE cmd, void *ptr)
{
    assert(drive == 0);
    switch (cmd) {
    case GET_SECTOR_COUNT: *(LBA_t *)ptr = SECTORS; return RES_OK;
    case GET_BLOCK_SIZE:   *(DWORD *)ptr = 1; return RES_OK;
    case GET_SECTOR_SIZE:  *(WORD *)ptr = SECTOR_BYTES; return RES_OK;
    case CTRL_SYNC:        return RES_OK;
    default:               return RES_PARERR;
    }
}

int main(void)
{
    FATFS vol;
    FIL file;
    static BYTE data[65536];
    UINT count;
    const char *path = "0:/example.png";
    MKFS_PARM opt = { .fmt = FM_FAT | FM_SFD, .n_fat = 2, .au_size = CLUSTER_BYTES };
    assert(f_mkfs("0:", &opt, data, sizeof(data)) == FR_OK);
    assert(f_mount(&vol, "0:", 1) == FR_OK);
    assert(f_open(&file, path, FA_WRITE | FA_CREATE_NEW) == FR_OK);
    memset(data, 0x5a, sizeof(data));
    assert(f_write(&file, data, sizeof(data), &count) == FR_OK && count == sizeof(data));
    assert(f_close(&file) == FR_OK);

    assert(f_open(&file, path, FA_READ) == FR_OK);
    assert(f_read(&file, data, CLUSTER_BYTES, &count) == FR_OK && count == CLUSTER_BYTES);
    FRESULT removal = f_unlink(path);
    memset(data, 0, CLUSTER_BYTES);
    FRESULT reading = f_read(&file, data, CLUSTER_BYTES, &count);
    assert(f_close(&file) == FR_OK);
    printf("FF_FS_LOCK=%d  unlink=%d  next read=%d  bytes=%u\n",
           FF_FS_LOCK, removal, reading, count);
    if (FF_FS_LOCK) {
        assert(removal == FR_LOCKED && reading == FR_OK && count == CLUSTER_BYTES);
        for (UINT i = 0; i < count; i++) assert(data[i] == 0x5a);
        assert(f_unlink(path) == FR_OK);
        puts("Delete after close passed");
    } else {
        /* Observed on IDF 5.5.6. An unlocked open-file unlink is undefined. */
        assert(removal == FR_OK && reading == FR_INT_ERR && count == 0);
    }
    assert(f_mount(NULL, "0:", 0) == FR_OK);
    return 0;
}
