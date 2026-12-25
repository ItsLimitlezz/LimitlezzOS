/**
 * The part of store.c the App Store installer works with: folders of installed
 * apps, staging, and swapping a finished package in.
 */
#ifndef LZ_APPSTORE_STORE_H
#define LZ_APPSTORE_STORE_H

#include "mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

void lz_store_init(const char *datadir);
void lz_store_apps_changed(void);
int  lz_store_scan_apps(lz_local_app_t *out, int cap);
void lz_store_set_breathe(void (*fn)(void));      /* called between two card operations */
int  lz_store_apps_dir(char *out, int cap);       /* 0 = no card since the start, -1 = it fails */
bool lz_store_data_file(const char *name, char *out, int cap);
bool lz_store_safe_app_id(const char *id);
bool lz_store_api_supported(const char *version);
uint16_t lz_store_permission_bit(const char *name);
bool lz_store_prepare_app_install(const char *id, char *staging_path, int staging_cap,
                                  char *live_path, int live_cap, char *err, int err_cap);
/* 0 = not a usable package, -1 = it cannot be read */
int  lz_store_staged_app(const char *id, lz_local_app_t *app, char *err, int err_cap);
/* `from` is noted for the app; NULL leaves what is noted alone */
bool lz_store_promote_app_install(const char *id, const lz_app_origin_t *from, char *err, int err_cap);
/* Is there an app with this id, or data that one left behind, and from whom? -1 = the
 * card does not say. UI task. */
int  lz_store_app_owner(const char *id, lz_app_origin_t *from);
/* Data that removed apps left behind. UI task. */
int  lz_store_kept_data(lz_kept_data_t *out, int cap);
bool lz_store_delete_kept_data(const char *id, char *err, int err_cap);
bool lz_store_discard_app_install(const char *id, char *err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif
