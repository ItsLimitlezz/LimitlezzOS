/* Packets that need public-key work, see keys.cpp */
#pragma once
#include "board.h"

void keys_start(void);
void keys_which(int with_task);                 /* the next run is with the key task / without it */
void keys_plan(int networks, ns_t end);         /* 1 = Meshtastic, 2 = MeshCore, 3 = both */
void keys_run(ns_t now);                        /* in every pass of the main loop */
bool keys_full(void);                           /* so many packets wait that the loop may take its time */
void keys_finish(ns_t worst_call);
bool keys_judge(void);
void keys_text(uint32_t from, const char *text);
void board_keys(int ms);                        /* so long it takes */
void keys_log(const char *fmt, ...);
void held_plan(void);                           /* our name and keys are on a card that fails, until later */
void held_run(ns_t now);
bool held_judge(void);

/* All kinds of MeshCore packets we send, with path IDs of 1, 2 and 3 bytes */
void paths_plan(void);
void paths_run(ns_t now);                       /* in every pass of the main loop */
bool paths_finish(void);

/* Our position, see place.cpp */
void place_run(ns_t now);                       /* in every pass of the main loop */
bool place_judge(void);

/* Our packets, repeated by neighbours or not, see echo.cpp */
void echo_run(int networks, ns_t now);          /* in every pass of the main loop; 1 = Meshtastic, 2 = MeshCore, 3 = both */
int  echo_by(uint32_t id);                       /* so many neighbours repeated packet `id` */
void echo_shown(const char *text, uint32_t id); /* the chat shows this message of ours, sent as packet `id` */
void echo_alarm(const char *line);              /* a line in the error log */
bool echo_finish(void);
