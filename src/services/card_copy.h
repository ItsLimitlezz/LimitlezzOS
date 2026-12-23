/* card_copy: a computer reads the SD card over USB (scripts/tdeck_backup.py), next
 * to the screen mirror. Files are only ever opened for reading.
 *
 * Host -> device, a '@' line like the mirror's (no echo, the screen may sleep):
 *   @sd <id> ls <folder>                    "" is the card itself
 *   @sd <id> get <offset> <blocks> <file>   up to <blocks> pieces of 4 KB
 * Device -> host, every line starts with 0x1E "B <id> ":
 *   s <size> <date> <path>                  what was understood; the file as it is now
 *   l <size> <date> <name>  or  d ...       a file or a folder in the folder
 *   b <offset> <length> <crc32> <data>      a piece of the file
 *   z <size or entries> <date>              the end, and the file as it is now
 *   e <reason>                              the end: it did not work
 * One line per pass of the main loop. A new request replaces the one before.
 *
 * <data> has 7 bits in each byte, and the top bit set. The card holds private
 * messages and keys, and the mirror records what it receives: like this it can tell
 * even a torn line (port closed, buffer full) from text and leave it out.
 */
#ifndef LZ_CARD_COPY_H
#define LZ_CARD_COPY_H

#include "debug_mirror.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_CARD_LINE 320                                /* longest '@' line, with the path */

bool lz_card_line(const char *line, const lz_mirror_io_t *io);   /* false = not for us */
void lz_card_poll(const lz_mirror_io_t *io);            /* main loop */
bool lz_card_ui_locked(bool again);                     /* src/ui/ui_mirror.c: a PIN is set and
                                                         * the lock screen is up; again = look for the PIN */

#ifdef __cplusplus
}
#endif
#endif
