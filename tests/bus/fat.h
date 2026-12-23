#pragma once
/* the SD library's neighbours; mounting reads the first sector and that is all */
typedef unsigned char BYTE; typedef unsigned short WORD; typedef uint32_t DWORD; typedef unsigned UINT;
typedef BYTE DSTATUS; typedef enum { RES_OK, RES_ERROR, RES_WRPRT, RES_NOTRDY, RES_PARERR } DRESULT;
typedef enum { FR_OK, FR_DISK_ERR } FRESULT; typedef struct { int d; } FATFS;
enum { STA_NOINIT = 1, STA_NODISK = 2, STA_PROTECT = 4, CTRL_SYNC = 0, GET_SECTOR_COUNT, GET_SECTOR_SIZE, GET_BLOCK_SIZE, FF_VOLUMES = 2, FF_MAX_SS = 512, FM_ANY = 7 };
typedef struct {
    DSTATUS (*init)(unsigned char); DSTATUS (*status)(unsigned char); DRESULT (*read)(unsigned char, unsigned char *, uint32_t, unsigned);
    DRESULT (*write)(unsigned char, const unsigned char *, uint32_t, unsigned); DRESULT (*ioctl)(unsigned char, unsigned char, void *);
} ff_diskio_impl_t;
esp_err_t ff_diskio_get_drive(BYTE *p);
void ff_diskio_register(BYTE p, const ff_diskio_impl_t *d);
esp_err_t esp_vfs_fat_register(const char *path, const char *drv, size_t files, FATFS **fs);
esp_err_t esp_vfs_fat_unregister_path(const char *path);
FRESULT f_mount(FATFS *fs, const char *drv, BYTE now);
FRESULT f_mkfs(const char *drv, BYTE opt, DWORD au, void *work, UINT n);
