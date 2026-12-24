#ifndef LZ_SIM_FS_H
#define LZ_SIM_FS_H

#include <stddef.h>
#include <stdint.h>

void sim_reset_dir(const char *path);
void sim_mkdirs(const char *path);                          /* main_sim.c */
int  sim_read_file(const char *path, uint8_t *buf, int cap);  /* -1 = no such file */
int  sim_card_read(int fd, void *b, size_t n);     /* read() for card_copy.c */

#endif
