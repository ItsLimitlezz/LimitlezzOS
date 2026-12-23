#ifndef LZ_SIM_FS_H
#define LZ_SIM_FS_H

#include <stddef.h>

void sim_reset_dir(const char *path);
int  sim_card_read(int fd, void *b, size_t n);     /* read() for card_copy.c */

#endif
