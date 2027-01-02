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

/* Somebody makes us talk, see flood.cpp */
void flood_run(ns_t now);                       /* in every pass of the main loop */
bool flood_judge(void);

/* Our packets, repeated by neighbours or not, see echo.cpp */
void echo_run(int networks, ns_t now);          /* in every pass of the main loop; 1 = Meshtastic, 2 = MeshCore, 3 = both */
int  echo_by(uint32_t id);                       /* so many neighbours repeated packet `id` */
void echo_shown(const char *text, uint32_t id); /* the chat shows this message of ours, sent as packet `id` */
void echo_alarm(const char *line);              /* a line in the error log */
bool echo_finish(void);

/* Meshtastic's presets, see presets.cpp */
bool presets_plan(void);
extern bool keys_for_presets;                    /* DMs can be encrypted there */
typedef struct { uint32_t least[4], most[4], hold, ack, overdue[3], frame, receive; } inside_waits_t;     /* relay (strong, weak), contention, backoff; message, relay, ack */
void presets_scene(int networks, ns_t end);     /* 1 = Meshtastic, 3 = both */
void presets_run(ns_t now);                     /* in every pass of the main loop */
void presets_text(const char *text);
void presets_failed(uint32_t id);
bool presets_finish(ns_t end);
