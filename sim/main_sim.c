/**
 * LimitlezzOS desktop simulator — SDL2 window at 2x scale, sharing the exact
 * UI code that runs on the T-Deck.
 *
 * Input mapping (mirrors the design prototype):
 *   Arrow keys  trackball roll (focus move)
 *   Page Up     trackball press (select)
 *   Enter       keyboard Enter (select / send)
 *   Esc         back; Backspace edits draft then back
 *   Mouse       touchscreen (tap rows, tabs, chips, back, send; drag scrolls)
 *   1 - 9       Messages: open the Nth chat
 *   a / t / k   Messages filter (All / Meshtastic / MeshCore)
 *   d / c / n / r / m   Messages tabs, compose, reply, mute
 *   ?           toggle keyboard shortcut hint badges
 *   typing      conversation composer
 *
 * Simulated-radio controls (Ctrl + key, so they don't collide with the
 * conversation composer):
 *   Ctrl+D   receive a MeshCore DM from "Limitlezz"
 *   Ctrl+P   receive a MeshCore Public-channel message
 *   Ctrl+N   a new/refreshed MeshCore node appears (real ADVERT)
 *   Ctrl+M   receive a Meshtastic LongFast broadcast
 *   Ctrl+T   receive a Meshtastic DM to us
 *   Ctrl+I   receive Meshtastic NodeInfo / Position / Telemetry (rotates)
 *   Ctrl+B   burst: one of everything (stress the inbox)
 *   Ctrl+A   toggle ambient auto-traffic on/off
 *
 * `--shots <dir> [look]` renders every screen headless and dumps BMPs
 *                (look: 0 Glass, 1 Solid, 2 Outdoor).
 * `--vcheck <dir> [look]` takes the same pictures and more, and fails if anything
 * in them is off centre in its bar, button or row, or cut off (see vcheck.c).
 * `--gallery <dir>` renders the Liquid UI component gallery in all three looks.
 * `--simtest`    runs a deterministic radio scenario and asserts the resulting
 *                inbox state (threads/decode/dedup/self-echo/ACK/TDM), then
 *                exits non-zero on any failure. CI regression value.
 * `--selftest`   runs the codec round-trip tests, then the UI in-place update tests
 *                (sim/focus_test.c); `--focustest` runs only the latter,
 *                `--scrolltest` only the scroll compositor's (sim/scroll_test.c),
 *                `--newstest` only what comes in by radio (sim/news_test.c),
 *                `--apptest` only the app runtime (sim/app_rt_test.c). With LZ_CARD_ONLY=1
 *                in the environment: only what a failing card does to it and to the store.
 * `--appshots <dir>` screenshots of the scripted sample apps.
 * `--ota check|install`  software update without a window, for tests/test_ota.py.
 * `--store ...`, `--storeui`, `--storeplay ...`  App Store without a window, for tests/test_appstore.py.
 * scripts/draw_count.sh builds and runs a variant that counts what is drawn.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include "ui/lq/lz_emoji.h"
#include "ui/ui_debug.h"
#include "services/app_permissions.h"
#include "services/mt_channels.h"
#include "services/mesh.h"
#include "services/feedback.h"
#include "services/power_policy.h"
#include "services/emergency_guard.h"
#include "services/app_rt.h"
#include "services/appstore.h"
#include "services/ota.h"
#include "services/ota_boot.h"
#include "services/debug_trace.h"
#include "services/card_copy.h"
#include "services/debug_mirror.h"
#include "services/disp_phase.h"
#include "services/touch_queue.h"
#include <math.h>
#include "services/mtproto.h"
#include "services/mcproto.h"
#include "services/mc_x25519.h"
#include "sim_fs.h"
#include "card_fault.h"
#include "sd_write.h"
#include "sd_speed.h"
#include "sim_radio.h"
#include "ui/pix/lz_pix.h"
#include "ui/perf/lz_perf.h"
#include <SDL.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#include <sys/resource.h>
#endif
#endif

#define SCALE 2

static lv_color_t fb[LZ_W * LZ_H];           /* full-frame shadow buffer */
static lv_color_t draw_buf_mem[LZ_W * 60];
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;

/* scroll_test.c sets this clock itself (us; 0 = the real one), so every run
 * composes the same frames; g_clock_ahead: how far it went in front */
uint64_t sim_clock_us;
bool sim_wire_free;                   /* sending takes no time on that clock */
bool sim_sender = true;               /* the display has a task of its own, in step with the panel (disp_send.h) */
/* and what the T-Deck needs for it: composing a pixel, drawing 8 new lines of a
 * list, giving the panel another window. 0 = no time at all */
uint32_t sim_px_ns, sim_row_us, sim_piece_us;
void sim_cost(int px, int rows) { if(sim_clock_us) sim_clock_us += (uint64_t)px * sim_px_ns / 1000 + (uint64_t)rows * sim_row_us; }
static uint32_t g_clock_ahead;
static uint32_t g_tick_skip;        /* tests: time passed without waiting */
void sim_skip_ms(uint32_t ms) { g_tick_skip += ms; }
#ifdef LZ_DRAW_COUNT
extern uint32_t draw_count_now;
void draw_count_ctx_init(lv_disp_drv_t *drv, lv_draw_ctx_t *d);
void draw_count_flush(const lv_area_t *a);
void draw_count_frame(lv_disp_drv_t *d, uint32_t ms, uint32_t px);
int  draw_count_run(const lv_color_t *fb);
uint32_t lz_tick_ms(void) { return draw_count_now ? draw_count_now : SDL_GetTicks() + g_tick_skip; }
#else
static uint32_t g_shot_ms;            /* --shots: the clock moves only in pump(), so two runs draw the same */
void sim_pass(uint32_t ms)            /* tests: so much time goes by */
{
    if(g_shot_ms) g_shot_ms += ms; else g_tick_skip += ms;
    lz_svc_loop();
}
uint32_t lz_tick_ms(void) { return sim_clock_us ? (uint32_t)(sim_clock_us / 1000) : g_shot_ms ? g_shot_ms : SDL_GetTicks() + g_clock_ahead + g_tick_skip; }
#endif
void sim_clock_set(bool own)
{
    uint32_t now = lz_tick_ms();
    sim_clock_us = own ? (uint64_t)now * 1000 : 0;
    if(!own) g_clock_ahead = now - SDL_GetTicks() - g_tick_skip;
}

int sim_read_file(const char *path, uint8_t *buf, int cap)
{
    FILE *f = fopen(path, "rb");
    if(!f) return -1;
    int n = (int)fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

/* --device: the simulator behaves like a T-Deck on a USB port, with stdin and
 * stdout as the serial line (scripts/tdeck_mirror.py --sim talks to it) */
static bool g_device;
static bool dev_write(const char *b, size_t n) { return fwrite(b, 1, n, stdout) == n && fflush(stdout) == 0; }
static void dev_sink(const char *line) { printf("%s\n", line); fflush(stdout); }

#define DEV_QUEUE 32
static char       dev_q[DEV_QUEUE][LZ_CARD_LINE];
static int        dev_head, dev_count;
static bool       dev_eof;
static SDL_mutex *dev_mx;

static int dev_reader(void *arg)
{
    char line[LZ_CARD_LINE];
    (void)arg;
    while(fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        for(bool done = false; !done; ) {
            SDL_LockMutex(dev_mx);
            if(dev_count < DEV_QUEUE) {
                memcpy(dev_q[(dev_head + dev_count++) % DEV_QUEUE], line, sizeof line);
                done = true;
            }
            SDL_UnlockMutex(dev_mx);
            if(!done) SDL_Delay(1);
        }
    }
    SDL_LockMutex(dev_mx); dev_eof = true; SDL_UnlockMutex(dev_mx);
    return 0;
}

/* handle queued input lines; false once the host closed the pipe */
static bool dev_poll(void)
{
    for(;;) {
        char line[LZ_CARD_LINE];
        SDL_LockMutex(dev_mx);
        bool have = dev_count > 0, eof = dev_eof;
        if(have) { memcpy(line, dev_q[dev_head], sizeof line); dev_head = (dev_head + 1) % DEV_QUEUE; dev_count--; }
        SDL_UnlockMutex(dev_mx);
        if(!have) return !eof;
        if(line[0] == '@') lz_mirror_line(line);
        else if(!strncmp(line, "dbg", 3) && (line[3] == 0 || line[3] == ' ')) lz_dbg_command(line[3] ? line + 4 : "");
        else if(lz_sc_command(line)) { }
        else if(line[0]) { printf("[--] the simulator only knows 'dbg', 'scroll' and 'scrolltest' commands\n"); fflush(stdout); }
    }
}

static void dbg_stderr_sink(const char *line) { fprintf(stderr, "%s\n", line); }

/* sim_reset_dir() lives in sim_fs.c (recursive, Windows-safe) — included via sim_fs.h */

void sim_mkdirs(const char *path)
{
    char cmd[256];
#ifdef _WIN32
    snprintf(cmd, sizeof cmd, "if not exist \"%s\" mkdir \"%s\"", path, path);
#else
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", path);
#endif
    system(cmd);
}

static void sim_write_bytes(const char *path, int bytes)
{
    FILE *f = fopen(path, "wb");
    if(!f) return;
    for(int i = 0; i < bytes; i++) fputc('x', f);
    fclose(f);
}

static void sim_fwrite_repeat(FILE *f, char c, int bytes)
{
    if(!f) return;
    for(int i = 0; i < bytes; i++) fputc(c, f);
}

static void sim_write_local_app(const char *datadir, const char *slug,
                                const char *id, const char *name,
                                const char *entry_name, const char *icon,
                                int hue, const char *summary,
                                const char *permissions_json)
{
    char dir[160], path[192];
    snprintf(dir, sizeof dir, "%s/apps/%s", datadir, slug);
    sim_mkdirs(dir);

    snprintf(path, sizeof path, "%s/manifest.json", dir);
    FILE *mf = fopen(path, "wb");
    if(mf) {
        fprintf(mf, "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"0.1.0\","
                    "\"author\":\"Limitless\",\"entry\":\"%s\",\"icon\":\"%s\","
                    "\"hue\":%d,\"api_version\":\"0.1\",\"permissions\":%s,"
                    "\"summary\":\"%s\"}",
                id, name, entry_name, icon, hue, permissions_json, summary);
        fclose(mf);
    }

    snprintf(path, sizeof path, "%s/%s", dir, entry_name);
    FILE *entry = fopen(path, "wb");
    if(entry) {
        bool has_storage = strstr(permissions_json, "\"storage\"") != NULL;
        bool has_time = strstr(permissions_json, "\"system_time\"") != NULL;
        bool has_battery = strstr(permissions_json, "\"battery\"") != NULL;
        fprintf(entry, "-- title: %s\n"
                       "-- status: %s\n"
                       "-- body: %s\n",
                name,
                has_time ? "SDK 0.1 foreground sandbox at {time}"
                         : "SDK 0.1 foreground sandbox",
                summary);
        if(has_time) fprintf(entry, "-- body: Local time {time}\n");
        if(has_battery) fprintf(entry, "-- body: Device battery {battery}\n");
        fprintf(entry, "-- action: Refresh | %s | %s%s\n"
                       "return true\n",
                has_storage ? (has_time ? "SDK action {time} #{count}" : "SDK action #{count}")
                            : (has_time ? "SDK action {time}" : "SDK action handled"),
                name,
                has_storage ? " refresh count: {count} stored in scoped app data. | counter:refreshes"
                            : " refreshed from a bounded foreground action.");
        fclose(entry);
    }
}

static void sim_write_install_app(const char *dir, const char *id,
                                  const char *name, const char *version)
{
    char path[192];
    sim_mkdirs(dir);
    snprintf(path, sizeof path, "%s/manifest.json", dir);
    FILE *mf = fopen(path, "wb");
    if(mf) {
        fprintf(mf, "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\","
                    "\"author\":\"Limitless\",\"entry\":\"main.lua\","
                    "\"icon\":\"package\",\"hue\":84,\"api_version\":\"0.1\","
                    "\"permissions\":[\"display\"],"
                    "\"summary\":\"Install pipeline test\"}",
                id, name, version);
        fclose(mf);
    }

    snprintf(path, sizeof path, "%s/main.lua", dir);
    FILE *entry = fopen(path, "wb");
    if(entry) {
        fprintf(entry, "-- title: %s\n-- body: Install pipeline test\nreturn true\n", name);
        fclose(entry);
    }
}

static void sim_seed_local_app(const char *datadir)
{
    char dir[160], path[192];
    sim_write_local_app(datadir, "weather", "weather.mesh", "Weather Mesh",
                        "main.lua", "weather", 48, "Local weather dashboard",
                        "[\"display\",\"input\",\"storage\",\"mesh_read\",\"system_time\",\"battery\"]");
    sim_write_local_app(datadir, "notes", "notes.local", "Field Notes",
                        "main.lua", "note", 175, "Scratchpad for field work",
                        "[\"display\",\"input\",\"storage\"]");
    sim_write_local_app(datadir, "scope", "scope.local", "Signal Scope",
                        "main.lua", "terminal", 210, "Packet and RSSI viewer",
                        "[\"display\",\"input\",\"mesh_read\",\"system_time\",\"battery\"]");
    sim_write_local_app(datadir, "maps", "maps.local", "Offline Maps",
                        "main.lua", "map", 110, "Local map shell",
                        "[\"display\",\"input\",\"storage\"]");

    snprintf(dir, sizeof dir, "%s/apps/badperm", datadir);
    sim_mkdirs(dir);
    snprintf(path, sizeof path, "%s/manifest.json", dir);
    FILE *badperm = fopen(path, "wb");
    if(badperm) {
        fputs("{\"id\":\"badperm.local\",\"name\":\"Bad Perm\",\"entry\":\"main.lua\","
              "\"permissions\":[\"display\",\"raw_radio\"]}", badperm);
        fclose(badperm);
    }
    snprintf(path, sizeof path, "%s/main.lua", dir);
    FILE *bpe = fopen(path, "wb");
    if(bpe) { fputs("return true\n", bpe); fclose(bpe); }

    snprintf(dir, sizeof dir, "%s/apps/missing-entry", datadir);
    sim_mkdirs(dir);
    snprintf(path, sizeof path, "%s/manifest.json", dir);
    FILE *missing = fopen(path, "wb");
    if(missing) {
        fputs("{\"id\":\"missing.entry\",\"name\":\"Missing Entry\",\"entry\":\"missing.lua\"}", missing);
        fclose(missing);
    }
}

static void sim_seed_appfs(const char *datadir)
{
    char appfs[160];
    snprintf(appfs, sizeof appfs, "%s/appfs", datadir);
    sim_mkdirs(appfs);
    sim_write_local_app(appfs, "calculator", "calc.local", "Calculator",
                        "main.lua", "calculate", 18, "Field calculator",
                        "[\"display\",\"input\"]");
}

static bool g_headless;
/* incoming radio data → the current screen shows it (live and headless alike);
 * a rebuild pins an open conversation to the newest message */
static void on_dirty(void) { lz_ui_refresh(); }

/* mouse = touchscreen */
static int32_t m_x, m_y;
static bool m_down;

static lv_indev_t *g_mouse;
static void mouse_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    int px, py; bool down;
    if(lz_mirror_pointer(&px, &py, &down)) {          /* mouse of the mirror window */
        if(down != m_down) {
            lz_dbg_log(LZ_DBG_INPUT, "TCH ", "%s %d,%d (mirror)", down ? "press" : "release", px, py);
            lz_mirror_note_touch(down, px, py);
        }
        m_x = px; m_y = py; m_down = down;
        lz_note_activity();
    }
    data->point.x = m_x;
    data->point.y = m_y;
    data->state = m_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lz_press_aim(g_mouse, data);
}

static unsigned long flushed_px;     /* pixels redrawn, for focus_test.c */

static void flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *px)
{
    flushed_px += lv_area_get_size(area);
#ifdef LZ_DRAW_COUNT
    draw_count_flush(area);
#endif
    lz_mirror_flush(area->x1, area->y1, area->x2, area->y2, (const uint16_t *)px);
    for(int y = area->y1; y <= area->y2; y++) {
        memcpy(&fb[y * LZ_W + area->x1], px, (area->x2 - area->x1 + 1) * sizeof(lv_color_t));
        px += area->x2 - area->x1 + 1;
    }
    if(ren && lv_disp_flush_is_last(drv)) {
        SDL_UpdateTexture(tex, NULL, fb, LZ_W * sizeof(lv_color_t));
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
    }
    lv_disp_flush_ready(drv);
}

/* the scroll compositor's display: tiles stored by columns go into fb. "Busy"
 * a few times per tile, so that it also does its work between tiles; with
 * scroll_test.c's clock as long as the T-Deck's wire, 0.2 us per pixel */
static lv_color_t sc_buf[2][LZ_SC_TILE_PX];
static int sc_left;
static uint64_t sc_end, sc_free[LZ_SC_PARTS];   /* the wire is through; each part can be filled again */
static bool sc_first;
static void sc_begin(void) { sc_first = true; }
static bool sc_queued(void);
/* when a queued piece is through: 16 columns at a time, each when the panel's
 * refresh is due there, a frame one refresh after the last at the earliest */
static uint64_t sc_paced(const lz_sc_rect_t *r, int n)
{
    static uint64_t start;
    static int x0;
    uint64_t end = sc_end > sim_clock_us ? sc_end : sim_clock_us;
    if(sim_wire_free) return end;
    if(sc_first) { start = start + 16660 > sim_clock_us && start < sim_clock_us + 50000 ? start + 16660 : sim_clock_us; x0 = r[0].x; }
    sc_first = false;
    for(int i = 0, k; i < n; i = k) {
        int rows = 0;
        for(k = i; k < n && r[k].x == r[i].x; k++) rows += r[k].h;
        for(int x = 0; x < r[i].w; x += 16) {
            uint64_t due = start + (uint64_t)(r[i].x + x - x0) * 49;
            end = (end > due ? end : due) + (uint64_t)(LV_MIN(16, r[i].w - x) * rows) / 5 + (uint64_t)(k - i) * sim_piece_us;
            sim_clock_us += (uint64_t)(k - i) * sim_piece_us;        /* the same processor */
        }
    }
    return end;
}
static void sc_send(const lz_sc_rect_t *r, int n)
{
    uint64_t end = sc_end > sim_clock_us ? sc_end : sim_clock_us;
    if(sim_clock_us && sc_queued()) end = sc_paced(r, n);
    else if(sim_clock_us) {           /* the task starts each transfer itself: it waits for all but the last, the largest */
        int all = 0, big = 0;
        for(int i = 0; i < n && !sim_wire_free; i++) { all += r[i].w * r[i].h; big = LV_MAX(big, r[i].w * r[i].h); }
        sim_clock_us = end + (uint64_t)(all - big) / 5 + (uint64_t)n * sim_piece_us;
        end = sim_clock_us + (uint64_t)big / 5;
    }
    for(int i = 0; i < n; i++) {
        const lv_color_t *p = r[i].px;
        for(int x = 0; x < r[i].w; x++, p += r[i].h)        /* the mirror hears nothing of it, as on the device */
            for(int y = 0; y < r[i].h; y++) fb[(r[i].y + y) * LZ_W + r[i].x + x] = p[y];
        flushed_px += (unsigned long)(r[i].w * r[i].h);
    }
    sc_left = 3;
    sc_end = end;
    sc_free[(r[0].px - (lv_color_t *)sc_buf) / LZ_SC_PART_PX] = end;
}
unsigned long sim_flushed_px(void) { return flushed_px; }
static bool sc_queued(void)
{
    static int old = -1;
    if(old < 0) old = getenv("LZ_SC_OLD") != NULL;
    return sim_sender && !old;
}
static bool sc_busy(int part)
{
    if(!sim_clock_us) return sc_left > 0 && sc_left--;
    if(sim_clock_us >= (sc_queued() ? sc_free[part] : sc_end)) return false;
    sim_clock_us += 50;
    return true;
}
static int  sc_left_us(void) { return sim_clock_us ? (int)((int64_t)sc_end - (int64_t)sim_clock_us) - (sc_queued() ? 1500 : 0) : 2000; }
static void sc_finish(void) { if(sim_clock_us && sim_clock_us < sc_end) sim_clock_us = sc_end; }
static void sc_frame(uint32_t us, uint32_t px)
{
    (void)us; (void)px;
    if(!ren) return;
    SDL_UpdateTexture(tex, NULL, fb, LZ_W * sizeof(lv_color_t));
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);
}
static uint32_t sc_us(void) { return sim_clock_us ? (uint32_t)sim_clock_us : (uint32_t)(SDL_GetPerformanceCounter() * 1000000ull / SDL_GetPerformanceFrequency()); }
static const lz_sc_ops_t SC_OPS = { { sc_buf[0], sc_buf[1] }, sc_begin, sc_send, sc_queued, sc_busy, sc_left_us, sc_finish, sc_frame, sc_us, malloc, malloc };
static void sc_monitor(lv_disp_drv_t *d, uint32_t ms, uint32_t px)
{
    (void)d; (void)px;
    lz_sc_time(LZ_SC_T_LVGL, ms * 1000);
    lz_sc_lvgl_frame();
}
void vcheck_init(void);
void vcheck_scan(const char *shot);
void vcheck_states(void (*pump)(int), void (*shot)(const char *));
int  vcheck_report(void);
int  glyph_check(const char *shot);
static int g_no_glyph;           /* labels with characters their font does not have */
static const char *g_vcheck;     /* --vcheck: the directory for the pictures */

static void write_bmp(const char *path)
{
    lv_refr_now(NULL);          /* force a synchronous redraw into fb */
    g_no_glyph = glyph_check(strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    if(g_vcheck) vcheck_scan(strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    /* RGB565 -> 24-bit BMP */
    FILE *f = fopen(path, "wb");
    if(!f) {
        perror(path);
        exit(2);
    }
    int w = LZ_W, h = LZ_H, stride = w * 3, img = stride * h;
    unsigned char hdr[54] = { 'B', 'M' };
    *(uint32_t *)(hdr + 2) = 54 + img;
    *(uint32_t *)(hdr + 10) = 54;
    *(uint32_t *)(hdr + 14) = 40;
    *(int32_t *)(hdr + 18) = w;
    *(int32_t *)(hdr + 22) = -h;          /* top-down */
    *(uint16_t *)(hdr + 26) = 1;
    *(uint16_t *)(hdr + 28) = 24;
    *(uint32_t *)(hdr + 34) = img;
    fwrite(hdr, 1, 54, f);
    for(int y = 0; y < h; y++) {
        for(int x = 0; x < w; x++) {
            lv_color_t c = fb[y * w + x];
            unsigned char px[3] = {
                (unsigned char)((c.ch.blue << 3) | (c.ch.blue >> 2)),
                (unsigned char)((c.ch.green << 2) | (c.ch.green >> 4)),
                (unsigned char)((c.ch.red << 3) | (c.ch.red >> 2)),
            };
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

/* pump background services; rebuild when wifi status changes on its screen */
static void services_tick(void)
{
    static int last_wifi = -1;
    lz_svc_loop();
    lz_wifi_loop();
    if(!g_headless) lz_idle_tick();   /* screen-timeout / sleep-after */
    int w = lz_wifi_status();
    if(w != last_wifi) { last_wifi = w; if(S.view == LZ_V_WIFI && !S.wifi_pw_mode) lz_rebuild(); }
    lz_svc_ui_poll(m_down || lz_sc_busy() ? LZ_UI_MOVES : LZ_UI_IDLE);
}

static void pump(int ms)
{
    for(int t = 0; t < ms; t += 5) {
        services_tick();
        lv_timer_handler();
        lz_sc_run();
#ifndef LZ_DRAW_COUNT
        if(g_shot_ms) { g_shot_ms += 5; continue; }
#endif
        SDL_Delay(5);   /* advance real wall-clock so tick-based timers fire */
    }
}

static void sim_finger(int x, int y, bool down) { m_x = x; m_y = y; m_down = down; }

/* synthetic tap through the real LVGL pointer pipeline */
static void tap_at(int x, int y)
{
    m_x = x; m_y = y;
    m_down = true;
    pump(90);
    m_down = false;
    pump(150);
}

void sim_store_demo(void);                      /* appstore_test.c */
static void sim_store_wifi(bool on)
{
    lz_wifi_set_enabled(on);
    if(on) lz_wifi_connect("Festival Free", "");
    for(int i = 0; i < 200 && on && lz_wifi_status() != LZ_WIFI_CONNECTED; i++) { SDL_Delay(10); lz_wifi_loop(); }
}

static void vcheck_shot(const char *name)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s.bmp", g_vcheck, name);
    write_bmp(path);
}

/* a label that starts with this text */
static bool on_screen(const lv_obj_t *o, const char *text)
{
    if(lv_obj_has_class(o, &lv_label_class) && strncmp(lv_label_get_text(o), text, strlen(text)) == 0) return true;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if(on_screen(lv_obj_get_child(o, (int32_t)i), text)) return true;
    return false;
}

static int shots(const char *dir)
{
    sim_store_demo();
    int fails = 0;
    #define SHOT_CHECK(cond, msg) do { \
        if(cond) printf("ok  : %s\n", msg); \
        else { printf("FAIL: %s\n", msg); fails++; } } while(0)

    sim_mkdirs(dir);

    static const struct { lz_view_t v; const char *name; } SHOTS[] = {
        { LZ_V_LOCK, "01-lock" },           { LZ_V_HOME, "02-home" },
        { LZ_V_MESSAGES, "03-messages" },   { LZ_V_CONVO, "04-conversation" },
        { LZ_V_MESHTASTIC, "05-meshtastic" }, { LZ_V_MESHCORE, "06-meshcore" },
        { LZ_V_APPSTORE, "07-appstore" },   { LZ_V_CONTACTS, "08-contacts" },
        { LZ_V_CONTACT, "09-contact" },     { LZ_V_SETTINGS, "10-settings" },
        { LZ_V_SYSTEM, "11-system" },       { LZ_V_TERMINAL, "12-terminal" },
        { LZ_V_FILES, "13-files" },
        { LZ_V_CONTROL, "37-control" },
    };
    char path[512];
    sim_mkdirs(dir);

    /* onboarding shots first (fresh boot has no identity) */
    if(lz_svc_needs_onboarding()) {
        S.view = LZ_V_ONBOARD; S.ob_step = 0; S.draft[0] = 0; lz_rebuild(); pump(30);
        snprintf(path, sizeof path, "%s/00a-onboard-name.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        for(const char *p = "Jess"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
        lz_ui_key(LZ_K_ENTER, 0); pump(30);             /* -> short tag step, prefilled */
        snprintf(path, sizeof path, "%s/00b-onboard-tag.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        lz_ui_key(LZ_K_ENTER, 0); pump(30);             /* -> networks */
        snprintf(path, sizeof path, "%s/00c-onboard-nets.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        lz_ui_key(LZ_K_ENTER, 0); pump(30);             /* Continue -> done */
        snprintf(path, sizeof path, "%s/00d-onboard-done.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        lz_ui_key(LZ_K_ENTER, 0); pump(30);             /* finish -> inbox */
    }

    /* Populate MeshCore via the simulated radio (REAL ADVERT frames decoded
     * through mc_parse/mc_advert_decode, plus Public chat + a DM from the
     * maintainer's test peer "Limitlezz") so the MeshCore screen renders active
     * and the inbox shows MeshCore threads. net_mc must be tuned in for the TDM
     * gate to deliver MeshCore traffic. */
    S.net_mc = true;
    lz_backend_set_networks(S.net_mt, S.net_mc);   /* tell the sim radio MC is tuned in */
    sim_inject_mc_advert();                          /* a few MeshCore nodes appear */
    sim_inject_mc_advert();
    sim_inject_mc_advert();
    sim_inject_mc_public("Limitlezz", "anyone copy on the public channel?");
    sim_inject_mc_dm_from_limitlezz("hey - testing MeshCore DM, you read me?");

    lz_node_rt *ava = lz_svc_node_by_name("Ava Reyes");
    for(unsigned i = 0; i < sizeof(SHOTS) / sizeof(SHOTS[0]); i++) {
        S.view = SHOTS[i].v;
        S.focus = SHOTS[i].v == LZ_V_HOME ? LZ_HOME_FOCUS : 0;
        if(SHOTS[i].v == LZ_V_HOME) S.home_page = 0;
        if(SHOTS[i].v == LZ_V_CONVO) { S.convo = lz_svc_thread_at(0);   /* newest = Ava */
                                       lz_svc_open_thread(S.convo); S.draft[0] = 0; }
        if(SHOTS[i].v == LZ_V_CONTACT) S.contact_sel = ava;
        lz_rebuild();
        pump(60);
        snprintf(path, sizeof path, "%s/%s.bmp", dir, SHOTS[i].name);
        write_bmp(path);
        printf("wrote %s\n", path);
    }

    S.view = LZ_V_HOME;
    S.home_page = 0;
    S.focus = 7;
    lz_rebuild();
    pump(60);
    lz_ui_key(LZ_K_RIGHT, 0);
    pump(60);
    snprintf(path, sizeof path, "%s/02b-home-page2.bmp", dir);
    write_bmp(path);
    printf("wrote %s\n", path);

    {
        lz_local_app_t local[LZ_MAX_LOCAL_APPS];
        int local_n = lz_svc_scan_apps(local, LZ_MAX_LOCAL_APPS);
        if(local_n > 0) {
            lz_local_app_t *shot_app = &local[0];
            for(int i = 0; i < local_n; i++)
                if(strcmp(local[i].id, "weather.mesh") == 0) shot_app = &local[i];
            S.local_app_sel = *shot_app;
            S.view = LZ_V_LOCALAPP;
            S.focus = 0;
            lz_rebuild();
            pump(60);
            snprintf(path, sizeof path, "%s/07b-local-app.bmp", dir);
            write_bmp(path);
            printf("wrote %s\n", path);
            lz_ui_key(LZ_K_DOWN, 0);
            pump(60);
            snprintf(path, sizeof path, "%s/07c-local-app-data-actions.bmp", dir);
            write_bmp(path);
            printf("wrote %s\n", path);
            lz_ui_key(LZ_K_ENTER, 0);
            pump(60);
            snprintf(path, sizeof path, "%s/07c2-local-app-data-cleared.bmp", dir);
            write_bmp(path);
            printf("wrote %s\n", path);
            lz_ui_key(LZ_K_UP, 0);
            pump(30);
            lz_ui_key(LZ_K_ENTER, 0);
            pump(60);
            snprintf(path, sizeof path, "%s/07e-local-app-run.bmp", dir);
            write_bmp(path);
            printf("wrote %s\n", path);
            lz_ui_key(LZ_K_ENTER, 0);
            pump(60);
            snprintf(path, sizeof path, "%s/07f-local-app-action.bmp", dir);
            write_bmp(path);
            printf("wrote %s\n", path);
        }
    }

    {
        bool old_dev = S.settings.developer;
        S.settings.developer = true;
        S.view = LZ_V_APPSTORE;
        S.focus = 4;        /* first catalog row; keeps rejected-app diagnostics in view */
        lz_rebuild();
        pump(60);
        snprintf(path, sizeof path, "%s/07d-appstore-diagnostics.bmp", dir);
        write_bmp(path);
        printf("wrote %s\n", path);
        S.settings.developer = old_dev;
    }

    /* behavior scenarios, driven through the real key path */

    /* input regression: the Home grid is the launcher users hit most with the
     * trackball. Assert state transitions so the CI screenshot pass also fails
     * on focus/page regressions instead of only producing changed bitmaps. */
    /* page 1: two widgets (0, 2); MeshCore (4, disabled), App Store, Files, first
     * local app; then the dock (Messages, Meshtastic, Contacts, Settings), 8..11 */
    S.view = LZ_V_HOME; S.home_page = 0; S.focus = 5; lz_rebuild(); pump(30);
    lz_ui_key(LZ_K_UP, 0); lz_ui_key(LZ_K_UP, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_HOME && S.home_page == 0 && S.focus == 0,
               "INPUT: Home up reaches the widget and clamps there");

    S.focus = 4; lz_rebuild(); pump(30);
    SHOT_CHECK(S.focus == 8, "INPUT: Home focus never rests on disabled MeshCore");

    S.focus = 9; lz_rebuild(); pump(30);
    lz_ui_key(LZ_K_UP, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_HOME && S.focus == 5, "INPUT: Home up from dock enters the grid");

    S.focus = 7; lz_rebuild(); pump(30);
    lz_ui_key(LZ_K_RIGHT, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_HOME && S.home_page == 1 && S.focus == 0,
               "INPUT: Home right pages from row edge");
    lz_ui_key(LZ_K_LEFT, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_HOME && S.home_page == 0 && S.focus == 2,
               "INPUT: Home left pages back from first column");

    lz_ui_key(LZ_K_DOWN, 0); lz_ui_key(LZ_K_DOWN, 0); lz_ui_key(LZ_K_RIGHT, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_HOME && S.focus == 11, "INPUT: Home down from grid enters the dock");
    lz_ui_key(LZ_K_ENTER, 0); pump(30);
    SHOT_CHECK(S.view == LZ_V_SETTINGS,
               "INPUT: Home Enter opens the focused tile");
    lz_ui_key(LZ_K_BACK, 0); pump(30);

    /* toggle MeshCore off in Settings -> airtime rebalances to 100% */
    S.view = LZ_V_SETTINGS; S.focus = LZ_SET_MC; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    pump(60);
    snprintf(path, sizeof path, "%s/14-settings-mc-off.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* Messages with MeshCore disabled -> rows dimmed + note, history kept */
    S.view = LZ_V_MESSAGES; S.focus = 0; lz_rebuild();
    pump(60);
    snprintf(path, sizeof path, "%s/15-messages-mc-off.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    S.net_mc = true;

    /* filter to Meshtastic via key 't' (the active-filter pill should move) */
    lz_ui_key(LZ_K_CHAR, 't');
    pump(60);
    snprintf(path, sizeof path, "%s/16-messages-filter-mt.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    lz_ui_key(LZ_K_CHAR, 'a');   /* back to All */

    /* type a draft and send it through the service */
    S.msg_filter = LZ_FILT_ALL; S.msg_tab = LZ_TAB_DMS;
    { lz_node_rt *a = lz_svc_node_by_name("Ava Reyes");
      S.convo = a ? lz_svc_thread_for_node(a) : lz_svc_thread_at(0); }
    lz_svc_open_thread(S.convo); S.draft[0] = 0; S.view = LZ_V_CONVO; lz_rebuild();
    for(const char *p = "on my way up now"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
    pump(60);
    snprintf(path, sizeof path, "%s/17-convo-draft.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    lz_ui_key(LZ_K_ENTER, 0);
    pump(60);
    snprintf(path, sizeof path, "%s/18-convo-sent.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    /* the simulated peer auto-replies ~2.2s later -> full RX pipeline */
    pump(2600);
    snprintf(path, sizeof path, "%s/18b-convo-reply.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* emoji: in a name, in messages, in the draft, and the picker */
    {
        static const char *const TALK[] = {
            "Morning! \U0001F44B\U0001F3FD Summit is clear \u2600\uFE0F\U0001F3D4\uFE0F",
            "Trail map \U0001F5FA\uFE0F says 6 km \U0001F97E bring water \U0001F4A7 and snacks \U0001F36B\U0001F34E",
            "\U0001F602\U0001F602\U0001F602 \U0001F937\u200D\u2642\uFE0F \u2764\uFE0F \U0001F44D \U0001F98A \U0001F1EB\U0001F1EE",
        };
        const lq_look_t look = lq_look();
        lz_core_on_nodeinfo(0x7e5700ee, "!7e5700ee", "Fox \U0001F98A base \U0001F3D5\uFE0F", "\U0001F98A", 0, "T-Deck", 5.5f);
        for(int i = 0; i < 3; i++) lz_core_on_text(0x7e5700ee, lz_svc_identity()->num, TALK[i], 1, 5.5f);
        for(int l = 0; l < 3; l++) {
            lq_set_look((lq_look_t)l);
            S.convo = NULL; S.nav_depth = 0; S.view = LZ_V_MESSAGES; S.focus = 0; lz_rebuild(); pump(60);
            snprintf(path, sizeof path, "%s/18c-emoji-list-%d.bmp", dir, l);
            write_bmp(path); printf("wrote %s\n", path);
            lz_open_convo(lz_svc_thread_for_node(lz_svc_node_by_num(0x7e5700ee))); pump(60);
            snprintf(path, sizeof path, "%s/18d-emoji-chat-%d.bmp", dir, l);
            write_bmp(path); printf("wrote %s\n", path);
            lz_ui_key(LZ_K_CHAR, 'g'); lz_ui_key(LZ_K_CHAR, 'o');
            lz_ui_key(LZ_K_RIGHT, 0);
            SHOT_CHECK(!strcmp(S.draft, "go"), "EMOJI: one roll to the right does nothing");
            lz_ui_key(LZ_K_RIGHT, 0); pump(60);
            snprintf(path, sizeof path, "%s/18e-emoji-picker-%d.bmp", dir, l);
            write_bmp(path); printf("wrote %s\n", path);
            for(int i = 0; i < 12; i++) { lz_ui_key(LZ_K_LEFT, 0); lz_ui_key(LZ_K_UP, 0); }
            lz_ui_key(LZ_K_DOWN, 0); lz_ui_key(LZ_K_RIGHT, 0);
            lz_ui_key(LZ_K_ENTER, 0); pump(60);
            char want[LZ_DRAFT_MAX] = "go"; lz_emoji_pick_text(LZ_EMOJI_PICK_COLS + 1, want + 2);
            SHOT_CHECK(!strcmp(S.draft, want), "EMOJI: arrows and Enter put the chosen one in the draft");
            snprintf(path, sizeof path, "%s/18f-emoji-draft-%d.bmp", dir, l);
            write_bmp(path); printf("wrote %s\n", path);
            lz_ui_key(LZ_K_DEL, 0);
            SHOT_CHECK(!strcmp(S.draft, "go"), "EMOJI: one backspace takes all of it");
            m_x = 21; m_y = 217; m_down = true; pump(80); m_down = false; pump(80);       /* the smiley, then the fire */
            m_x = 294; m_y = 151; m_down = true; pump(80); m_down = false; pump(80);
            SHOT_CHECK(!strcmp(S.draft, "go\U0001F525"), "EMOJI: a tap opens the picker, another takes one");
            m_x = 21; m_y = 217; m_down = true; pump(80); m_down = false; pump(80);
            m_x = 294; m_y = 151; m_down = true; pump(80); m_x = 200; pump(80); m_down = false; pump(80);
            lz_ui_key(LZ_K_BACK, 0);
            SHOT_CHECK(S.view == LZ_V_CONVO && !strcmp(S.draft, "go\U0001F525"), "EMOJI: a slide takes none, Back closes the picker only");
            lz_ui_key(LZ_K_DEL, 0);
            lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_CHAR, '!');
            SHOT_CHECK(!strcmp(S.draft, "go!"), "EMOJI: typing closes the picker and types");
            for(int i = 0; i < 40; i++) {
                const size_t was = strlen(S.draft);
                lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_ENTER, 0);
                if(strlen(S.draft) == was) { lz_ui_key(LZ_K_BACK, 0); break; }      /* still open: closes only the picker */
            }
            SHOT_CHECK(S.view == LZ_V_CONVO && strlen(S.draft) > LZ_DRAFT_MAX - 1 - 7, "EMOJI: a full draft takes no more");
            pump(60);
        }
        lq_set_look(look);
        S.nav_depth = 0; S.draft[0] = 0;
    }

    /* App Store: an app's page through every state it can be in */
    {
        static const struct { const char *name, *id; bool wifi; lz_as_phase_t phase; int pct; lz_as_err_t err; } P[] = {
            { "19-store-app",            "tide.clock",   true,  LZ_AS_IDLE,     0,  LZ_AS_OK },
            { "19b-store-app-no-wifi",   "tide.clock",   false, LZ_AS_IDLE,     0,  LZ_AS_OK },
            { "19c-store-downloading",   "tide.clock",   true,  LZ_AS_DOWNLOAD, 43, LZ_AS_OK },
            { "19d-store-damaged",       "tide.clock",   true,  LZ_AS_IDLE,     0,  LZ_AS_E_DAMAGED },
            { "19e-store-lost",          "tide.clock",   true,  LZ_AS_IDLE,     0,  LZ_AS_E_LOST },
            { "20-store-update",         "weather.mesh", true,  LZ_AS_IDLE,     0,  LZ_AS_OK },
            { "20b-store-installed",     "calc.local",   true,  LZ_AS_IDLE,     0,  LZ_AS_OK },
        };
        for(unsigned i = 0; i < sizeof P / sizeof *P; i++) {
            sim_store_wifi(P[i].wifi);
            S.view = LZ_V_HOME; lz_go(LZ_V_APPSTORE);
            lz_as_sim_state(P[i].phase, P[i].id, P[i].pct, P[i].err);
            lz_store_open(P[i].id);
            pump(60);
            snprintf(path, sizeof path, "%s/%s.bmp", dir, P[i].name);
            write_bmp(path); printf("wrote %s\n", path);
        }
        for(int i = 0; i < 12; i++) lz_ui_key(LZ_K_DOWN, 0);
        pump(60);
        snprintf(path, sizeof path, "%s/20c-store-app-end.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);

        static const struct { const char *name; bool list, wifi; lz_as_err_t err; } L[] = {
            { "20d-store-list",         true,  true,  LZ_AS_OK },
            { "20e-store-no-wifi",      false, false, LZ_AS_OK },
            { "20f-store-no-source",    false, true,  LZ_AS_E_NO_SOURCE },
            { "20g-store-not-genuine",  true,  true,  LZ_AS_E_SIGNATURE },
        };
        for(unsigned i = 0; i < sizeof L / sizeof *L; i++) {
            if(L[i].list) sim_store_demo(); else lz_as_sim_list("");
            sim_store_wifi(L[i].wifi);
            lz_as_sim_state(LZ_AS_IDLE, NULL, 0, L[i].err);
            S.view = LZ_V_HOME; lz_go(LZ_V_APPSTORE);
            pump(60);
            snprintf(path, sizeof path, "%s/%s.bmp", dir, L[i].name);
            write_bmp(path); printf("wrote %s\n", path);
        }
        /* Software update, through every state */
        static const char UPDATE[] = "{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.8\",\"channel\":\"beta\",\"board\":\"tdeck\","
            "\"firmware_url\":\"https://x/firmware.bin\",\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\"size\":3026976,"
            "\"notes\":\"Emoji in messages. The battery level no longer jumps. Maps open twice as fast, and the list of nodes keeps its place when a new one is heard. "
            "Fixed: a private channel could lose its name after a restart, and the trackball sometimes skipped a row in Settings.\"}";
        static const struct { const char *name; bool key, wifi, newest, found; lz_fw_phase_t phase; int pct; lz_fw_err_t err; } U[] = {
            { "21-update-not-set-up",   false, true },
            { "21b-update",             true,  true },
            { "21c-update-no-wifi",     true,  false },
            { "21d-update-newest",      true,  true,  true },
            { "21e-update-found",       true,  true,  false, true },
            { "21f-update-downloading", true,  true,  false, true, LZ_FW_DOWNLOAD, 43 },
            { "21g-update-restart",     true,  true,  false, true, LZ_FW_RESTART },
            { "21h-update-damaged",     true,  true,  false, false, LZ_FW_IDLE, 0, LZ_FW_E_DAMAGED },
            { "21i-update-battery",     true,  true,  false, true, LZ_FW_IDLE, 0, LZ_FW_E_BATTERY },
            { "21j-update-not-genuine", true,  true,  false, false, LZ_FW_IDLE, 0, LZ_FW_E_SIGNATURE },
        };
        for(unsigned i = 0; i < sizeof U / sizeof *U; i++) {
            SDL_setenv("LZ_OTA_KEY", U[i].key ? "31e6488f4dfe40ed8d8b6a572e496c662071017a876e3f8479a2a65e3bbadf2d" : "", 1);
            sim_store_wifi(U[i].wifi);
            if(U[i].wifi) pump(3000);         /* it connects on the clock of the shots */
            lz_fw_sim_state(U[i].phase, U[i].pct, U[i].err, U[i].newest, U[i].found ? UPDATE : NULL);
            S.view = LZ_V_SETTINGS; lz_go(LZ_V_UPDATE);
            pump(60);
            snprintf(path, sizeof path, "%s/%s.bmp", dir, U[i].name);
            write_bmp(path); printf("wrote %s\n", path);
            if(U[i].found && !U[i].phase && !U[i].err) {
                lz_ui_key(LZ_K_DOWN, 0);
                pump(400);
                snprintf(path, sizeof path, "%s/21e-update-found-end.bmp", dir);
                write_bmp(path); printf("wrote %s\n", path);
            }
        }
        S.view = LZ_V_HOME; lz_go_focus(LZ_V_SETTINGS, LZ_SET_UPDATE);
        lz_ui_note("Update taken back", "The new version did not start properly or was switched off too early, so Beta 0.7 is back. You can try the update again.");
        pump(60);
        snprintf(path, sizeof path, "%s/21k-update-taken-back.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        pump(7000);
        lz_fw_sim_reset();
        SDL_setenv("LZ_OTA_KEY", "", 1);

        lz_as_sim_list(NULL);             /* as this firmware is: the store has no address yet */
        S.view = LZ_V_HOME; S.focus = LZ_HOME_FOCUS; lz_rebuild();
        pump(60);
        snprintf(path, sizeof path, "%s/20h-home-store-soon.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        lz_go(LZ_V_APPSTORE);
        pump(60);
        snprintf(path, sizeof path, "%s/20i-store-soon.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        rename("lzdata_shots/apps", "lzdata_shots/apps_away");        /* the same without any app */
        rename("lzdata_shots/appfs", "lzdata_shots/appfs_away");
        S.view = LZ_V_HOME; lz_go(LZ_V_APPSTORE);
        pump(60);
        snprintf(path, sizeof path, "%s/20j-store-soon-empty.bmp", dir);
        write_bmp(path); printf("wrote %s\n", path);
        rename("lzdata_shots/apps_away", "lzdata_shots/apps");
        rename("lzdata_shots/appfs_away", "lzdata_shots/appfs");
        lz_svc_apps_rescan();
        sim_store_demo();
        sim_store_wifi(false);
        S.nav_depth = 0;
    }

    /* regression: home must render its grid after a flex-layout screen
     * (screens style the root; rebuild has to fully reset it) */
    S.view = LZ_V_HOME; S.focus = LZ_HOME_FOCUS; lz_rebuild();
    lz_go(LZ_V_SETTINGS);
    pump(30);
    lz_ui_key(LZ_K_BACK, 0);          /* Esc back to home, the real path */
    pump(60);
    snprintf(path, sizeof path, "%s/21-home-after-settings.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* touch: tap the Meshtastic tile on home -> stack manager opens */
    tap_at(122, 56);
    snprintf(path, sizeof path, "%s/22-touch-open-meshtastic.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* touch: tap the nav-bar back chevron -> home again */
    tap_at(20, 14);
    snprintf(path, sizeof path, "%s/23-touch-back-home.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* touch: into Messages, tap the Channels tab, then the MeshCore chip */
    tap_at(40, 56);                   /* Messages tile */
    tap_at(240, 41);                  /* Channels tab */
    tap_at(160, 70);                  /* MeshCore filter chip */
    snprintf(path, sizeof path, "%s/24-touch-channels-mc.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* regression: focus moving below the fold must autoscroll (settings
     * rows are nested in group cards -> needs recursive scroll-to-view) */
    S.view = LZ_V_SETTINGS; S.focus = 0; lz_rebuild();
    for(int i = 0; i < 9 && S.focus != LZ_SET_BRIGHT; i++) lz_ui_key(LZ_K_DOWN, 0);
    pump(60);
    snprintf(path, sizeof path, "%s/25-settings-autoscroll.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* the end of the list, reached with the trackball alone: the logo and the version */
    for(int i = 0; i < 40; i++) lz_ui_key(LZ_K_DOWN, 0);
    pump(400);
    snprintf(path, sizeof path, "%s/25b-settings-about.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* interactive serial console: type a command, get live output */
    S.view = LZ_V_TERMINAL; S.focus = 0; lz_rebuild();
    for(const char *p = "nodes"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
    lz_ui_key(LZ_K_ENTER, 0);
    for(const char *p = "info"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
    lz_ui_key(LZ_K_ENTER, 0);
    pump(60);
    snprintf(path, sizeof path, "%s/26-terminal.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* WiFi: enable -> scan list -> pick secured -> password -> connected */
    S.view = LZ_V_WIFI; S.focus = 0; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);          /* turn Wi-Fi on -> scanning */
    pump(800);                         /* scan completes */
    snprintf(path, sizeof path, "%s/27-wifi-list.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    lz_ui_key(LZ_K_DOWN, 0);           /* focus 1: auto-connect toggle */
    lz_ui_key(LZ_K_DOWN, 0);           /* focus 2: first network (Basecamp-2G) */
    lz_ui_key(LZ_K_ENTER, 0);          /* secured -> password entry */
    for(const char *p = "trailpass"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
    pump(40);
    snprintf(path, sizeof path, "%s/28-wifi-password.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    lz_ui_key(LZ_K_ENTER, 0);          /* connect */
    pump(1500);                        /* connecting -> connected */
    snprintf(path, sizeof path, "%s/29-wifi-connected.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* LongFast broadcast channel: open from the Channels tab, send a broadcast,
     * then simulate an inbound broadcast from another node */
    S.view = LZ_V_MESSAGES; S.msg_tab = LZ_TAB_CHANNELS; S.focus = 0; lz_rebuild();
    pump(40);
    snprintf(path, sizeof path, "%s/31-channels-tab.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    lz_ui_key(LZ_K_ENTER, 0);              /* open LongFast */
    for(const char *p = "anyone on the ridge?"; *p; p++) lz_ui_key(LZ_K_CHAR, *p);
    lz_ui_key(LZ_K_ENTER, 0);              /* broadcast it */
    pump(60);
    lz_core_on_text(0x336699cc, 0xFFFFFFFFu, "copy, heading up now", 2, -8.0f);
    pump(300);                             /* background redraws are rate-limited */
    snprintf(path, sizeof path, "%s/32-longfast-convo.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* manual set-time editor */
    lz_settime_enter();
    S.view = LZ_V_SETTIME; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/33-set-time.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* settings scrolled to the TIME group */
    S.view = LZ_V_SETTINGS; S.focus = LZ_SET_ZONE; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/34-settings-time.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* timezone picker list */
    S.view = LZ_V_TZPICK; S.focus = 0; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/36-tz-picker.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);

    /* universal search with a live query */
    snprintf(S.search_q, sizeof S.search_q, "ba");
    S.view = LZ_V_SEARCH; S.focus = 0; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/38-search.bmp", dir);
    write_bmp(path); printf("wrote %s\n", path);
    SHOT_CHECK(S.view == LZ_V_SEARCH, "search screen builds for \"ba\"");

    /* Home in the Outdoor look (white, high contrast, for sunlight) */
    { int prev = S.settings.look; S.settings.look = 2; lq_set_look(LQ_LOOK_OUTDOOR);
      S.view = LZ_V_HOME; S.focus = LZ_HOME_FOCUS; lz_rebuild(); pump(40);
      snprintf(path, sizeof path, "%s/39-home-outdoor.bmp", dir); write_bmp(path);
      printf("wrote %s\n", path);
      S.settings.look = prev; lq_set_look((lq_look_t)prev); lz_rebuild(); pump(10); }

    /* contact detail (Add button icon) */
    { lz_node_rt *a = lz_svc_node_by_name("Base-01");
      if(a) { S.contact_sel = a; S.view = LZ_V_CONTACT; S.focus = 0; lz_rebuild(); pump(40);
              snprintf(path, sizeof path, "%s/35-contact-add.bmp", dir);
              write_bmp(path); printf("wrote %s\n", path); } }

    /* Messages in hint mode ('?'): keycap badges on tabs/chips/rows + hint bar */
    S.hints = true; S.view = LZ_V_MESSAGES; S.focus = 0; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/40-messages-hints.bmp", dir); write_bmp(path);
    printf("wrote %s\n", path);
    S.hints = false; lz_rebuild(); pump(10);

    /* Settings in hint mode ('?'): keycap badges on shortcut rows */
    S.hints = true; S.view = LZ_V_SETTINGS; S.focus = LZ_SET_WIFI; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/43-settings-hints.bmp", dir); write_bmp(path);
    printf("wrote %s\n", path);
    /* Meshtastic + Contacts in hint mode ('?'): tab keycaps / row number badges */
    S.hints = true; S.view = LZ_V_MESHTASTIC; S.mt_tab = 0; S.focus = 0; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/41-meshtastic-hints.bmp", dir); write_bmp(path);
    printf("wrote %s\n", path);
    S.view = LZ_V_CONTACTS; S.focus = 0; lz_rebuild(); pump(40);
    snprintf(path, sizeof path, "%s/42-contacts-hints.bmp", dir); write_bmp(path);
    printf("wrote %s\n", path);
    S.hints = false; lz_rebuild(); pump(10);

    /* on-screen HUD (dbg hud on): label + 250 ms refresh timer on lv_layer_top */
    S.view = LZ_V_HOME;
    S.focus = 0;
    lz_rebuild();
    lz_dbg_hud_set(true);
    pump(300);
    snprintf(path, sizeof path, "%s/44-debug-hud.bmp", dir);
    write_bmp(path);
    printf("wrote %s\n", path);
    SHOT_CHECK(lz_dbg_walk_texts(NULL, NULL) > 5, "debug: HUD on, screen walk finds labels");
    lz_dbg_hud_set(false);
    pump(10);

    /* tap lines name what was hit, but never quote message text */
    for(int pass = 0; pass < 2; pass++) {
        int quoted = 0, hit = 0;
        S.view = pass ? LZ_V_MESSAGES : LZ_V_HOME;
        S.focus = 0;
        lz_rebuild(); pump(10);
        for(int y = 4; y < LZ_H; y += 8)
            for(int x = 4; x < LZ_W; x += 8) {
                char d[40];
                lz_dbg_describe_point(x, y, d, sizeof d);
                if(d[0] == '\'') quoted++;
                if(d[0] == '<') hit++;
            }
        if(pass) SHOT_CHECK(quoted == 0 && hit > 0, "debug: taps on Messages never quote text");
        else     SHOT_CHECK(quoted > 0, "debug: taps on Home name the item");
    }

    /* a letter on Home opens Search and is the start of the query: masked */
    S.view = LZ_V_HOME; S.focus = 0;
    lz_rebuild(); pump(10);
    lz_note_activity();
    lz_dbg_ring_clear();
    lz_ui_key(LZ_K_CHAR, 'q');
    { bool masked = false, leaked = false;
      for(int i = 0; i < lz_dbg_ring_count(); i++) {
          if(strstr(lz_dbg_ring_line(i), "'*'")) masked = true;
          if(strstr(lz_dbg_ring_line(i), "'q'")) leaked = true;
      }
      SHOT_CHECK(S.view == LZ_V_SEARCH && masked && !leaked && !strstr(lz_dbg_last_input(), "'q'"),
                 "debug: the letter that opens Search is masked"); }

    /* sleep locks the screen: the next letter someone types is still theirs */
    S.view = LZ_V_LOCK; S.focus = 0;
    lz_rebuild(); pump(10);
    lz_dbg_ring_clear();
    lz_ui_key(LZ_K_CHAR, 'q');
    { bool masked = false, leaked = false;
      for(int i = 0; i < lz_dbg_ring_count(); i++) {
          if(strstr(lz_dbg_ring_line(i), "'*'")) masked = true;
          if(strstr(lz_dbg_ring_line(i), "'q'")) leaked = true;
      }
      SHOT_CHECK(masked && !leaked, "debug: letters typed on Lock are masked"); }

    /* Home edit mode, a carried tile, the picker and all widgets, in every look */
    int look0 = S.settings.look;
    for(int look = 0; look < 3; look++) {
        static const char *const LOOKS[] = { "glass", "solid", "outdoor" };
        remove("lzdata_shots/home.cfg");
        lz_home_storage_ready();
        S.settings.look = look; lq_set_look((lq_look_t)look);
        S.view = LZ_V_HOME; S.home_page = 0; S.focus = 5; S.nav_depth = 0;
        lz_rebuild(); pump(300);
        #define HOME_SHOT(name) do { pump(60); snprintf(path, sizeof path, "%s/45-home-%s-%s.bmp", dir, name, LOOKS[look]); \
                                     write_bmp(path); printf("wrote %s\n", path); } while(0)
        #define KEYS(str) for(const char *k = str; *k; k++) \
            lz_ui_key(*k == '^' ? LZ_K_UP : *k == '_' ? LZ_K_DOWN : *k == '<' ? LZ_K_LEFT : *k == '>' ? LZ_K_RIGHT : \
                      *k == '\n' ? LZ_K_ENTER : LZ_K_CHAR, *k)
        HOME_SHOT("a-focus");
        KEYS("?"); HOME_SHOT("b-hints"); KEYS("?");
        KEYS("2"); HOME_SHOT("c-edit");
        KEYS("\n>_"); HOME_SHOT("d-carry");
        KEYS("^^^"); HOME_SHOT("e-remove");
        KEYS("\n"); HOME_SHOT("f-removed");
        KEYS("a"); HOME_SHOT("g-picker");
        KEYS("\n"); HOME_SHOT("h-added");
        KEYS("a\na\n"); pump(20);                 /* the widgets that are left */
        SHOT_CHECK(lz_home_editing() && S.view == LZ_V_HOME, "home: still editing after three widgets");
        KEYS("\n"); HOME_SHOT("i-carry-widget");
        lz_ui_key(LZ_K_BACK, 0); pump(10);
        lz_ui_key(LZ_K_BACK, 0); pump(200);
        SHOT_CHECK(!lz_home_editing(), "home: back leaves edit mode");
        HOME_SHOT("j-widgets");
        m_x = 200; m_y = 120; m_down = true; pump(60);
        m_x = 90; pump(60);
        HOME_SHOT("k-swipe");
        m_down = false; pump(300);

        /* no time yet: Lock and the clock widget; then it arrives while Lock is shown */
        extern void lz_svc_forget_time(void);
        uint32_t now = lz_svc_epoch();
        lz_svc_forget_time();
        S.view = LZ_V_HOME; S.home_page = 1; lz_rebuild(); HOME_SHOT("l-no-time");
        S.view = LZ_V_LOCK; lz_rebuild(); HOME_SHOT("m-lock-no-time");
        SHOT_CHECK(on_screen(lz_ui_root(), "--:--"), "lock: dashes while no time is set");
        for(int n = 1; n <= 2; n++) lz_core_on_mesh_time(LZ_NET_MC, (const uint8_t[8]){ (uint8_t)n }, now);
        pump(1500);
        SHOT_CHECK(lz_svc_time_source() == LZ_TIME_MESH && !on_screen(lz_ui_root(), "--:--"), "lock: a time from the mesh shows by itself");
        S.view = LZ_V_SETTIME; lz_settime_enter(); lz_rebuild(); HOME_SHOT("o-set-time-mesh");
        S.view = LZ_V_SETTINGS; S.focus = LZ_SET_TIME; lz_rebuild(); pump(400); HOME_SHOT("p-settings-mesh");
        lz_svc_forget_time();
        S.view = LZ_V_LOCK; lz_rebuild(); pump(100);
        lz_svc_set_time(now);
        pump(1500);
        SHOT_CHECK(!on_screen(lz_ui_root(), "--:--") && !on_screen(lz_ui_root(), "Time not set"), "lock: the time shows once it is set");
        HOME_SHOT("n-lock-time");
        S.view = LZ_V_HOME;
        #undef HOME_SHOT
        #undef KEYS
    }
    S.settings.look = look0; lq_set_look((lq_look_t)look0);

    #undef SHOT_CHECK
    return fails;
}

/* Codec round-trip verification — proves header framing, AES-CTR symmetry,
 * channel hash, and Data protobuf are internally consistent. Interop with
 * real Meshtastic additionally depends on the constants matching firmware,
 * which they are sourced to. Returns 0 on success. */
static int g_redraws;
static void count_redraw(void) { g_redraws++; }
/* services/disp_phase.h with a display whose answers have a bit that goes up and down with its
 * refresh. Its clock may wander. micros() goes round meanwhile. */
typedef struct {
    double   us, line;                       /* now; lines the display has shown so far */
    double   P, wander;                      /* us per refresh; so much more and less within a minute */
    int      from, to, every;                /* high from line .. up to line .., in every refresh or in every second */
    int      kind;                           /* 0 = that; 1 low, 2 high for ever, 3 noise, 4 one answer in 20 is wrong, 5 every 10 ms, 6 every 25 ms, 7 comes when it likes */
} dp_t;
static uint32_t dp_rand(void) { static uint32_t r = 1; return (r = r * 1664525u + 1013904223u) >> 8; }
static double dp_lines(const dp_t *d, double us) { return us * LZ_PHASE_LINES / d->P / (1 + d->wander * sin(d->us * 2 * 3.14159265 / 60e6)); }
static void dp_pass(dp_t *d, double us) { d->line += dp_lines(d, us); d->us += us; }
static bool dp_bit(const dp_t *d)
{
    const int n = LZ_PHASE_LINES * d->every;
    int l = (int)fmod(d->line, n), from = d->from;
    if(d->kind == 7) from += (int)((uint32_t)(d->line / n) * 2654435761u >> 25);
    const bool v = d->from < d->to ? l >= from && l < d->to : l >= from || l < d->to;
    switch(d->kind) {
        case 1: return false;
        case 2: return true;
        case 3: return dp_rand() & 1;
        case 4: return v != !(dp_rand() % 20);
        case 5: return fmod(d->us, 10000) < 5000;
        case 6: return fmod(d->us, 25000) < 12500;
        default: return v;
    }
}
/* the sender asks when it is time; now and then somebody else has the bus */
static void dp_ask(dp_t *d, lz_lock_t *l)
{
    const int32_t left = (int32_t)(l->next - (uint32_t)(uint64_t)d->us);
    if(left > 0) dp_pass(d, left);
    dp_pass(d, dp_rand() % 40 ? 20 : 400 + dp_rand() % 800);
    lz_lock_answer(l, (uint32_t)(uint64_t)d->us, dp_bit(d));
}
/* how far beside the truth it is, us: where does it take the refresh to be now? */
static double dp_off(const dp_t *d, const lz_lock_t *l)
{
    const double since = (double)(int32_t)((uint32_t)(uint64_t)d->us - l->rise), n = LZ_PHASE_LINES * d->every;
    const double lines = d->line - since * LZ_PHASE_LINES * 1000 / l->period_ns - d->from;
    return (lines - round(lines / n) * n) * d->P / LZ_PHASE_LINES;
}
static int disp_phase_selftest(char *err, int cap)
{
    static const int P[] = { 15000, 15500, 16100, 16660, 17200, 18100, 19000 };
    static const int BIT[][3] = { { 256, 340, 1 }, { 0, 256, 1 }, { 0, 170, 1 }, { 10, 330, 1 }, { 330, 10, 1 }, { 340, 680, 2 }, { 100, 260, 2 } };
    for(int p = 0; p < 7; p++) for(int b = 0; b < 7; b++) {
        dp_t d = { 4294967296.0 - 1e5 * (p + 1), 77 * p, P[p], 0, BIT[b][0], BIT[b][1], BIT[b][2], 0 };
        lz_lock_t l;
        memset(&l, 0, sizeof l);
        lz_lock_search(&l, (uint32_t)(uint64_t)d.us);
        while(l.state == LZ_LOCK_SEARCH && l.tries < 6) dp_ask(&d, &l);
        const int high = ((d.to - d.from + LZ_PHASE_LINES * d.every) % (LZ_PHASE_LINES * d.every)) * 100 / (LZ_PHASE_LINES * d.every);
        if(l.state != LZ_LOCK_ON || l.every != d.every || fabs(l.period_ns / 1000.0 - d.P) > d.P / 200 || fabs(dp_off(&d, &l)) > 600 || abs(l.high - high) > 5) {
            snprintf(err, cap, "P %d bit %d: state %d every %d, %u ns, off by %.0f us, high %d", P[p], b, l.state, l.every, (unsigned)l.period_ns, dp_off(&d, &l), l.high); return 1; }
        /* in step with a clock that wanders */
        d.wander = p & 1 ? 0.003 : 0;
        const double t0 = d.us;
        double worst = 0;
        l.asked = 0;
        while(d.us - t0 < 60e6) {
            dp_ask(&d, &l);
            if(l.state != LZ_LOCK_ON || l.lost) { snprintf(err, cap, "P %d bit %d: lost it after %.1f s", P[p], b, (d.us - t0) / 1e6); return 2; }
            if(fabs(dp_off(&d, &l)) > worst) worst = fabs(dp_off(&d, &l));
        }
        if(worst > 2500 || l.asked > 600) { snprintf(err, cap, "P %d bit %d: off by %.0f us, %u questions in a minute", P[p], b, worst, (unsigned)l.asked); return 3; }
        /* the frames keep away from the refresh, and no two begin in the same */
        uint32_t last = 0;
        double before = -1e9;
        l.place = (int16_t)((LZ_PHASE_TOP - d.from + 2 * LZ_PHASE_LINES) % LZ_PHASE_LINES);
        for(int i = 0; i < 400; i++) {
            const int x = (int)(dp_rand() % 100);
            const uint32_t now = (uint32_t)(uint64_t)d.us;
            const int32_t wait = (int32_t)(lz_lock_start(&l, x, now, &last) - now);
            const double from = (d.line + dp_lines(&d, wait) - LZ_PHASE_TOP - x) / LZ_PHASE_LINES;       /* refreshes, since it was at column x */
            const double us = (from - floor(from)) * d.P;
            if(wait < 0 || wait > 5 * d.P || us < LZ_LOCK_BEHIND_US - 2500 || us > LZ_LOCK_BEHIND_US + LZ_LOCK_LATE_US + 2500 || floor(from) <= before) {
                snprintf(err, cap, "P %d bit %d frame %d: waits %d us, %.0f us behind the refresh, %g after %g", P[p], b, i, (int)wait, us, floor(from), before); return 4; }
            before = floor(from);
            const double to = d.us + (wait > 3 * d.P ? wait : dp_rand() % 25000);
            while((int32_t)(l.next - (uint32_t)(uint64_t)to) <= 0) dp_ask(&d, &l);
            if(d.us < to) dp_pass(&d, to - d.us);
        }
        /* and it is lost when the answers stop */
        d.kind = 1 + (p & 1);
        for(int i = 0; i < 400 && l.state == LZ_LOCK_ON; i++) dp_ask(&d, &l);
        if(l.state != LZ_LOCK_SEARCH || l.lost != 1) { snprintf(err, cap, "P %d bit %d: in step with nothing", P[p], b); return 5; }
    }
    for(int k = 1; k < 8; k++) for(int i = 0; i < 40; i++) {
        dp_t d = { 1000.0 * i, i, 16660, 0, 100, 300, 1, k };
        lz_beat_t b = { 0 };
        lz_beat_found_t f;
        for(const double t0 = d.us; d.us - t0 < LZ_BEAT_US; dp_pass(&d, 420 + dp_rand() % 128)) lz_beat_add(&b, (uint32_t)(uint64_t)d.us, dp_bit(&d));
        if(lz_beat_ok(&b, &f)) { snprintf(err, cap, "kind %d is no refresh", k); return 6; }
    }
    /* line numbers, wherever they begin in the answer. The same bit alone is none */
    for(int at = 0; at < 24; at++) for(int only = 0; only < 2; only++) {
        static uint32_t t[600]; static uint64_t v[600];
        dp_t d = { 4294900000.0, 0, 16660, 0, 256, 340, 1, 0 };
        lz_beat_t b = { 0 };
        lz_beat_found_t f;
        int n = 0;
        for(const double t0 = d.us; n < 600 && d.us - t0 < LZ_BEAT_US; n++) {
            const uint64_t line = (uint64_t)fmod(d.line, LZ_PHASE_LINES);
            t[n] = (uint32_t)(uint64_t)d.us;
            v[n] = (only ? line & 256 : line) << (48 - at) | (dp_rand() & 0xFFFFFF);
            lz_beat_add(&b, t[n], v[n] >> (56 - at) & 1);
            dp_pass(&d, 420 + dp_rand() % 128);
        }
        if(!lz_beat_ok(&b, &f) || lz_beat_counts(v, t, n, at + 7, &f) == only) { snprintf(err, cap, "line numbers from bit %d%s", at, only ? ", bit 8 only" : ""); return 7; }
    }
    return 0;
}

/* touch_queue.c: whatever the UI misses, presses and releases come out complete and in order */
static int touchq_selftest(char *err, int cap)
{
    static lz_touchq_t q; lz_touch_t t;
    #define WANT(k, px, at) do { if(!lz_touchq_get(&q, &t) || t.kind != (k) || t.x != (px) || t.ms != (at)) { \
        snprintf(err, cap, "line %d: kind %d x %d ms %u", __LINE__, t.kind, t.x, (unsigned)t.ms); return 1; } } while(0)
    memset(&q, 0, sizeof q);
    lz_touchq_put(&q, false, 0, 0, 1);                       /* nothing was down */
    for(int i = 0; i < 100; i++) lz_touchq_put(&q, true, i, 0, 10 + i);   /* a long drag while the UI is busy */
    lz_touchq_put(&q, false, 0, 0, 200);
    lz_touchq_put(&q, true, 7, 0, 210); lz_touchq_put(&q, false, 0, 0, 220);
    WANT(LZ_TOUCH_PRESS, 0, 10); WANT(LZ_TOUCH_MOVE, 99, 109); WANT(LZ_TOUCH_RELEASE, 99, 200);
    WANT(LZ_TOUCH_PRESS, 7, 210); WANT(LZ_TOUCH_RELEASE, 7, 220);
    if(lz_touchq_get(&q, &t)) { snprintf(err, cap, "not empty"); return 2; }
    for(int i = 0; i < 50; i++) {                            /* more taps than fit: the late ones go, whole */
        lz_touchq_put(&q, true, i, 0, i * 10); lz_touchq_put(&q, true, i, 1, i * 10 + 3); lz_touchq_put(&q, false, 0, 0, i * 10 + 6);
    }
    int taps = 0; bool down = false;
    while(lz_touchq_get(&q, &t)) {
        if((t.kind == LZ_TOUCH_PRESS) == down || t.x != taps) { snprintf(err, cap, "order at tap %d", taps); return 3; }
        down = t.kind != LZ_TOUCH_RELEASE;
        if(!down) taps++;
    }
    if(down || taps < 10 || q.lost != (uint32_t)(50 - taps)) { snprintf(err, cap, "%d taps, %u lost", taps, (unsigned)q.lost); return 4; }
    lz_touchq_put(&q, true, 1, 0, 900); lz_touchq_clear(&q); lz_touchq_put(&q, false, 0, 0, 910);
    WANT(LZ_TOUCH_RELEASE, 1, 910);
    #undef WANT
    return 0;
}

int mt_api_selftest(void);
int mt_channels_selftest(void);
int mt_trace_selftest(void);
int mt_position_selftest(void);
int mt_preset_selftest(void);
int mt_channels_dump(const char *path);

static long path_size(const char *path)       /* -1 = no such file */
{
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

/* ---- a fake SD card for sd_write.h ----
 * Answers like the real thing, byte by byte, and only keeps what it accepted. */
static struct {
    int  spoil;                 /* the next n blocks arrive with a bad checksum */
    int  answer;                /* -1 = by the checksum, else this (0xFF = none) */
    int  late;                  /* 0xFF bytes before the card shows it is busy */
    int  busy, busy_len;        /* bytes it stays busy, -1 = for ever */
    int  float_n;               /* bytes the line floats high after select */
    uint8_t status, cmd24;      /* what CMD13 and CMD24 say */
    bool bus, sel, early;       /* early = a command came while it was busy */
    int  phase, sent, answers;  /* 0 idle, 1 wants the start byte, 2 data, 3-4 checksum, 5 answer */
    int  floating, late_left;
    uint16_t crc;
    uint8_t in[512], disk[512];
    uint32_t ms;
} CARD;
static uint16_t card_crc(const uint8_t *p, int n)
{
    uint16_t c = 0;
    while(n--) { c ^= (uint16_t)(*p++ << 8); for(int i = 0; i < 8; i++) c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1); }
    return c;
}
static uint16_t host_crc(const uint8_t *p, int n)
{
    uint16_t c = card_crc(p, n);
    if(CARD.spoil > 0) { CARD.spoil--; c ^= 1; }
    return c;
}
static void card_bus(bool take) { CARD.bus = take; }
static void card_select(bool on) { CARD.sel = on; CARD.floating = CARD.float_n; }
static uint8_t card_xfer(uint8_t out)
{
    CARD.ms++;                                               /* slow bus: time passes */
    if(!CARD.sel) { if(CARD.busy > 0) CARD.busy--; return 0xFF; }
    switch(CARD.phase) {
    case 1: if(out == 0xFE) { CARD.phase = 2; CARD.sent = 0; } return 0xFF;
    case 3: CARD.crc = (uint16_t)(out << 8); CARD.phase = 4; return 0xFF;
    case 4: CARD.crc |= out; CARD.phase = 5; return 0xFF;
    case 5: {
        CARD.phase = 0;
        CARD.answers++;
        int a = CARD.answer >= 0 ? CARD.answer : CARD.crc == card_crc(CARD.in, 512) ? 0xE5 : 0xEB;
        if((a & 0x1F) == 0x05) { memcpy(CARD.disk, CARD.in, 512); CARD.busy = CARD.busy_len; CARD.late_left = CARD.late; }
        return (uint8_t)a; }
    }
    if(CARD.late_left > 0) { CARD.late_left--; return 0xFF; }
    if(CARD.floating > 0)  { CARD.floating--; return 0xFF; }
    if(CARD.busy < 0) return 0;
    if(CARD.busy > 0) return --CARD.busy ? 0 : 0x0F;          /* the last byte is a mix */
    return 0xFF;
}
static void card_send(const uint8_t *p, int n)
{
    if(CARD.phase == 2 && n == 512) { memcpy(CARD.in, p, 512); CARD.phase = 3; }
}
static uint8_t card_cmd(uint8_t cmd, uint32_t arg, uint8_t *extra)
{
    (void)arg;
    if(CARD.busy) CARD.early = true;
    if(cmd == 24) { if(!CARD.cmd24) CARD.phase = 1; return CARD.cmd24; }
    if(extra) *extra = CARD.status;
    return 0;
}
static uint32_t card_ms(void) { return CARD.ms; }
static const lz_sd_io_t CARD_IO = { card_bus, card_select, card_xfer, card_send, card_cmd, host_crc, card_ms };

/* one write of a fresh block; true if the result and the card agree */
static bool card_try(bool want, int want_answers, lz_sd_wstat_t *st)
{
    static uint8_t n;
    uint8_t buf[512];
    memset(CARD.disk, 0, sizeof CARD.disk);
    n++;
    for(int i = 0; i < 512; i++) buf[i] = (uint8_t)(i * 7 + n);
    CARD.answers = 0; CARD.early = false; CARD.phase = 0;
    bool ok = lz_sd_write_sector(&CARD_IO, 5, buf, st);
    bool there = memcmp(CARD.disk, buf, 512) == 0;
    return ok == want && (!ok || there) && CARD.answers == want_answers && !CARD.early && !CARD.bus && !CARD.sel;
}

static int codec_selftest(void)
{
    int fails = 0;
    #define CHECK(cond, msg) do { if(!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
                                  else printf("ok  : %s\n", msg); } while(0)

    /* 0. first, while nobody has set the clock: a DM that was waiting for its answer
     * when the device was switched off must not go out again, however long that was */
    {
        extern void sim_backend_mute(bool on);
        extern int  sim_backend_sends(uint32_t *last_id);
        const char *dir = "lzdata_saves", *log = "lzdata_saves/m_00000042.log";
        const lz_msg_rt *tl; uint32_t pid; int k;
        static uint8_t was[4096], is[4096];
        sim_reset_dir(dir); sim_mkdirs(dir);
        lz_svc_init(dir, false);
        lz_core_on_text(0x42, lz_svc_identity()->num, "hi", 0, -5.0f);
        sim_backend_mute(true);
        lz_svc_send_text(lz_svc_thread_for_node(lz_svc_node_by_num(0x42)), "old news");
        sim_backend_sends(&pid);
        lz_svc_flush();
        int n0 = sim_read_file(log, was, sizeof was);
        lz_svc_init(dir, false);
        sim_backend_mute(true);
        for(int i = 0; i < 3; i++) { g_tick_skip += 60000; lz_svc_loop(); }
        int n1 = sim_read_file(log, is, sizeof is), diff = 0, at = 0;
        for(int i = 0; i < n0 && i < n1; i++) if(was[i] != is[i]) { if(!diff++) at = i; }
        lz_svc_open_thread(lz_svc_thread_for_node(lz_svc_node_by_num(0x42)));
        g_tick_skip += 60000; lz_svc_loop();
        k = lz_svc_tail(&tl);
        CHECK(!lz_svc_time_synced() && k == 2 && tl[1].status == LZ_MSG_FAILED && sim_backend_sends(NULL) == 0,
              "dm: restart, clock not set: failed, not sent again");
        CHECK(n0 > 0 && n0 == n1 && diff == 2 && was[at] == LZ_MSG_SENDING && is[at] == LZ_MSG_FAILED && is[at + 6] == LZ_FAIL_ACK_TIMEOUT,
              "dm: ...on the card only its status and reason byte change");
        lz_core_on_ack(0x42, pid);
        CHECK(tl[1].status == LZ_MSG_DELIVERED, "dm: ...a late answer still counts in the open chat");
        sim_backend_mute(false);
    }

    { extern int battery_selftest(void); fails += battery_selftest(); }
    { extern int home_layout_selftest(void); fails += home_layout_selftest(); }
    { extern int clock_selftest(void); fails += clock_selftest(); }
    { extern int trackball_selftest(void); fails += trackball_selftest(); }
    { extern int ota_selftest(void); fails += ota_selftest(); }

    /* 1. default LongFast channel hash must be 0x08 */
    CHECK(mt_channel_hash() == 0x08, "channel hash(LongFast,defaultPSK) == 0x08");

    { extern int emoji_selftest(void); fails += emoji_selftest(); }

    /* 2. text frame round-trip: build -> parse header -> decrypt -> decode */
    const char *msg = "hello mesh, this is limitlezzOS";
    uint32_t from = 0x7c3af1d0, to = 0xa1b2c3d4, id = 0x12345678;
    uint8_t frame[256];
    int flen = mt_build_text(frame, sizeof frame, from, to, id, 3, true, msg);
    CHECK(flen > MT_HEADER_LEN, "mt_build_text produced a frame");

    mt_frame_t f;
    CHECK(mt_header_read(frame, flen, &f), "header parses");
    CHECK(f.to == to && f.from == from && f.id == id, "header to/from/id round-trip");
    CHECK(f.hop_limit == 3 && f.hop_start == 3 && f.want_ack, "header flags round-trip");
    CHECK(f.channel_hash == 0x08, "frame carries channel hash 0x08");

    /* 2b. fixed Meshtastic header vector: little-endian IDs and packed flags */
    {
        mt_frame_t hv; memset(&hv, 0, sizeof hv);
        hv.to = 0x01020304u;
        hv.from = 0xa0b0c0d0u;
        hv.id = 0x11223344u;
        hv.hop_limit = 5;
        hv.hop_start = 6;
        hv.want_ack = true;
        hv.via_mqtt = true;
        hv.channel_hash = 0x08;
        hv.next_hop = 0x2a;
        hv.relay_node = 0x7f;
        uint8_t hb[MT_HEADER_LEN];
        int hn = mt_header_write(hb, &hv);
        static const uint8_t expect[] = {
            0x04, 0x03, 0x02, 0x01,
            0xd0, 0xc0, 0xb0, 0xa0,
            0x44, 0x33, 0x22, 0x11,
            0xdd, 0x08, 0x2a, 0x7f
        };
        mt_frame_t hr;
        CHECK(hn == MT_HEADER_LEN && memcmp(hb, expect, sizeof expect) == 0,
              "header fixed vector matches Meshtastic layout");
        CHECK(mt_header_read(expect, sizeof expect, &hr) &&
              hr.to == hv.to && hr.from == hv.from && hr.id == hv.id &&
              hr.flags == 0xdd && hr.hop_limit == 5 && hr.hop_start == 6 &&
              hr.want_ack && hr.via_mqtt && hr.channel_hash == 0x08 &&
              hr.next_hop == 0x2a && hr.relay_node == 0x7f,
              "header fixed vector decodes flags/hops");
    }

    uint8_t dec[251];
    memcpy(dec, f.payload, f.plen);
    mt_crypt(dec, f.plen, from, id);          /* decrypt (CTR symmetric) */
    mt_data_t d;
    CHECK(mt_data_decode(dec, f.plen, &d), "Data protobuf decodes");
    CHECK(d.portnum == MT_PORT_TEXT, "portnum == TEXT_MESSAGE_APP");
    CHECK((int)d.plen == (int)strlen(msg) && memcmp(d.payload, msg, d.plen) == 0,
          "decrypted text matches original");

    /* 3. ciphertext must differ from plaintext (encryption actually ran) */
    CHECK(memcmp(frame + MT_HEADER_LEN, msg, strlen(msg)) != 0, "payload is encrypted");

    /* 4. Data encode/decode with request_id (fixed32 path) */
    mt_data_t e; memset(&e, 0, sizeof e);
    e.portnum = MT_PORT_ROUTING; e.request_id = 0xdeadbeef; e.plen = 0;
    uint8_t pb[64]; int pl = mt_data_encode(pb, sizeof pb, &e);
    mt_data_t back;
    CHECK(pl > 0 && mt_data_decode(pb, pl, &back), "routing Data encodes/decodes");
    CHECK(back.request_id == 0xdeadbeef, "request_id (fixed32) round-trips");

    /* 5. Meshtastic guard vectors: channel variants, tight buffers, and
     *    malformed protobuf inputs must fail closed instead of decoding junk. */
    {
        uint8_t psk32[32];
        for(int i = 0; i < 32; i++) psk32[i] = (uint8_t)(i + 1);
        mt_set_channel("FieldOps", psk32, (int)sizeof psk32);
        CHECK(mt_channel_hash() == 0x2e, "channel hash(FieldOps,32B PSK) == 0x2e");

        uint8_t cframe[256];
        int cflen = mt_build_text(cframe, sizeof cframe, from, to, 0xabcdef01u, 5, false, "custom PSK");
        mt_frame_t cf;
        CHECK(cflen > MT_HEADER_LEN && mt_header_read(cframe, cflen, &cf) &&
              cf.channel_hash == 0x2e && cf.hop_limit == 5 && !cf.want_ack,
              "custom channel text frame carries expected hash/flags");

        uint8_t bad_psk[3] = { 1, 2, 3 };
        mt_set_channel("LongFast", bad_psk, (int)sizeof bad_psk);
        CHECK(mt_channel_hash() == 0x08, "invalid PSK length falls back to LongFast default");
        mt_set_channel("", NULL, 0);

        uint8_t tiny[20];
        CHECK(mt_build_text(tiny, sizeof tiny, from, to, 0x10203040u, 3, false,
                            "this message cannot fit") < 0,
              "mt_build_text rejects undersized output buffer");

        mt_frame_t short_header;
        CHECK(!mt_header_read(frame, MT_HEADER_LEN - 1, &short_header),
              "header truncation rejected");

        mt_data_t bd;
        uint8_t bad_tag[] = { 0x80 };
        CHECK(!mt_data_decode(bad_tag, sizeof bad_tag, &bd),
              "Data rejects unterminated tag varint");
        uint8_t bad_value[] = { 0x08, 0x80 };
        CHECK(!mt_data_decode(bad_value, sizeof bad_value, &bd),
              "Data rejects unterminated value varint");
        uint8_t bad_len[] = { 0x12, 0x80 };
        CHECK(!mt_data_decode(bad_len, sizeof bad_len, &bd),
              "Data rejects unterminated length varint");
        uint8_t bad_unknown[] = { 0x48, 0x80 };
        CHECK(!mt_data_decode(bad_unknown, sizeof bad_unknown, &bd),
              "Data rejects unterminated unknown varint field");
        uint8_t bad_wire[] = { 0x0F };
        CHECK(!mt_data_decode(bad_wire, sizeof bad_wire, &bd),
              "Data rejects unsupported wire type");

        mt_position_t bp;
        uint8_t bad_pos[] = { 0x18, 0x80 };
        CHECK(!mt_position_decode(bad_pos, sizeof bad_pos, &bp),
              "POSITION rejects unterminated altitude varint");
        mt_telemetry_t bt;
        uint8_t bad_tel[] = { 0x12, 0x80 };
        CHECK(!mt_telemetry_decode(bad_tel, sizeof bad_tel, &bt),
              "TELEMETRY rejects unterminated submessage length");
    }

    /* 6. POSITION decode: lat/lon fixed32, altitude varint, precision_bits */
    /* 4b. fixed Data protobuf vector: TEXT payload, want_response, request_id */
    {
        mt_data_t dv; memset(&dv, 0, sizeof dv);
        dv.portnum = MT_PORT_TEXT;
        memcpy(dv.payload, "hi", 2);
        dv.plen = 2;
        dv.want_response = true;
        dv.request_id = 0x12345678u;
        uint8_t db[32];
        int dn = mt_data_encode(db, sizeof db, &dv);
        static const uint8_t expect[] = {
            0x08, 0x01,
            0x12, 0x02, 'h', 'i',
            0x18, 0x01,
            0x35, 0x78, 0x56, 0x34, 0x12
        };
        mt_data_t dd;
        CHECK(dn == (int)sizeof expect && memcmp(db, expect, sizeof expect) == 0,
              "Data protobuf fixed vector matches wire layout");
        CHECK(mt_data_decode(expect, sizeof expect, &dd) &&
              dd.portnum == MT_PORT_TEXT && dd.plen == 2 &&
              memcmp(dd.payload, "hi", 2) == 0 &&
              dd.want_response && dd.request_id == 0x12345678u,
              "Data protobuf fixed vector decodes");
    }

    /* 4c. client API + routing rules, against the official protobufs (mt_api_test.c) */
    fails += mt_api_selftest();
    fails += mt_channels_selftest();
    fails += mt_trace_selftest();
    fails += mt_position_selftest();
    fails += mt_preset_selftest();

    /* 5. POSITION decode: lat/lon fixed32, altitude varint, precision_bits */
    {
        uint8_t pos[] = {
            0x0D, 0x44,0x33,0x22,0x11,     /* field 1  latitude_i  = 0x11223344 */
            0x15, 0x0D,0x0C,0x0B,0x0A,     /* field 2  longitude_i = 0x0A0B0C0D */
            0x18, 0x32,                    /* field 3  altitude_m  = 50         */
            0xB8,0x01, 0x20,               /* field 23 precision_bits = 32      */
        };
        mt_position_t p;
        CHECK(mt_position_decode(pos, sizeof pos, &p), "POSITION decodes");
        CHECK(p.has_lat && p.latitude_i == 0x11223344, "POSITION latitude (fixed32)");
        CHECK(p.has_lon && p.longitude_i == 0x0A0B0C0D, "POSITION longitude (fixed32)");
        CHECK(p.has_alt && p.altitude_m == 50, "POSITION altitude (varint)");
        CHECK(p.precision_bits == 32, "POSITION precision_bits (field 23)");
        uint8_t unk[] = { 0x4A,0x01,0x00, 0x0D,0x01,0x00,0x00,0x00 }; /* unknown f9 + lat */
        mt_position_t pu;
        CHECK(mt_position_decode(unk, sizeof unk, &pu) && pu.has_lat,
              "POSITION skips unknown fields");
        uint8_t trunc[] = { 0x0D, 0x44, 0x33 };               /* fixed32 cut short */
        mt_position_t pt;
        CHECK(!mt_position_decode(trunc, sizeof trunc, &pt), "POSITION truncated rejected");
        uint8_t ovf[] = { 0x0A, 0x7F };                       /* wire-2 len past buffer */
        mt_position_t po;
        CHECK(!mt_position_decode(ovf, sizeof ovf, &po), "POSITION oversized length rejected");
    }

    /* 7. TELEMETRY device metrics: battery varint, voltage float, uptime varint */
    {
        float voltage = 4.10f;
        uint8_t dm[16]; int dn = 0;
        dm[dn++] = 0x08; dm[dn++] = 87;                          /* f1 battery = 87   */
        dm[dn++] = 0x15; memcpy(dm + dn, &voltage, 4); dn += 4;  /* f2 voltage float  */
        dm[dn++] = 0x28; dm[dn++] = 0x90; dm[dn++] = 0x1C;       /* f5 uptime = 3600  */
        uint8_t tel[24]; int tn = 0;
        tel[tn++] = 0x12; tel[tn++] = (uint8_t)dn;               /* f2 device_metrics */
        memcpy(tel + tn, dm, dn); tn += dn;
        mt_telemetry_t t;
        CHECK(mt_telemetry_decode(tel, tn, &t), "TELEMETRY device metrics decode");
        CHECK(t.has_battery && t.battery_level == 87, "TELEMETRY battery_level");
        CHECK(t.has_voltage && t.voltage > 4.09f && t.voltage < 4.11f, "TELEMETRY voltage (float)");
        CHECK(t.has_uptime && t.uptime_s == 3600, "TELEMETRY uptime");
    }

    /* 8. TELEMETRY env metrics: a hostile NaN float must decode without OOB and
     *    be preserved as NaN so the clamp layer (not the decoder) rejects it */
    {
        uint32_t nanbits = 0x7FC00000u; float humidity = 55.0f, pressure = 1013.0f;
        uint8_t em[16]; int en = 0;
        em[en++] = 0x0D; memcpy(em + en, &nanbits, 4); en += 4;   /* f1 temperature NaN */
        em[en++] = 0x15; memcpy(em + en, &humidity, 4); en += 4;  /* f2 humidity        */
        em[en++] = 0x1D; memcpy(em + en, &pressure, 4); en += 4;  /* f3 pressure        */
        uint8_t tel[24]; int tn = 0;
        tel[tn++] = 0x1A; tel[tn++] = (uint8_t)en;                /* f3 environment      */
        memcpy(tel + tn, em, en); tn += en;
        mt_telemetry_t t;
        CHECK(mt_telemetry_decode(tel, tn, &t), "TELEMETRY env metrics (NaN temp) decode");
        uint32_t tbits; memcpy(&tbits, &t.temperature_c, 4);
        CHECK(t.has_temperature && (tbits & 0x7F800000u) == 0x7F800000u &&
              (tbits & 0x007FFFFFu) != 0, "TELEMETRY NaN temperature preserved");
        CHECK(t.has_humidity && t.humidity_pct > 54.9f && t.humidity_pct < 55.1f, "TELEMETRY humidity");
        CHECK(t.has_pressure && t.pressure_hpa > 1012.0f && t.pressure_hpa < 1014.0f, "TELEMETRY pressure");
        uint8_t bad[] = { 0x12, 0x7F, 0x08 };                    /* submsg len past buffer */
        mt_telemetry_t tb;
        CHECK(!mt_telemetry_decode(bad, sizeof bad, &tb), "TELEMETRY oversized submsg rejected");
    }

    /* 8. feedback DND/priority policy: normal events can be queued silently,
     *    while critical and emergency events break through as designed. */
    {
        lz_feedback_decision_t d;
        CHECK(lz_feedback_dnd_clamp(99) == LZ_FEEDBACK_DND_OFF,
              "feedback DND mode clamps to off");
        CHECK(lz_feedback_event_clamp(99) == LZ_FEEDBACK_EVENT_MESSAGE,
              "feedback event clamps to message");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_OFF, LZ_FEEDBACK_EVENT_MESSAGE);
        CHECK(d.queue && d.present && d.wake_screen && !d.buzz,
              "feedback normal message wakes silently when DND is off");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_PRIORITY, LZ_FEEDBACK_EVENT_MESSAGE);
        CHECK(d.queue && !d.present && !d.wake_screen,
              "feedback priority DND queues normal messages");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_PRIORITY, LZ_FEEDBACK_EVENT_DIRECT);
        CHECK(d.present && d.wake_screen && !d.bypass_dnd,
              "feedback priority DND allows direct messages");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_SILENT, LZ_FEEDBACK_EVENT_DIRECT);
        CHECK(d.queue && !d.present,
              "feedback silent DND queues direct messages");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_SILENT, LZ_FEEDBACK_EVENT_SYSTEM);
        CHECK(d.present && d.bypass_dnd && !d.buzz,
              "feedback silent DND lets critical system events through quietly");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_EMERGENCY, LZ_FEEDBACK_EVENT_OTA_FAILURE);
        CHECK(d.queue && !d.present,
              "feedback emergency DND queues OTA failures");
        d = lz_feedback_decide(LZ_FEEDBACK_DND_EMERGENCY, LZ_FEEDBACK_EVENT_EMERGENCY);
        CHECK(d.present && d.bypass_dnd && d.buzz,
              "feedback emergency bypasses DND with buzzer intent");
        char diag[700];
        int dn = lz_feedback_policy_diag(diag, sizeof diag);
        CHECK(dn > 0 && strstr(diag, "silent: message=queued") != NULL &&
              strstr(diag, "emergency=show+buzz+bypass") != NULL,
              "feedback policy diagnostic summarizes DND matrix");
    }

    /* 8b. power warning policy: low and critical battery states request
     *    progressively stronger action, except while external power is present. */
    {
        lz_power_decision_t p;
        p = lz_power_assess(-1, 0, false, false);
        CHECK(p.state == LZ_POWER_UNKNOWN && !p.notify,
              "power policy unknown battery stays quiet");
        p = lz_power_assess(87, 4100, false, false);
        CHECK(p.state == LZ_POWER_OK && !p.notify,
              "power policy healthy battery is ok");
        p = lz_power_assess(20, 3900, false, false);
        CHECK(p.state == LZ_POWER_LOW && p.notify && !p.dim_screen && !p.allow_buzz,
              "power policy low percent notifies without aggressive actions");
        p = lz_power_assess(-1, 3650, false, false);
        CHECK(p.state == LZ_POWER_LOW && p.notify && p.reason &&
              strcmp(p.reason, "voltage") == 0,
              "power policy low voltage fallback works");
        p = lz_power_assess(5, 3800, false, false);
        CHECK(p.state == LZ_POWER_CRITICAL && p.notify && p.wake_screen &&
              p.dim_screen && p.force_power_save && p.allow_buzz,
              "power policy critical battery requests strong feedback");
        p = lz_power_assess(4, 3400, true, true);
        CHECK(p.state == LZ_POWER_CRITICAL && p.notify && !p.wake_screen &&
              !p.dim_screen && !p.allow_buzz,
              "power policy critical charging stays quiet");
        char diag[320];
        int dn = lz_power_policy_diag(diag, sizeof diag, 4, 3400, false, false);
        CHECK(dn > 0 && strstr(diag, "power: critical") != NULL &&
              strstr(diag, "buzz=yes") != NULL,
              "power policy diagnostic summarizes actions");
    }

    /* 8c. emergency guard: SOS requires a deliberate hold plus confirmation
     *    inside a bounded window before later TX code can run. */
    {
        lz_emergency_guard_t g;
        char diag[220];
        lz_emergency_guard_reset(&g);
        CHECK(g.state == LZ_EMERGENCY_IDLE, "emergency guard resets idle");
        CHECK(!lz_emergency_hold_ready(LZ_EMERGENCY_HOLD_MS - 1),
              "emergency guard rejects short hold");
        CHECK(lz_emergency_hold_ready(LZ_EMERGENCY_HOLD_MS),
              "emergency guard accepts deliberate hold");
        CHECK(!lz_emergency_guard_confirm(&g, 1000),
              "emergency guard rejects confirm before arm");
        CHECK(!lz_emergency_guard_arm(&g, 1000, LZ_EMERGENCY_HOLD_MS - 1),
              "emergency guard refuses to arm on short hold");
        CHECK(lz_emergency_guard_arm(&g, 1000, LZ_EMERGENCY_HOLD_MS),
              "emergency guard arms after hold");
        CHECK(g.state == LZ_EMERGENCY_ARMED &&
              lz_emergency_guard_remaining(&g, 6000) == 5000,
              "emergency guard reports confirmation window");
        CHECK(lz_emergency_guard_confirm(&g, 10999) &&
              g.state == LZ_EMERGENCY_TRIGGERED,
              "emergency guard confirms inside window");
        lz_emergency_guard_reset(&g);
        CHECK(lz_emergency_guard_arm(&g, 2000, LZ_EMERGENCY_HOLD_MS),
              "emergency guard re-arms after reset");
        CHECK(!lz_emergency_guard_confirm(&g, 2000 + LZ_EMERGENCY_CONFIRM_MS + 1) &&
              g.state == LZ_EMERGENCY_IDLE,
              "emergency guard expires stale confirmation");
        int dn = lz_emergency_guard_diag(&g, 0, diag, sizeof diag);
        CHECK(dn > 0 && strstr(diag, "hold -> arm -> confirm") != NULL,
              "emergency guard diagnostic explains flow");
    }

    /* 9. store delivery-metadata round-trip: updating a DM that is NOT the first
     *    self-record must not desync the scan over the preceding v3 meta record. */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_append(const char *addr, const lz_msg_rt *m);
        extern bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id,
                                             uint32_t new_pkt_id, uint8_t status,
                                             uint8_t retries, uint8_t fail_reason);
        extern int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
        const char *addr = "selftestdm";
        remove("./m_selftestdm.log");
        lz_store_init(".");
        for(int i = 0; i < 3; i++) {
            lz_msg_rt m; memset(&m, 0, sizeof m);
            m.self = true; m.ts = 1000 + i; m.status = LZ_MSG_SENDING;
            m.pkt_id = 0x1000 + i;
            snprintf(m.text, sizeof m.text, "dm number %d", i);
            lz_store_append(addr, &m);
        }
        /* mark the SECOND DM delivered; the first is a non-matching meta record */
        bool upd = lz_store_update_delivery(addr, 0x1001, 0x1001,
                                            LZ_MSG_DELIVERED, 0, LZ_FAIL_NONE);
        CHECK(upd, "store update_delivery finds a non-first DM");
        lz_msg_rt ring[LZ_TAIL_MAX];
        int rn = lz_store_load_tail(addr, ring, LZ_TAIL_MAX);
        CHECK(rn == 3, "store reloaded all 3 DMs (no desync)");
        CHECK(rn == 3 && ring[1].pkt_id == 0x1001 && ring[1].status == LZ_MSG_DELIVERED,
              "store: 2nd DM persisted as DELIVERED");
        CHECK(rn == 3 && ring[0].status == LZ_MSG_SENDING,
              "store: 1st DM left untouched");
        /* a log longer than the tail: the second load starts from a remembered
         * place, and must see the same as reading everything */
        bool tail_ok = true;
        for(int i = 3; i < 120; i++) {
            lz_msg_rt m; memset(&m, 0, sizeof m);
            m.self = i & 1; m.ts = 1000 + i;
            if(m.self) { m.status = LZ_MSG_SENDING; m.pkt_id = 0x1000 + i; }
            snprintf(m.text, sizeof m.text, "%.*s%d", i % 40, "........................................", i);
            lz_store_append(addr, &m);
            if(i < 60 || i % 7) continue;
            for(int rep = 0; rep < 2; rep++) {
                rn = lz_store_load_tail(addr, ring, LZ_TAIL_MAX);
                tail_ok = tail_ok && rn == LZ_TAIL_MAX;
                for(int k = 0; k < rn; k++) tail_ok = tail_ok && (int)ring[k].ts == 1000 + i - (rn - 1 - k);
            }
        }
        CHECK(tail_ok, "store: reopening a long chat loads its newest messages");
        remove("./m_selftestdm.log");
        { lz_msg_rt m; memset(&m, 0, sizeof m); m.ts = 5; snprintf(m.text, sizeof m.text, "new log");
          lz_store_append(addr, &m); }
        rn = lz_store_load_tail(addr, ring, LZ_TAIL_MAX);
        CHECK(rn == 1 && ring[0].ts == 5, "store: a replaced log is read from its start");
        remove("./m_selftestdm.log");
        lz_store_init(NULL);              /* back to RAM-only */
    }

    /* 9. node DB schema regression: new rows carry an explicit schema tag, while
     * untagged legacy rows still load for field-preserving upgrades. */
    {
        extern void lz_store_init(const char *datadir);
        extern bool lz_store_save_nodes(const lz_node_rt *nodes, int n);
        extern int  lz_store_load_nodes(lz_node_rt *out, int cap);
        sim_reset_dir("lzdata_nodeschema");
        lz_store_init("lzdata_nodeschema");

        lz_node_rt nd; memset(&nd, 0, sizeof nd);
        nd.num = 0x7c3af1d0u;
        snprintf(nd.id, sizeof nd.id, "!7c3af1d0");
        snprintf(nd.name, sizeof nd.name, "Ava Reyes");
        snprintf(nd.shortcode, sizeof nd.shortcode, "AVA");
        nd.net = LZ_NET_MT;
        snprintf(nd.role, sizeof nd.role, "Router");
        snprintf(nd.hw, sizeof nd.hw, "T-Beam");
        snprintf(nd.dist, sizeof nd.dist, "4.2 km");
        nd.snr = -7.5f; nd.batt = 87; nd.contact = true; nd.last_heard = 1781274000;
        nd.has_key = true;
        for(int i = 0; i < 32; i++) nd.pubkey[i] = (uint8_t)(i + 1);
        nd.pos_flags = LZ_NODE_POS_VALID | LZ_NODE_POS_ALT | LZ_NODE_POS_PREC;
        nd.lat_i = 451234567; nd.lon_i = -751234567; nd.alt_m = 320;
        nd.pos_time = 1781273900; nd.precision_bits = 28;
        nd.telem_flags = LZ_NODE_TEL_VOLT | LZ_NODE_TEL_TEMP | LZ_NODE_TEL_HUM |
                         LZ_NODE_TEL_PRESS | LZ_NODE_TEL_UPTIME;
        nd.voltage_mv = 4100; nd.temp_c10 = -35; nd.humidity10 = 650;
        nd.pressure10 = 10132; nd.uptime_s = 3600;
        lz_store_save_nodes(&nd, 1);

        lz_node_rt loaded[2];
        int ln = lz_store_load_nodes(loaded, 2);
        CHECK(ln == 1, "store: node DB v2 reload count");
        CHECK(ln == 1 && loaded[0].num == nd.num &&
              strcmp(loaded[0].id, nd.id) == 0 &&
              strcmp(loaded[0].name, nd.name) == 0 &&
              strcmp(loaded[0].shortcode, nd.shortcode) == 0 &&
              loaded[0].net == nd.net && strcmp(loaded[0].role, nd.role) == 0 &&
              strcmp(loaded[0].hw, nd.hw) == 0 && loaded[0].batt == nd.batt &&
              loaded[0].contact == nd.contact && loaded[0].last_heard == nd.last_heard,
              "store: node DB v2 identity fields round-trip");
        CHECK(ln == 1 && loaded[0].has_key && loaded[0].pubkey[0] == 1 &&
              loaded[0].pubkey[31] == 32 &&
              loaded[0].pos_flags == nd.pos_flags && loaded[0].lat_i == nd.lat_i &&
              loaded[0].lon_i == nd.lon_i && loaded[0].alt_m == nd.alt_m &&
              loaded[0].pos_time == nd.pos_time &&
              loaded[0].precision_bits == nd.precision_bits,
              "store: node DB v2 key/position fields round-trip");
        CHECK(ln == 1 && loaded[0].telem_flags == nd.telem_flags &&
              loaded[0].voltage_mv == nd.voltage_mv &&
              loaded[0].temp_c10 == nd.temp_c10 &&
              loaded[0].humidity10 == nd.humidity10 &&
              loaded[0].pressure10 == nd.pressure10 &&
              loaded[0].uptime_s == nd.uptime_s,
              "store: node DB v2 telemetry fields round-trip");

        FILE *nf = fopen("lzdata_nodeschema/nodes.db", "rb");
        char line[640] = {0};
        bool line_ok = nf && fgets(line, sizeof line, nf) != NULL;
        if(nf) fclose(nf);
        CHECK(line_ok && strncmp(line, "v2|", 3) == 0,
              "store: node DB save writes schema v2");

        nf = fopen("lzdata_nodeschema/nodes.db", "wb");
        if(nf) {
            fputs("305419896|!12345678|0|Client|Heltec V3|55|0|1781274000|-3.5|2.0 km|H3|Legacy Node|-|0|0|0|0|0|0|0|0|0|0|0|0\n", nf);
            fclose(nf);
        }
        memset(loaded, 0, sizeof loaded);
        ln = lz_store_load_nodes(loaded, 2);
        CHECK(ln == 1 && loaded[0].num == 305419896u &&
              strcmp(loaded[0].name, "Legacy Node") == 0 &&
              strcmp(loaded[0].hw, "Heltec V3") == 0 &&
              !loaded[0].has_key && loaded[0].batt == 55,
              "store: legacy untagged node DB row loads");

        nf = fopen("lzdata_nodeschema/nodes.db", "wb");
        if(nf) {
            fputs("2271560481|!87654321|1|Chat|T-Deck|-1|1|1781274100|4.0|-|MC1|MeshCore Peer\n", nf);
            fclose(nf);
        }
        memset(loaded, 0, sizeof loaded);
        ln = lz_store_load_nodes(loaded, 2);
        CHECK(ln == 1 && loaded[0].net == LZ_NET_MC &&
              strcmp(loaded[0].name, "MeshCore Peer") == 0 &&
              loaded[0].contact && loaded[0].pos_flags == 0 &&
              loaded[0].telem_flags == 0,
              "store: short legacy node DB row defaults optional fields");

        lz_store_init(NULL);
    }

    /* 10. Wi-Fi credential store round-trip. T-Deck uses an NVS backend under the
     * same API; native keeps the file path for simulator repeatability. */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_save_wifi(const char *ssid, const char *pass, int autoconnect);
        extern bool lz_store_load_wifi(char *ssid, int sn, char *pass, int pn, int *autoconnect);
        extern bool lz_store_settings_selftest(char *err, int err_cap);
        extern bool lz_store_save_nodes(const lz_node_rt *nodes, int n);
        extern int  lz_store_load_nodes(lz_node_rt *out, int cap);
        extern bool lz_store_nodes_selftest(char *err, int err_cap);
        remove("./wifi.cfg");
        remove("./settings.cfg");
        remove("./nodes.db");
        lz_store_init(".");
        lz_store_save_wifi("TrailNet", "ridge-pass", 0);
        char ssid[33] = {0}, pass[64] = {0}; int ac = 1;
        CHECK(lz_store_load_wifi(ssid, sizeof ssid, pass, sizeof pass, &ac),
              "store: Wi-Fi credentials reload");
        CHECK(strcmp(ssid, "TrailNet") == 0 && strcmp(pass, "ridge-pass") == 0 && ac == 0,
              "store: Wi-Fi SSID/pass/autoconnect round-trip");
        lz_store_save_wifi("", "", 1);
        CHECK(!lz_store_load_wifi(ssid, sizeof ssid, pass, sizeof pass, &ac),
              "store: Wi-Fi forget clears saved network");
        char settings_err[64];
        CHECK(lz_store_settings_selftest(settings_err, sizeof settings_err),
              "store: settings schema migration selftest");
        lz_user_settings_t saved = {
            true, false, LZ_AIRTIME_MC_FIRST, 1, true, 63, 3, 2, 6,
            true, true, true,
        };
        saved.look = 2;                                 /* Outdoor */
        lz_store_save_settings(&saved);
        lz_user_settings_t loaded;
        memset(&loaded, 0, sizeof loaded);
        CHECK(lz_store_load_settings(&loaded) &&
                  loaded.net_mt && !loaded.net_mc &&
                  loaded.airtime == LZ_AIRTIME_MC_FIRST &&
                  loaded.tx == 1 && loaded.gps && loaded.bright == 63 &&
                  loaded.timeout == 3 && loaded.kb_light == 2 &&
                  loaded.tz_idx == 6 && loaded.clock24 && loaded.save &&
                  loaded.developer && loaded.look == 2,
              "store: settings round-trip (incl. look)");
        char node_err[64];
        CHECK(lz_store_nodes_selftest(node_err, sizeof node_err),
              "store: node DB schema migration selftest");
        lz_node_rt saved_node;
        memset(&saved_node, 0, sizeof saved_node);
        saved_node.num = 0x7c3af1d0u;
        snprintf(saved_node.id, sizeof saved_node.id, "!7c3af1d0");
        snprintf(saved_node.name, sizeof saved_node.name, "Trail Relay");
        snprintf(saved_node.shortcode, sizeof saved_node.shortcode, "TRLY");
        saved_node.net = LZ_NET_MT;
        snprintf(saved_node.role, sizeof saved_node.role, "Router");
        saved_node.snr = -5.5f;
        saved_node.batt = 92;
        saved_node.contact = true;
        saved_node.last_heard = 1700000123u;
        saved_node.pos_flags = LZ_NODE_POS_VALID | LZ_NODE_POS_ALT;
        saved_node.lat_i = 451234567;
        saved_node.lon_i = -751234567;
        saved_node.alt_m = 321;
        saved_node.telem_flags = LZ_NODE_TEL_VOLT | LZ_NODE_TEL_UPTIME;
        saved_node.voltage_mv = 4010;
        saved_node.uptime_s = 1200;
        lz_store_save_nodes(&saved_node, 1);
        FILE *nf = fopen("./nodes.db", "r");
        char hdr[32] = {0};
        bool header_ok = nf && fgets(hdr, sizeof hdr, nf) &&
                         strncmp(hdr, "v2|", 3) == 0;
        if(nf) fclose(nf);
        CHECK(header_ok, "store: node DB writes schema v2 tag");
        lz_node_rt loaded_node[2];
        memset(loaded_node, 0, sizeof loaded_node);
        int loaded_n = lz_store_load_nodes(loaded_node, 2);
        CHECK(loaded_n == 1 && loaded_node[0].num == saved_node.num &&
                  loaded_node[0].contact && loaded_node[0].pos_flags == saved_node.pos_flags &&
                  loaded_node[0].telem_flags == saved_node.telem_flags &&
                  loaded_node[0].voltage_mv == 4010 && loaded_node[0].uptime_s == 1200,
              "store: node DB v2 round-trip");
        remove("./wifi.cfg");
        remove("./nodes.db");
        remove("./settings.cfg");
        lz_store_init(NULL);
    }

    /* 10. OTA manifest diagnostics: cached metadata is bounded and fail-closed
     *     before any downloader or inactive-slot writer trusts it. */
    {
        extern void lz_store_init(const char *datadir);
        extern bool lz_store_ota_manifest_status(lz_ota_manifest_t *out);
        extern int  lz_store_ota_manifest_selftest(char *buf, int n);
        sim_reset_dir("lzdata_ota");
        sim_mkdirs("lzdata_ota/ota");
        FILE *mf = fopen("lzdata_ota/ota/manifest.json", "wb");
        if(mf) {
            fputs("{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.97.0\","
                  "\"channel\":\"beta\",\"board\":\"tdeck\","
                  "\"firmware_url\":\"https://updates.limitlezz.example/tdeck/0.97.0/firmware.bin\","
                  "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
                  "\"size\":1539920}", mf);
            fclose(mf);
        }
        lz_store_init("lzdata_ota");
        lz_ota_manifest_t ota;
        CHECK(lz_store_ota_manifest_status(&ota) && ota.valid,
              "OTA manifest status accepts cached valid manifest");
        CHECK(strcmp(ota.version, "0.97.0") == 0 && ota.size_bytes == 1539920u,
              "OTA manifest status keeps version and size");

        mf = fopen("lzdata_ota/ota/manifest.json", "wb");
        if(mf) {
            fputs("{\"schema\":\"limitlezz.ota_manifest.v1\",\"version\":\"0.97.0\","
                  "\"channel\":\"beta\",\"board\":\"tdeck\","
                  "\"firmware_url\":\"ftp://updates.example/fw.bin\","
                  "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
                  "\"size\":1539920}", mf);
            fclose(mf);
        }
        CHECK(!lz_store_ota_manifest_status(&ota) && ota.found && !ota.valid &&
              strcmp(ota.error, "bad firmware_url") == 0,
              "OTA manifest status rejects unsafe firmware URL");
        char diag[160];
        lz_store_ota_manifest_selftest(diag, sizeof diag);
        CHECK(strstr(diag, "PASS") != NULL && strstr(diag, "bad sha256") != NULL,
              "OTA manifest selftest reports parser pass");
        lz_store_init(NULL);
        sim_reset_dir("lzdata_ota");
    }
    /* 10. Device PIN verifier: stores only a bounded salted verifier for the
     *     first Phase 12 setup gate; encryption lands in later slices. */
    {
        extern void lz_store_init(const char *datadir);
        extern bool lz_store_security_status(lz_security_status_t *out);
        extern bool lz_store_security_set_pin(const char *pin, char *err, int err_cap);
        extern bool lz_store_security_check_pin(const char *pin);
        extern bool lz_store_security_clear_pin(const char *pin, char *err, int err_cap);
        extern int  lz_store_security_selftest(char *buf, int n);
        sim_reset_dir("lzdata_security");
        lz_store_init("lzdata_security");
        lz_security_status_t sec;
        CHECK(!lz_store_security_status(&sec) && !sec.configured && sec.valid,
              "security status starts with no PIN");
        char err[64] = {0};
        CHECK(!lz_store_security_set_pin("12ab", err, sizeof err) &&
              strcmp(err, "PIN must use digits only") == 0,
              "security PIN rejects non-digits");
        CHECK(lz_store_security_set_pin("123456", err, sizeof err),
              "security PIN verifier stores");
        CHECK(lz_store_security_status(&sec) && sec.configured && sec.valid &&
              sec.rounds == LZ_SECURITY_KDF_ROUNDS,
              "security status reports configured verifier");
        CHECK(lz_store_security_check_pin("123456"), "security PIN accepts correct value");
        CHECK(!lz_store_security_check_pin("000000"), "security PIN rejects wrong value");
        CHECK(!lz_store_security_clear_pin("000000", err, sizeof err) &&
              strcmp(err, "PIN rejected") == 0,
              "security clear requires correct PIN");
        CHECK(lz_store_security_clear_pin("123456", err, sizeof err),
              "security PIN verifier clears");
        CHECK(!lz_store_security_status(&sec) && !sec.configured,
              "security status returns to no PIN");
        char diag[120];
        lz_store_security_selftest(diag, sizeof diag);
        CHECK(strstr(diag, "PASS") != NULL && strstr(diag, "rounds=") != NULL,
              "security PIN selftest reports parser/KDF pass");
        lz_store_init(NULL);
        sim_reset_dir("lzdata_security");
    }

    /* 11. local app scanner: valid manifests become local apps; broken packages
    /* 9b. User settings include the app catalog source selector while still
     *      loading older settings.cfg files with the beginner-safe default. */
    /* 10. settings schema regression: current saves write v3, and older v1/v2
     * files still load with safe defaults for fields that did not exist yet. */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_save_settings(const lz_user_settings_t *s);
        extern bool lz_store_load_settings(lz_user_settings_t *s);
        remove("./settings.cfg");
        lz_store_init(".");
        lz_user_settings_t saved;
        memset(&saved, 0, sizeof saved);
        saved.net_mt = true;
        saved.airtime = LZ_AIRTIME_BALANCED;
        saved.tx = 2;
        saved.bright = 80;
        saved.timeout = 2;
        saved.tz_idx = 1;
        saved.clock24 = true;
        saved.app_source = LZ_APP_SOURCE_COMMUNITY;
        lz_store_save_settings(&saved);
        lz_user_settings_t loaded;
        memset(&loaded, 0, sizeof loaded);
        CHECK(lz_store_load_settings(&loaded), "store: settings reload");
        CHECK(loaded.app_source == LZ_APP_SOURCE_COMMUNITY &&
              loaded.airtime == LZ_AIRTIME_BALANCED && loaded.clock24,
              "store: app source setting round-trip");
        FILE *legacy = fopen("./settings.cfg", "wb");
        if(legacy) {
            fputs("3 1 0 0 3 0 74 1 0 0 0 0 0\n", legacy);
            fclose(legacy);
        }
        memset(&loaded, 0, sizeof loaded);
        CHECK(lz_store_load_settings(&loaded) &&
              loaded.app_source == LZ_APP_SOURCE_OFFICIAL,
              "store: legacy settings default to official app source");

        lz_user_settings_t s; memset(&s, 0, sizeof s);
        s.net_mt = true; s.net_mc = true; s.airtime = LZ_AIRTIME_MC_FIRST;
        s.tx = 2; s.gps = true; s.bright = 61; s.timeout = 4; s.kb_light = 1;
        s.tz_idx = 5; s.clock24 = true; s.save = true; s.developer = true; s.mc_path = 1; s.mt_preset = 9; s.mt_slot = 45;
        lz_store_save_settings(&s);

        lz_user_settings_t got; memset(&got, 0, sizeof got);
        CHECK(lz_store_load_settings(&got), "store: settings v3 reload");
        CHECK(got.net_mt && got.net_mc && got.airtime == LZ_AIRTIME_MC_FIRST &&
              got.tx == 2 && got.gps && got.bright == 61 && got.timeout == 4 &&
              got.kb_light == 1 && got.tz_idx == 5 && got.clock24 &&
              got.save && got.developer && got.mc_path == 1 && got.mt_preset == 9 && got.mt_slot == 45,
              "store: settings v3 round-trip fields");
        FILE *sf = fopen("./settings.cfg", "rb");
        char line[160] = {0};
        bool line_ok = sf && fgets(line, sizeof line, sf) != NULL;
        if(sf) fclose(sf);
        CHECK(line_ok && strcmp(line, "5 1 1 2 2 1 61 4 1 5 1 1 1 0 0 1 9 45\n") == 0,
              "store: settings save writes schema v5, path size and preset after what older firmware reads");

        sf = fopen("./settings.cfg", "wb");
        if(sf) { fputs("1 1 0 2 1 66 3 2 4 1 1\n", sf); fclose(sf); }
        memset(&got, 0, sizeof got);
        CHECK(lz_store_load_settings(&got), "store: legacy settings v1 loads");
        CHECK(got.net_mt && !got.net_mc && got.airtime == LZ_AIRTIME_DEFAULT &&
              got.tx == 2 && got.gps && got.bright == 66 && got.timeout == 3 &&
              got.kb_light == 2 && got.tz_idx == 4 && got.clock24 &&
              got.save && !got.developer,
              "store: legacy settings v1 defaults new fields");

        sf = fopen("./settings.cfg", "wb");
        if(sf) { fputs("2 0 1 1 0 44 2 1 3 0 0 1\n", sf); fclose(sf); }
        memset(&got, 0, sizeof got);
        CHECK(lz_store_load_settings(&got), "store: legacy settings v2 loads");
        CHECK(!got.net_mt && got.net_mc && got.airtime == LZ_AIRTIME_DEFAULT &&
              got.tx == 1 && !got.gps && got.bright == 44 && got.timeout == 2 &&
              got.kb_light == 1 && got.tz_idx == 3 && !got.clock24 &&
              !got.save && got.developer,
              "store: legacy settings v2 keeps developer flag");

        sf = fopen("./settings.cfg", "wb");
        if(sf) { fputs("3 1 1 99 3 0 74 1 0 0 0 0 0\n", sf); fclose(sf); }
        memset(&got, 0, sizeof got);
        CHECK(lz_store_load_settings(&got) && got.airtime == LZ_AIRTIME_DEFAULT,
              "store: settings v3 clamps unknown airtime");

        remove("./settings.cfg");
        lz_store_init(NULL);
    }

    /* 10. app package hash verification foundation for future install/update
     *     flows before staging promotion. */
    {
        extern bool lz_store_file_sha256(const char *path, char *out_hex, int out_cap,
                                         char *err, int err_cap);
        extern bool lz_store_verify_file_sha256(const char *path, const char *expected_hex,
                                                char *err, int err_cap);
        const char *abc_sha =
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        const char *zero_sha =
            "0000000000000000000000000000000000000000000000000000000000000000";
        remove("./pkg_hash.bin");
        FILE *hf = fopen("./pkg_hash.bin", "wb");
        if(hf) {
            fputs("abc", hf);
            fclose(hf);
        }
        char hash[65] = {0};
        char err[48] = {0};
        bool hash_ok = lz_store_file_sha256("./pkg_hash.bin", hash, sizeof hash,
                                            err, sizeof err);
        CHECK(hash_ok && strcmp(hash, abc_sha) == 0,
              "app package SHA256 file hash matches vector");
        CHECK(lz_store_verify_file_sha256(
                  "./pkg_hash.bin",
                  "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
                  err, sizeof err),
              "app package SHA256 verifier accepts expected hash");
        CHECK(!lz_store_verify_file_sha256("./pkg_hash.bin", zero_sha, err, sizeof err) &&
                  strcmp(err, "sha mismatch") == 0,
              "app package SHA256 verifier rejects mismatched hash");
        CHECK(!lz_store_verify_file_sha256("./pkg_hash.bin", "not-a-sha", err, sizeof err) &&
                  strcmp(err, "bad sha256") == 0,
              "app package SHA256 verifier rejects malformed hash");
        remove("./pkg_hash.bin");
    }
    /* 10. app install staging: extracted packages stay hidden until a checked
     *     staging directory is promoted into the live apps tree. */
    {
        extern void lz_store_init(const char *datadir);
        extern int  lz_store_scan_apps(lz_local_app_t *out, int cap);
        extern bool lz_store_prepare_app_install(const char *id, char *staging_path, int staging_cap,
                                                 char *live_path, int live_cap,
                                                 char *err, int err_cap);
        extern bool lz_store_promote_app_install(const char *id, const lz_app_origin_t *from, char *err, int err_cap);
        extern bool lz_store_discard_app_install(const char *id, char *err, int err_cap);

        sim_reset_dir("lzdata_appinstall");
        lz_store_init("lzdata_appinstall");
        char staging[160], live[160], err[48];
        bool prep = lz_store_prepare_app_install("weather.mesh", staging, sizeof staging,
                                                 live, sizeof live, err, sizeof err);
        CHECK(prep && strstr(staging, ".install-weather.mesh") != NULL,
              "app install staging path prepares");
        CHECK(prep && strstr(live, "apps/weather.mesh") != NULL,
              "app install live path stays in apps root");
        sim_write_install_app(staging, "weather.mesh", "Weather Mesh", "0.2.0");

        lz_local_app_t install_apps[4];
        CHECK(lz_store_scan_apps(install_apps, 4) == 0,
              "app install staging stays hidden from scanner");
        CHECK(lz_store_promote_app_install("weather.mesh", NULL, err, sizeof err),
              "app install staging promotes live package");
        int installed = lz_store_scan_apps(install_apps, 4);
        CHECK(installed == 1 && strcmp(install_apps[0].version, "0.2.0") == 0,
              "app install promoted package scans as live app");

        CHECK(lz_store_prepare_app_install("weather.mesh", staging, sizeof staging,
                                           live, sizeof live, err, sizeof err),
              "app install update staging prepares");
        sim_write_install_app(staging, "wrong.mesh", "Wrong Mesh", "9.9.9");
        CHECK(!lz_store_promote_app_install("weather.mesh", NULL, err, sizeof err) &&
                  strcmp(err, "id mismatch") == 0,
              "app install rejects staged id mismatch");
        installed = lz_store_scan_apps(install_apps, 4);
        CHECK(installed == 1 && strcmp(install_apps[0].version, "0.2.0") == 0,
              "app install failed promote leaves prior app intact");
        CHECK(lz_store_discard_app_install("weather.mesh", err, sizeof err),
              "app install staging discard succeeds");
    }
    /* 10. local app uninstall: users can delete a package while either
     *     retaining scoped data for reinstall or deleting everything. */
    {
        extern void lz_store_init(const char *datadir);
        extern int  lz_store_scan_apps(lz_local_app_t *out, int cap);
        extern int  lz_store_scan_app_issues(lz_local_app_issue_t *out, int cap);
        extern bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                                              char *err, int err_cap);
        extern bool lz_store_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                                            char *err, int err_cap);
        extern bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                                 char *err, int err_cap);
        sim_reset_dir("lzdata_appuninstall");
        sim_write_local_app("lzdata_appuninstall", "weather", "weather.mesh", "Weather Mesh",
                            "main.lua", "weather", 48, "Local weather dashboard",
                            "[\"display\",\"input\",\"storage\"]");
        lz_store_init("lzdata_appuninstall");
        lz_local_app_t apps[4];
        int an = lz_store_scan_apps(apps, 4);
        CHECK(an == 1, "local app uninstall test app scans");
        char data_path[128], err[48];
        CHECK(an == 1 && lz_store_prepare_app_data(&apps[0], data_path, sizeof data_path,
                                                   err, sizeof err),
              "local app uninstall data prepares");
        char cache_path[160];
        snprintf(cache_path, sizeof cache_path, "%s/cache.bin", data_path);
        sim_write_bytes(cache_path, 1536);

        CHECK(an == 1 && lz_store_uninstall_local_app(&apps[0], true, err, sizeof err),
              "local app uninstall can retain data");
        CHECK(lz_store_scan_apps(apps, 4) == 0,
              "local app uninstall removes live package");
        lz_local_app_issue_t issues[4];
        CHECK(lz_store_scan_app_issues(issues, 4) == 0,
              "local app retained data stays hidden from diagnostics");

        sim_write_local_app("lzdata_appuninstall", "weather", "weather.mesh", "Weather Mesh",
                            "main.lua", "weather", 48, "Local weather dashboard",
                            "[\"display\",\"input\",\"storage\"]");
        CHECK(lz_store_scan_apps(apps, 4) == 0, "app scan cache answers without reading the card");
        lz_svc_apps_rescan();   /* the package was written behind the store's back */
        an = lz_store_scan_apps(apps, 4);
        CHECK(an == 1 && lz_store_prepare_app_data(&apps[0], data_path, sizeof data_path,
                                                   err, sizeof err),
              "local app reinstall restores retained data");
        uint32_t used = 0, quota = 0;
        CHECK(an == 1 && lz_store_app_data_usage(&apps[0], &used, &quota, err, sizeof err) &&
                  used == 1536,
              "local app retained data survives reinstall");
        CHECK(an == 1 && lz_store_uninstall_local_app(&apps[0], false, err, sizeof err),
              "local app uninstall can delete data");
        CHECK(lz_store_scan_apps(apps, 4) == 0,
              "local app delete-data uninstall removes package");
    }
    /* 10. OTA boot policy: fail closed while a new image is pending verify. */
    {
        char err[64];
        CHECK(lz_ota_boot_selftest(err, sizeof err),
              "OTA boot policy selftest");
    }

    /* 11. local app scanner: valid manifests become local apps; broken packages
     *    are ignored before they can reach Home/App Store. */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_set_appfs_root(const char *root);
        extern int  lz_store_file_roots(const char **out, int cap);
        extern int  lz_store_scan_apps(lz_local_app_t *out, int cap);
        extern int  lz_store_scan_app_issues(lz_local_app_issue_t *out, int cap);
        extern bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                                              char *err, int err_cap);
        extern bool lz_store_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                                            char *err, int err_cap);
        extern bool lz_store_clear_app_data(const lz_local_app_t *app, char *err, int err_cap);
        extern bool lz_store_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out);
        extern bool lz_store_local_app_action(lz_local_app_session_t *session, int idx);
        extern void lz_store_stop_local_app(lz_local_app_session_t *session);
        sim_reset_dir("lzdata_appscan");
        sim_mkdirs("lzdata_appscan/apps/weather");
        sim_mkdirs("lzdata_appscan/apps/bad");
        sim_mkdirs("lzdata_appscan/apps/badperm");
        FILE *mf = fopen("lzdata_appscan/apps/weather/manifest.json", "wb");
        if(mf) {
            fputs("{\"id\":\"weather.mesh\",\"name\":\"Weather Mesh\",\"version\":\"0.1.0\","
                  "\"author\":\"Limitless\",\"entry\":\"main.lua\",\"icon\":\"weather\","
                  "\"hue\":48,\"api_version\":\"0.1\","
                  "\"permissions\":[\"display\",\"input\",\"storage\"],"
                  "\"summary\":\"Local weather dashboard\"}", mf);
            fclose(mf);
        }
        FILE *entry = fopen("lzdata_appscan/apps/weather/main.lua", "wb");
        if(entry) {
            fputs("-- title: Weather Mesh\n"
                  "-- status: SDK 0.1 foreground sandbox\n"
                  "-- body: Local weather dashboard\n"
                  "-- action: Refresh | Forecast refreshed #{count} | Fresh local forecast count {count} | counter:refreshes\n"
                  "return true\n", entry);
            fclose(entry);
        }
        FILE *bad = fopen("lzdata_appscan/apps/bad/manifest.json", "wb");
        if(bad) { fputs("{\"id\":\"../bad\",\"name\":\"Bad\",\"entry\":\"missing.lua\"}", bad); fclose(bad); }
        FILE *bpm = fopen("lzdata_appscan/apps/badperm/manifest.json", "wb");
        if(bpm) {
            fputs("{\"id\":\"badperm.local\",\"name\":\"Bad Perm\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"raw_radio\"]}", bpm);
            fclose(bpm);
        }
        FILE *bpe = fopen("lzdata_appscan/apps/badperm/main.lua", "wb");
        if(bpe) { fputs("return true\n", bpe); fclose(bpe); }

        lz_store_init("lzdata_appscan");
        lz_local_app_t apps[4];
        int an = lz_store_scan_apps(apps, 4);
        CHECK(an == 1, "local app scanner loads one valid manifest");
        CHECK(an == 1 && strcmp(apps[0].id, "weather.mesh") == 0, "local app scanner keeps manifest id");
        CHECK(an == 1 && strcmp(apps[0].entry, "main.lua") == 0, "local app scanner keeps safe entry");
        CHECK(an == 1 && apps[0].hue == 48, "local app scanner keeps tile hue");
        CHECK(an == 1 && strcmp(apps[0].api_version, "0.1") == 0, "local app scanner keeps API version");
        CHECK(an == 1 && (apps[0].permissions & LZ_APP_PERM_DISPLAY) &&
              (apps[0].permissions & LZ_APP_PERM_INPUT) &&
              (apps[0].permissions & LZ_APP_PERM_STORAGE) &&
              !(apps[0].permissions & LZ_APP_PERM_MESH_SEND),
              "local app scanner keeps allowlisted permissions");
        char perm_ids[96], perm_text[220], broad_text[220], none_text[64];
        lz_app_permissions_list(apps[0].permissions, perm_ids, sizeof perm_ids);
        lz_app_permissions_summary(apps[0].permissions, perm_text, sizeof perm_text);
        lz_app_permissions_summary(LZ_APP_PERM_MESH_SEND | LZ_APP_PERM_NETWORK_WIFI |
                                   LZ_APP_PERM_NOTIFICATIONS,
                                   broad_text, sizeof broad_text);
        lz_app_permissions_summary(0, none_text, sizeof none_text);
        CHECK(strstr(perm_ids, "storage") && strstr(perm_text, "own data"),
              "local app permissions get user-facing storage summary");
        CHECK(strstr(broad_text, "send mesh messages") &&
              strstr(broad_text, "Wi-Fi") &&
              strstr(broad_text, "notifications"),
              "local app permissions explain broad access requests");
        CHECK(strcmp(none_text, "No app permissions requested.") == 0,
              "local app permissions explain empty access request");
        char data_path[128], data_err[48];
        bool data_ok = an == 1 && lz_store_prepare_app_data(&apps[0], data_path, sizeof data_path,
                                                            data_err, sizeof data_err);
        CHECK(data_ok, "local app storage sandbox prepares");
        CHECK(data_ok && strstr(data_path, "weather/data") != NULL,
              "local app storage sandbox stays inside package");
        sim_write_bytes("lzdata_appscan/apps/weather/data/cache.bin", 1536);
        uint32_t used = 0, quota = 0;
        bool usage_ok = an == 1 && lz_store_app_data_usage(&apps[0], &used, &quota,
                                                           data_err, sizeof data_err);
        CHECK(usage_ok && used == 1536, "local app data quota counts bytes");
        CHECK(usage_ok && quota == LZ_LOCAL_APP_DATA_QUOTA_BYTES, "local app data quota is reported");
        lz_local_app_session_t run;
        bool run_ok = an == 1 && lz_store_start_local_app(&apps[0], &run);
        CHECK(run_ok, "local app foreground session starts");
        CHECK(run_ok && run.entry_loaded && strcmp(run.title, "Weather Mesh") == 0,
              "local app foreground session reads entry metadata");
        CHECK(run_ok && strstr(run.body, "Local weather dashboard") != NULL,
              "local app foreground session renders bounded body text");
        CHECK(run_ok && run.storage_ready && strstr(run.data_path, "weather/data") != NULL &&
              run.data_used_bytes == 1536,
              "local app foreground session keeps scoped storage");
        CHECK(run_ok && run.action_count == 1 && strcmp(run.actions[0].label, "Refresh") == 0,
              "local app foreground session exposes bounded action");
        CHECK(run_ok && run.runtime_used_bytes > 0 &&
              run.runtime_used_bytes <= run.runtime_budget_bytes &&
              run.runtime_budget_bytes == LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES,
              "local app foreground session reports runtime memory budget");
        bool action_ok = run_ok && lz_store_local_app_action(&run, 0);
        CHECK(action_ok && run.action_last == 1 &&
              strcmp(run.status, "Forecast refreshed #1") == 0 &&
              strstr(run.body, "count 1") != NULL,
              "local app foreground action updates sandbox session");
        bool action2_ok = run_ok && lz_store_local_app_action(&run, 0);
        CHECK(action2_ok && strcmp(run.status, "Forecast refreshed #2") == 0 &&
              strstr(run.body, "count 2") != NULL,
              "local app foreground storage counter persists");
        CHECK(action2_ok && run.data_used_bytes > 1536,
              "local app foreground storage counter stays in app data quota");
        lz_local_app_session_t action_fault = run;
        snprintf(action_fault.data_path, sizeof action_fault.data_path,
                 "lzdata_appscan/missing-counter-data");
        bool action_fault_ok = lz_store_local_app_action(&action_fault, 0);
        CHECK(action_fault_ok &&
                  strcmp(action_fault.fault, "action: storage write failed") == 0 &&
                  strcmp(action_fault.status, "Action failed") == 0,
              "local app foreground captures action storage faults");
        snprintf(action_fault.data_path, sizeof action_fault.data_path, "%s", run.data_path);
        bool action_recover_ok = lz_store_local_app_action(&action_fault, 0);
        CHECK(action_recover_ok && action_fault.fault[0] == 0 &&
                  strcmp(action_fault.status, "Forecast refreshed #3") == 0,
              "local app foreground clears recovered action faults");
        cf_set(".count", -1, 0);
        lz_store_local_app_action(&run, 0);
        cf_set(".count", 0, 0);
        lz_store_local_app_action(&run, 0);
        bool said = strcmp(run.fault, "action: storage write failed") == 0;
        cf_clear();
        lz_store_local_app_action(&run, 0);
        CHECK(said && strcmp(run.status, "Forecast refreshed #4") == 0,
              "local app counter that cannot be read does not start again from 0");
        lz_store_stop_local_app(&run);
        CHECK(!run.entry_loaded && run.action_count == 0 && run.data_path[0] == 0,
              "local app foreground session terminates cleanly");
        CHECK(!lz_store_local_app_action(&run, 0),
              "local app foreground actions stop after termination");
        bool clear_ok = an == 1 && lz_store_clear_app_data(&apps[0], data_err, sizeof data_err);
        CHECK(clear_ok, "local app clear data succeeds inside scoped storage");
        used = 123;
        usage_ok = an == 1 && lz_store_app_data_usage(&apps[0], &used, &quota,
                                                      data_err, sizeof data_err);
        CHECK(usage_ok && used == 0, "local app clear data resets quota usage");
        sim_write_bytes("lzdata_appscan/apps/weather/data/too-big.bin",
                        (int)LZ_LOCAL_APP_DATA_QUOTA_BYTES + 1);
        lz_local_app_session_t over;
        bool over_ok = an == 1 && lz_store_start_local_app(&apps[0], &over);
        CHECK(!over_ok && strcmp(over.error, "data quota exceeded") == 0 &&
                  strcmp(over.fault, "launch: data quota exceeded") == 0,
              "local app foreground session blocks over-quota data");
        sim_mkdirs("lzdata_appscan/apps/noinput");
        FILE *nim = fopen("lzdata_appscan/apps/noinput/manifest.json", "wb");
        if(nim) {
            fputs("{\"id\":\"noinput.local\",\"name\":\"No Input\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\"]}", nim);
            fclose(nim);
        }
        FILE *nie = fopen("lzdata_appscan/apps/noinput/main.lua", "wb");
        if(nie) {
            fputs("-- body: Display-only app\n"
                  "-- action: Press me | Should not run | Missing input permission\n", nie);
            fclose(nie);
        }
        lz_local_app_t action_apps[4];
        lz_svc_apps_rescan();
        int actn = lz_store_scan_apps(action_apps, 4);
        lz_local_app_t *noinput = NULL;
        for(int i = 0; i < actn; i++)
            if(strcmp(action_apps[i].id, "noinput.local") == 0) noinput = &action_apps[i];
        lz_local_app_session_t noinput_run;
        bool noinput_ok = noinput && lz_store_start_local_app(noinput, &noinput_run);
        CHECK(!noinput_ok && noinput && strcmp(noinput_run.error, "input permission missing") == 0,
              "local app foreground action requires input permission");
        sim_mkdirs("lzdata_appscan/apps/nostore");
        FILE *nsm = fopen("lzdata_appscan/apps/nostore/manifest.json", "wb");
        if(nsm) {
            fputs("{\"id\":\"nostore.local\",\"name\":\"No Store\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\"]}", nsm);
            fclose(nsm);
        }
        FILE *nse = fopen("lzdata_appscan/apps/nostore/main.lua", "wb");
        if(nse) {
            fputs("-- body: Input app without storage\n"
                  "-- action: Count | Count #{count} | Missing storage permission | counter:presses\n", nse);
            fclose(nse);
        }
        lz_local_app_t perm_apps[LZ_MAX_LOCAL_APPS];
        lz_svc_apps_rescan();
        int permn = lz_store_scan_apps(perm_apps, LZ_MAX_LOCAL_APPS);
        lz_local_app_t *nostore = NULL;
        for(int i = 0; i < permn; i++)
            if(strcmp(perm_apps[i].id, "nostore.local") == 0) nostore = &perm_apps[i];
        lz_local_app_session_t nostore_run;
        bool nostore_ok = nostore && lz_store_start_local_app(nostore, &nostore_run);
        CHECK(!nostore_ok && nostore && strcmp(nostore_run.error, "storage permission missing") == 0,
              "local app foreground storage action requires storage permission");
        sim_mkdirs("lzdata_appscan/apps/badcounter");
        FILE *bcm = fopen("lzdata_appscan/apps/badcounter/manifest.json", "wb");
        if(bcm) {
            fputs("{\"id\":\"badcounter.local\",\"name\":\"Bad Counter\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\",\"storage\"]}", bcm);
            fclose(bcm);
        }
        FILE *bce = fopen("lzdata_appscan/apps/badcounter/main.lua", "wb");
        if(bce) {
            fputs("-- body: Counter effect with unsafe key\n"
                  "-- action: Count | Counted | Should not run | counter:../shared\n", bce);
            fclose(bce);
        }
        sim_mkdirs("lzdata_appscan/apps/badeffect");
        FILE *bem = fopen("lzdata_appscan/apps/badeffect/manifest.json", "wb");
        if(bem) {
            fputs("{\"id\":\"badeffect.local\",\"name\":\"Bad Effect\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\"]}", bem);
            fclose(bem);
        }
        FILE *bee = fopen("lzdata_appscan/apps/badeffect/main.lua", "wb");
        if(bee) {
            fputs("-- body: Unsupported action effect\n"
                  "-- action: Raw TX | Should not run | Raw radio must fail closed | radio:raw\n", bee);
            fclose(bee);
        }
        lz_local_app_t effect_apps[LZ_MAX_LOCAL_APPS];
        lz_svc_apps_rescan();
        int effectn = lz_store_scan_apps(effect_apps, LZ_MAX_LOCAL_APPS);
        lz_local_app_t *badcounter = NULL, *badeffect = NULL;
        for(int i = 0; i < effectn; i++) {
            if(strcmp(effect_apps[i].id, "badcounter.local") == 0) badcounter = &effect_apps[i];
            if(strcmp(effect_apps[i].id, "badeffect.local") == 0) badeffect = &effect_apps[i];
        }
        lz_local_app_session_t badcounter_run;
        bool badcounter_ok = badcounter && lz_store_start_local_app(badcounter, &badcounter_run);
        CHECK(!badcounter_ok && badcounter &&
              strcmp(badcounter_run.error, "bad action effect") == 0 &&
              strcmp(badcounter_run.fault, "launch: bad action effect") == 0,
              "local app foreground rejects malformed action effects");
        lz_local_app_session_t badeffect_run;
        bool badeffect_ok = badeffect && lz_store_start_local_app(badeffect, &badeffect_run);
        CHECK(!badeffect_ok && badeffect &&
              strcmp(badeffect_run.error, "unsupported action effect") == 0,
              "local app foreground rejects unsupported action effects");
        sim_mkdirs("lzdata_appscan/apps/fatmeta");
        FILE *fmm = fopen("lzdata_appscan/apps/fatmeta/manifest.json", "wb");
        if(fmm) {
            fputs("{\"id\":\"fatmeta.local\",\"name\":\"Fat Metadata\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\",\"storage\"]}", fmm);
            fclose(fmm);
        }
        FILE *fme = fopen("lzdata_appscan/apps/fatmeta/main.lua", "wb");
        if(fme) {
            fputs("-- title: Fat Metadata\n-- status: ", fme);
            sim_fwrite_repeat(fme, 's', 63);
            fputs("\n-- body: ", fme);
            sim_fwrite_repeat(fme, 'b', 95);
            fputs("\n-- body: ", fme);
            sim_fwrite_repeat(fme, 'c', 95);
            fputs("\n-- body: ", fme);
            sim_fwrite_repeat(fme, 'd', 95);
            fputs("\n-- action: ", fme);
            sim_fwrite_repeat(fme, 'l', 23);
            fputs(" | ", fme);
            sim_fwrite_repeat(fme, 'a', 47);
            fputs(" | ", fme);
            sim_fwrite_repeat(fme, 'c', 10);
            fputs(" | counter:abcdefghijklmnopqrs\n-- action: ", fme);
            sim_fwrite_repeat(fme, 'm', 23);
            fputs(" | ", fme);
            sim_fwrite_repeat(fme, 'd', 47);
            fputs(" | ", fme);
            sim_fwrite_repeat(fme, 'e', 10);
            fputs(" | counter:tsrqponmlkjihgfedcb\n", fme);
            fclose(fme);
        }
        lz_local_app_t budget_apps[LZ_MAX_LOCAL_APPS];
        lz_svc_apps_rescan();
        int budgetn = lz_store_scan_apps(budget_apps, LZ_MAX_LOCAL_APPS);
        lz_local_app_t *fatmeta = NULL;
        for(int i = 0; i < budgetn; i++)
            if(strcmp(budget_apps[i].id, "fatmeta.local") == 0) fatmeta = &budget_apps[i];
        lz_local_app_session_t fatmeta_run;
        bool fatmeta_ok = fatmeta && lz_store_start_local_app(fatmeta, &fatmeta_run);
        CHECK(!fatmeta_ok && fatmeta &&
              strcmp(fatmeta_run.error, "runtime memory cap exceeded") == 0,
              "local app foreground session blocks runtime metadata over budget");
        CHECK(fatmeta && fatmeta_run.runtime_used_bytes > fatmeta_run.runtime_budget_bytes,
              "local app runtime budget records overage");
        sim_mkdirs("lzdata_appscan/apps/huge");
        FILE *hm = fopen("lzdata_appscan/apps/huge/manifest.json", "wb");
        if(hm) {
            fputs("{\"id\":\"huge.local\",\"name\":\"Huge Entry\",\"entry\":\"main.lua\"}", hm);
            fclose(hm);
        }
        sim_write_bytes("lzdata_appscan/apps/huge/main.lua", (int)LZ_LOCAL_APP_ENTRY_MAX + 1);
        lz_local_app_issue_t issues[4];
        lz_svc_apps_rescan();
        int in = lz_store_scan_app_issues(issues, 4);
        bool bad_id = false, bad_perm = false;
        lz_local_app_t huge_apps[LZ_MAX_LOCAL_APPS];
        int hn = lz_store_scan_apps(huge_apps, LZ_MAX_LOCAL_APPS);
        lz_local_app_t *huge = NULL;
        for(int i = 0; i < hn; i++)
            if(strcmp(huge_apps[i].id, "huge.local") == 0) huge = &huge_apps[i];
        lz_local_app_session_t huge_run;
        bool huge_ok = huge && lz_store_start_local_app(huge, &huge_run);
        CHECK(!huge_ok && huge && strcmp(huge_run.error, "entry too large") == 0,
              "local app foreground session blocks oversized entry");
        for(int i = 0; i < in; i++) {
            if(strcmp(issues[i].package, "bad") == 0 &&
               strcmp(issues[i].reason, "unsafe id") == 0) bad_id = true;
            if(strcmp(issues[i].package, "badperm") == 0 &&
               strcmp(issues[i].reason, "bad permissions") == 0) bad_perm = true;
        }
        CHECK(in == 2, "local app diagnostics report rejected packages");
        CHECK(bad_id, "local app diagnostics explain unsafe id");
        CHECK(bad_perm, "local app diagnostics explain bad permissions");
        lz_store_init(NULL);
        lz_store_set_appfs_root(NULL);
        sim_reset_dir("lzdata_appscan");
    }

    /* 12. service-level SDK token injection: dynamic read-only values are
     *     expanded only when the matching permissions are declared. */
    {
        extern void lz_store_init(const char *datadir);
        sim_reset_dir("lzdata_apptokens");
        sim_mkdirs("lzdata_apptokens/apps/status");
        FILE *mf = fopen("lzdata_apptokens/apps/status/manifest.json", "wb");
        if(mf) {
            fputs("{\"id\":\"status.local\",\"name\":\"Status Card\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\",\"storage\",\"system_time\",\"battery\"]}",
                  mf);
            fclose(mf);
        }
        FILE *entry = fopen("lzdata_apptokens/apps/status/main.lua", "wb");
        if(entry) {
            fputs("-- status: Opened at {time}\n"
                  "-- body: Battery {battery} at {time}\n"
                  "-- action: Refresh | Refreshed {time} | Battery {battery} count {count} | counter:refreshes\n",
                  entry);
            fclose(entry);
        }
        sim_mkdirs("lzdata_apptokens/apps/notime");
        FILE *ntm = fopen("lzdata_apptokens/apps/notime/manifest.json", "wb");
        if(ntm) {
            fputs("{\"id\":\"notime.local\",\"name\":\"No Time\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\"]}", ntm);
            fclose(ntm);
        }
        FILE *nte = fopen("lzdata_apptokens/apps/notime/main.lua", "wb");
        if(nte) { fputs("-- body: Needs {time}\n", nte); fclose(nte); }
        sim_mkdirs("lzdata_apptokens/apps/nobattery");
        FILE *nbm = fopen("lzdata_apptokens/apps/nobattery/manifest.json", "wb");
        if(nbm) {
            fputs("{\"id\":\"nobattery.local\",\"name\":\"No Battery\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\",\"system_time\"]}", nbm);
            fclose(nbm);
        }
        FILE *nbe = fopen("lzdata_apptokens/apps/nobattery/main.lua", "wb");
        if(nbe) { fputs("-- body: Needs {battery}\n", nbe); fclose(nbe); }
        sim_mkdirs("lzdata_apptokens/apps/notifier");
        FILE *nfm = fopen("lzdata_apptokens/apps/notifier/manifest.json", "wb");
        if(nfm) {
            fputs("{\"id\":\"notify.local\",\"name\":\"Notifier\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\",\"notifications\"]}", nfm);
            fclose(nfm);
        }
        FILE *nfe = fopen("lzdata_apptokens/apps/notifier/main.lua", "wb");
        if(nfe) {
            fputs("-- body: Permissioned app notification\n"
                  "-- action: Alert | Notification sent | Feedback service recorded it | notify:Field alert ready\n",
                  nfe);
            fclose(nfe);
        }
        sim_mkdirs("lzdata_apptokens/apps/nonotify");
        FILE *nnm = fopen("lzdata_apptokens/apps/nonotify/manifest.json", "wb");
        if(nnm) {
            fputs("{\"id\":\"nonotify.local\",\"name\":\"No Notify\",\"entry\":\"main.lua\","
                  "\"permissions\":[\"display\",\"input\"]}", nnm);
            fclose(nnm);
        }
        FILE *nne = fopen("lzdata_apptokens/apps/nonotify/main.lua", "wb");
        if(nne) {
            fputs("-- body: Missing notification permission\n"
                  "-- action: Alert | Notification sent | Should not route | notify:Denied alert\n",
                  nne);
            fclose(nne);
        }

        lz_svc_init("lzdata_apptokens", false);
        lz_svc_set_time(1781274180);
        lz_local_app_t apps[LZ_MAX_LOCAL_APPS];
        int an = lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS);
        lz_local_app_t *status = NULL, *notime = NULL, *nobattery = NULL;
        lz_local_app_t *notify = NULL, *nonotify = NULL;
        for(int i = 0; i < an; i++) {
            if(strcmp(apps[i].id, "status.local") == 0) status = &apps[i];
            if(strcmp(apps[i].id, "notime.local") == 0) notime = &apps[i];
            if(strcmp(apps[i].id, "nobattery.local") == 0) nobattery = &apps[i];
            if(strcmp(apps[i].id, "notify.local") == 0) notify = &apps[i];
            if(strcmp(apps[i].id, "nonotify.local") == 0) nonotify = &apps[i];
        }
        lz_local_app_session_t run;
        bool run_ok = status && lz_svc_start_local_app(status, &run);
        CHECK(run_ok && strstr(run.status, "{time}") == NULL &&
              strstr(run.body, "{battery}") == NULL && strstr(run.body, "87%") != NULL,
              "local app SDK tokens expand with declared permissions");
        bool action_ok = run_ok && lz_svc_local_app_action(&run, 0);
        CHECK(action_ok && strstr(run.status, "{time}") == NULL &&
              strstr(run.body, "87%") != NULL && strstr(run.body, "count 1") != NULL,
              "local app SDK tokens expand after foreground action");
        lz_local_app_session_t denied_time;
        bool denied_time_ok = notime && lz_svc_start_local_app(notime, &denied_time);
        CHECK(!denied_time_ok && notime && strcmp(denied_time.error, "time permission missing") == 0,
              "local app SDK time token requires system_time permission");
        lz_local_app_session_t denied_battery;
        bool denied_battery_ok = nobattery && lz_svc_start_local_app(nobattery, &denied_battery);
        CHECK(!denied_battery_ok && nobattery &&
              strcmp(denied_battery.error, "battery permission missing") == 0,
              "local app SDK battery token requires battery permission");
        lz_feedback_status_t fb_before, fb_after;
        lz_svc_feedback_status(&fb_before);
        lz_local_app_session_t notify_run;
        bool notify_ok = notify && lz_svc_start_local_app(notify, &notify_run);
        bool notify_action_ok = notify_ok && lz_svc_local_app_action(&notify_run, 0);
        lz_svc_feedback_status(&fb_after);
        CHECK(notify_action_ok &&
              fb_after.request_count == fb_before.request_count + 1 &&
              strcmp(fb_after.last_source, "Notifier") == 0 &&
              strcmp(fb_after.last_title, "Alert") == 0 &&
              strcmp(fb_after.last_body, "Field alert ready") == 0,
              "local app notification action routes through feedback service");
        lz_local_app_session_t nonotify_run;
        bool nonotify_ok = nonotify && lz_svc_start_local_app(nonotify, &nonotify_run);
        CHECK(!nonotify_ok && nonotify &&
              strcmp(nonotify_run.error, "notifications permission missing") == 0,
              "local app notification action requires notifications permission");
        char fb_diag[180], fb_test[120];
        int fb_diag_n = lz_svc_feedback_diag(fb_diag, sizeof fb_diag);
        int fb_test_ok = lz_svc_feedback_selftest(fb_test, sizeof fb_test);
        CHECK(fb_diag_n > 0 && strstr(fb_diag, "feedback: ready") != NULL,
              "feedback diagnostics report service status");
        CHECK(fb_test_ok == 1 && strstr(fb_test, "PASS") != NULL,
              "feedback selftest records a notification request");
        lz_store_init(NULL);
        sim_reset_dir("lzdata_apptokens");
    }

    /* 13. appfs root support: apps can be discovered from appfs even when
     *     SD-backed persistence is absent, and Files can expose both roots. */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_set_appfs_root(const char *root);
        extern int  lz_store_scan_apps(lz_local_app_t *out, int cap);
        extern int  lz_store_file_roots(const char **out, int cap);
        sim_reset_dir("lzdata_appfsroot");
        sim_mkdirs("lzdata_appfsroot/local");
        sim_seed_appfs("lzdata_appfsroot");

        lz_store_init(NULL);
        lz_store_set_appfs_root("lzdata_appfsroot/appfs");
        lz_local_app_t apps[4];
        int an = lz_store_scan_apps(apps, 4);
        CHECK(an == 1 && strcmp(apps[0].id, "calc.local") == 0,
              "appfs-only scanner loads local app");
        const char *roots[3];
        int rn = lz_store_file_roots(roots, 3);
        CHECK(rn == 1 && strcmp(roots[0], "lzdata_appfsroot/appfs") == 0,
              "appfs-only Files root is exposed");

        lz_store_init("lzdata_appfsroot/local");
        rn = lz_store_file_roots(roots, 3);
        CHECK(rn == 2, "Files exposes SD/local and appfs roots");
        lz_store_set_appfs_root(NULL);
        lz_store_init(NULL);
        sim_reset_dir("lzdata_appfsroot");
    }

    /* 12. MeshCore companion v0 line surface: snapshot helpers emit stable
     *     markers and send through the service boundary. */
    {
        lz_svc_init(NULL, false);
        uint8_t pub[32] = {0};
        pub[0] = 0x42;
        lz_core_on_mc_node(pub, "CompanionPeer", 1, -7.5f);
        lz_core_on_mc_channel_text("CompanionPeer", "public hello", -7.5f);
        lz_core_on_mc_dm(pub, "CompanionPeer", "dm hello", -7.5f);
        char hello[180], status[220], nodes[420], threads[520];
        lz_svc_mc_companion_hello(hello, sizeof hello);
        lz_svc_mc_companion_status(status, sizeof status);
        lz_svc_mc_companion_nodes(nodes, sizeof nodes);
        lz_svc_mc_companion_threads(threads, sizeof threads);
        CHECK(strstr(hello, "mccomp: hello v0") != NULL,
              "MeshCore companion v0 hello reports protocol");
        CHECK(strstr(status, "nodes=1") != NULL && strstr(status, "threads=2") != NULL,
              "MeshCore companion v0 status counts snapshots");
        CHECK(strstr(nodes, "CompanionPeer") != NULL && strstr(nodes, "dm=yes") != NULL,
              "MeshCore companion v0 node snapshot lists messageable peer");
        CHECK(strstr(threads, "public hello") != NULL && strstr(threads, "dm hello") != NULL,
              "MeshCore companion v0 thread snapshot lists public and DM threads");
        CHECK(lz_svc_mc_companion_send_public("public from companion"),
              "MeshCore companion v0 public send uses service boundary");
        CHECK(lz_svc_mc_companion_send_dm("CompanionPeer", "dm from companion"),
              "MeshCore companion v0 DM send uses service boundary");
        char mc0[900], proto[120];
        bool mc0_exit = false;
        lz_svc_mc_companion_handle_line("MC0 1 HELLO proto=0 app=selftest", mc0, sizeof mc0, &mc0_exit);
        const char *nodes_rev_s = strstr(mc0, "nodes_rev=");
        const char *messages_rev_s = strstr(mc0, "messages_rev=");
        CHECK(strstr(mc0, "MC0 1 OK proto=0") != NULL && strstr(mc0, "caps=") != NULL &&
              nodes_rev_s != NULL && messages_rev_s != NULL,
              "MeshCore MC0 HELLO reports protocol capabilities");
        lz_svc_mc_companion_handle_line("MC0 2 STATUS", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 2 OK") != NULL && strstr(mc0, "nodes=1") != NULL &&
              strstr(mc0, "threads=2") != NULL && strstr(mc0, "events=off") != NULL,
              "MeshCore MC0 STATUS counts snapshots and event state");
        lz_svc_mc_companion_handle_line("MC0 3 NODES since=0 limit=5", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 3 BEGIN type=nodes") != NULL &&
              strstr(mc0, "rev=") != NULL &&
              strstr(mc0, "name=CompanionPeer") != NULL &&
              strstr(mc0, "MC0 3 END type=nodes") != NULL,
              "MeshCore MC0 NODES snapshot lists peer with revision");
        lz_svc_mc_companion_handle_line("MC0 4 NODES since=999999 limit=5", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "count=0") != NULL && strstr(mc0, "rev=") != NULL,
              "MeshCore MC0 NODES since current revision returns empty snapshot");
        lz_svc_mc_companion_handle_line("MC0 5 THREADS", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 5 BEGIN type=threads") != NULL &&
              strstr(mc0, "text=CompanionPeer%3A%20public%20hello") != NULL &&
              strstr(mc0, "text=dm%20hello") != NULL,
              "MeshCore MC0 THREADS snapshot lists encoded thread text");
        lz_svc_mc_companion_handle_line("MC0 6 EVENTS mode=on types=nodes,messages,tx", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 6 OK events=on") != NULL &&
              strstr(mc0, "types=nodes,messages,tx") != NULL,
              "MeshCore MC0 EVENTS enables typed streaming");
        lz_core_on_mc_channel_text("CompanionPeer", "event hello", -7.5f);
        char ev[360];
        lz_svc_mc_companion_drain_events(ev, sizeof ev);
        CHECK(strstr(ev, "MC0 EVT") != NULL && strstr(ev, "rx_public") != NULL &&
              strstr(ev, "event%20hello") != NULL,
              "MeshCore MC0 event drain emits enabled message events");
        lz_svc_mc_companion_handle_line("MC0 7 SEND_PUBLIC text=mc0%20public client_mid=pc-1", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 7 OK accepted=1") != NULL &&
              strstr(mc0, "event_seq=") != NULL &&
              strstr(mc0, "client_mid=pc-1") != NULL,
              "MeshCore MC0 SEND_PUBLIC uses service boundary");
        lz_svc_mc_companion_drain_events(ev, sizeof ev);
        CHECK(strstr(ev, "tx_status") != NULL && strstr(ev, "client_mid=pc-1") != NULL,
              "MeshCore MC0 SEND_PUBLIC emits queued tx_status event");
        lz_svc_mc_companion_handle_line("MC0 8 SEND_DM to_name=companionpeer text=mc0%20dm", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 8 OK accepted=1") != NULL,
              "MeshCore MC0 SEND_DM uses service boundary");
        lz_svc_mc_companion_handle_line("MC0 9 EVENTS mode=off", mc0, sizeof mc0, &mc0_exit);
        CHECK(strstr(mc0, "MC0 9 OK events=off") != NULL,
              "MeshCore MC0 EVENTS disables streaming");
        lz_svc_mc_companion_handle_line("MC0 10 EXIT", mc0, sizeof mc0, &mc0_exit);
        CHECK(mc0_exit && strstr(mc0, "state=detached") != NULL,
              "MeshCore MC0 EXIT returns to console");
        lz_svc_mc_companion_selftest(proto, sizeof proto);
        CHECK(strstr(proto, "PASS") != NULL, "MeshCore MC0 protocol selftest passes");
    }

    /* 13. MeshCore Public-channel GRP_TXT: decode a known reference vector,
    /* 14. MeshCore Public-channel GRP_TXT: decode a known reference vector,
     *    reject a wrong key (MAC), and round-trip an encode. Vector generated
     *    against the documented scheme (AES-128-ECB + HMAC-SHA256 trunc-2). */
    {
        /* on-air frame: header(GRP_TXT|FLOOD)=0x15, path_len=0, then
         * [chash 0x11][mac 99 04][ciphertext 32B] -> "Alice: hello mesh" */
        static const uint8_t gframe[] = {
            0x15, 0x00,
            0x11, 0x99, 0x04,
            0xb0,0xf3,0xee,0x44,0xb9,0x2e,0x56,0xc5,0x41,0x80,0x6d,0x64,0x1b,0x02,0x4a,0x58,
            0x5b,0xe4,0xe2,0x76,0x1c,0x62,0xb2,0x46,0x4f,0xd9,0xdd,0xf4,0x22,0xcd,0x3f,0xd3 };
        mc_pkt_t gp;
        CHECK(mc_parse(gframe, (int)sizeof gframe, &gp), "MeshCore frame parses");
        CHECK(gp.payload_type == MC_PAYLOAD_GRP_TXT, "MeshCore payload type GRP_TXT");
        CHECK(mc_group_channel_hash(&gp) == MC_PUBLIC_CHANNEL_HASH, "MeshCore Public channel hash 0x11");
        mc_group_msg_t gm;
        CHECK(mc_group_decode(&gp, MC_PUBLIC_SECRET, &gm), "MeshCore GRP_TXT decodes + MAC ok");
        CHECK(gm.timestamp == 0x6843B2A0u, "MeshCore GRP_TXT timestamp");
        CHECK(strcmp(gm.sender, "Alice") == 0, "MeshCore GRP_TXT sender parsed");
        CHECK(strcmp(gm.text, "hello mesh") == 0, "MeshCore GRP_TXT text parsed");
        uint8_t wrong[16]; memset(wrong, 0x11, sizeof wrong);
        mc_group_msg_t gbad;
        CHECK(!mc_group_decode(&gp, wrong, &gbad), "MeshCore GRP_TXT wrong key rejected (MAC)");
        /* encode -> parse -> decode round-trip */
        uint8_t out[128];
        int ol = mc_group_encode(out, sizeof out, MC_PUBLIC_SECRET, 0x12345678u, "Bob", "hi there");
        CHECK(ol > 5, "MeshCore GRP_TXT encodes");
        mc_pkt_t rp; mc_group_msg_t rm;
        CHECK(mc_parse(out, ol, &rp) && mc_group_decode(&rp, MC_PUBLIC_SECRET, &rm),
              "MeshCore GRP_TXT round-trip decodes");
        CHECK(rm.timestamp == 0x12345678u && strcmp(rm.sender, "Bob") == 0 &&
              strcmp(rm.text, "hi there") == 0, "MeshCore GRP_TXT round-trip fields");
        /* the path byte: bits 0-5 = hops, none yet; bits 6-7 = bytes per repeater - 1. tests/radio_bus has it on the air */
        for(int mode = 0; mode < 3; mode++) {
            static const uint8_t WANT[3] = { 0x00, 0x40, 0x80 };
            uint8_t to_all[200], near[2] = { MC_PAYLOAD_ADVERT << MC_TYPE_SHIFT | MC_ROUTE_DIRECT, 0 };
            memcpy(to_all, out, (size_t)ol);
            mc_set_path_mode(to_all, mode);
            mc_set_path_mode(near, mode);
            CHECK(to_all[0] == 0x15 && to_all[1] == WANT[mode] && near[1] == 0 && mc_parse(to_all, ol, &rp) &&
                  mc_group_decode(&rp, MC_PUBLIC_SECRET, &rm) && strcmp(rm.text, "hi there") == 0,
                  "MeshCore path size: in floods only, and they can be read");
        }
        uint8_t way[200] = { out[0], 0x83, 1, 2, 3, 4, 5, 6, 7, 8, 9 };           /* came through three repeaters */
        memcpy(way + 11, out + 2, (size_t)ol - 2);
        CHECK(mc_parse(way, ol + 9, &rp) && rp.payload == way + 11 && rp.relay == 0x070809 &&
              mc_group_decode(&rp, MC_PUBLIC_SECRET, &rm) && strcmp(rm.text, "hi there") == 0,
              "MeshCore path 0x83: nine bytes, the last three are the repeater");
    }

    /* 15. MeshCore DM (TXT_MSG): ECDH derive (vs orlp/standard reference) then a
     *     full encode->parse->decode round-trip + ACK match + MAC tamper check. */
    {
        uint8_t seedA[32], pubA[32], pubB[32], ref[32];
        #define HX(s,b) do{ const char*h=(s); for(int i=0;i<32;i++){unsigned v;sscanf(h+i*2,"%2x",&v);(b)[i]=(uint8_t)v;} }while(0)
        HX("18469d6140447f77de13cd8d761e605431f52269fbff43b0925752ed9e674543", seedA);
        HX("269a00cc46663e159ec2b90132e584743ebd3324910199e72ac09fff54c4a64d", pubA);
        HX("1013c0e1ff475a1cd1afaf7e2c2d4a396acec5b650dbe24696a21711d8405ab0", pubB);
        HX("75335905e5b18ec51967d9a1db1c76187cfc0a537a5b9ac5dfc1eacc6db37653", ref);
        #undef HX
        uint8_t sh[32];
        mc_ed25519_dh(sh, pubB, seedA);
        CHECK(memcmp(sh, ref, 32) == 0, "MeshCore DM ECDH matches MeshCore/standard reference");

        uint8_t ack[4], frame[160];
        int fl = mc_dm_encode(frame, sizeof frame, sh, pubB[0], pubA[0], 0x6843B2A0u,
                              MC_TXT_TYPE_PLAIN, 0, "hi cedar from limit", pubA, ack);
        CHECK(fl > 6, "MeshCore DM encodes");
        mc_pkt_t dp; mc_dm_msg_t dm;
        CHECK(mc_parse(frame, fl, &dp) && dp.payload_type == MC_PAYLOAD_TXT_MSG, "MeshCore DM parses (TXT_MSG)");
        CHECK(mc_dm_decode(&dp, sh, &dm), "MeshCore DM decodes + MAC ok");
        CHECK(dm.timestamp == 0x6843B2A0u && dm.txt_type == 0 && dm.attempt == 0 &&
              dm.src_hash == pubA[0] && strcmp(dm.text, "hi cedar from limit") == 0,
              "MeshCore DM fields (no name prefix)");
        uint8_t ack_r[4];                        /* recipient recomputes from decoded fields + sender pub */
        mc_dm_ack4(ack_r, dm.timestamp, (uint8_t)((dm.txt_type<<2)|dm.attempt), dm.text, pubA);
        CHECK(memcmp(ack, ack_r, 4) == 0, "MeshCore DM ACK checksum matches (sender vs recipient)");
        frame[7] ^= 0x40;                        /* corrupt a ciphertext byte */
        mc_pkt_t dp2; mc_dm_msg_t dm2;
        CHECK(mc_parse(frame, fl, &dp2) && !mc_dm_decode(&dp2, sh, &dm2), "MeshCore DM MAC rejects tampering");
    }

    /* 14. universal search: pure-logic match scoring over the result kinds */
    {
        extern bool lz_search_selftest(char *err, int err_cap);
        char serr[96];
        CHECK(lz_search_selftest(serr, sizeof serr), "search: scoring selftest");
    }

    /* 15. sdk tile palette: color names map to liquid tile colors */
    {
        extern int lz_app_color_hue(const char *name);
        CHECK(lq_tile_for_hue(lz_app_color_hue("orange")) == LQ_TILE_ORANGE && lq_tile_for_hue(lz_app_color_hue("Teal")) == LQ_TILE_TEAL &&
              lq_tile_for_hue(lz_app_color_hue("pink")) == LQ_TILE_PINK && lq_tile_for_hue(lz_app_color_hue("violet")) == LQ_TILE_VIOLET &&
              lq_tile_for_hue(lz_app_color_hue("purple")) == LQ_TILE_PURPLE && lq_tile_for_hue(lz_app_color_hue("blue")) == LQ_TILE_BLUE &&
              lq_tile_for_hue(lz_app_color_hue("cyan")) == LQ_TILE_CYAN && lq_tile_for_hue(lz_app_color_hue("green")) == LQ_TILE_GREEN &&
              lq_tile_for_hue(lz_app_color_hue("amber")) == LQ_TILE_AMBER && lq_tile_for_hue(lz_app_color_hue("red")) == LQ_TILE_RED &&
              lq_tile_for_hue(lz_app_color_hue("slate")) == LQ_TILE_SLATE && lz_app_color_hue("nope") == -2,
              "sdk: tile palette color names map to tiles");
    }

    /* 16. app list cache: every writer drops it, nothing else reads the card */
    {
        extern void lz_store_init(const char *datadir);
        extern void lz_store_set_appfs_root(const char *root);
        extern bool lz_store_prepare_app_install(const char *id, char *staging_path, int staging_cap,
                                                 char *live_path, int live_cap, char *err, int err_cap);
        extern bool lz_store_promote_app_install(const char *id, const lz_app_origin_t *from, char *err, int err_cap);
        extern bool lz_store_discard_app_install(const char *id, char *err, int err_cap);
        const char *perms = "[\"display\",\"input\",\"storage\"]";
        #define ADD_APP(dir) sim_write_local_app("lzdata_appcache", dir, dir ".local", dir, "main.lua", \
                                                 "weather", 48, "cache test", perms)
        sim_reset_dir("lzdata_appcache");
        ADD_APP("one");
        lz_store_init("lzdata_appcache");
        lz_local_app_t apps[LZ_MAX_LOCAL_APPS];
        char staging[160], err[48];
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 1, "app cache: first scan");
        ADD_APP("two");
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 1, "app cache: second scan comes from RAM");
        lz_svc_apps_rescan();
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 2 && lz_svc_scan_apps(apps, 1) == 1,
              "app cache: forced rescan, and a small buffer is respected");
        lz_store_prepare_app_install("new.mesh", staging, sizeof staging, NULL, 0, err, sizeof err);
        sim_write_install_app(staging, "new.mesh", "New", "1.0.0");
        lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS);
        CHECK(lz_store_promote_app_install("new.mesh", NULL, err, sizeof err) &&
                  lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 3, "app cache: install shows up");
        CHECK(lz_svc_uninstall_local_app(&apps[0], true, err, sizeof err) &&
                  lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 2, "app cache: uninstall shows up");
        ADD_APP("three");
        lz_store_discard_app_install("new.mesh", err, sizeof err);
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 3, "app cache: discard drops it");
        ADD_APP("four");
        CHECK(lz_svc_clear_app_data(&apps[0], err, sizeof err) || err[0], "app cache: clear data runs");
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 4, "app cache: clear data drops it");
        sim_seed_appfs("lzdata_appcache");
        lz_store_set_appfs_root("lzdata_appcache/appfs");
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 5, "app cache: appfs mount shows up");
        lz_store_set_appfs_root(NULL);
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 4, "app cache: appfs unmount shows up");
        lz_store_init(NULL);
        CHECK(lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == 0, "app cache: store change drops it");
        #undef ADD_APP
        sim_reset_dir("lzdata_appcache");
    }

    /* 17. redraw coalescing: bursts draw once, the last change is never lost */
    {
        lz_svc_init(NULL, false);
        lz_svc_set_dirty_cb(count_redraw);
        lz_svc_ui_drawn();
        SDL_Delay(260);
        g_redraws = 0;
        for(int i = 0; i < 5; i++) lz_core_on_text(0x31, LZ_BROADCAST, "burst", 1, -5.0f);
        CHECK(g_redraws == 0, "redraw: packets never draw by themselves");
        for(int i = 0; i < 5; i++) lz_svc_ui_poll(false);
        CHECK(g_redraws == 1, "redraw: a burst draws once");
        lz_core_on_text(0x31, LZ_BROADCAST, "late", 1, -5.0f);
        lz_svc_ui_poll(false);
        CHECK(g_redraws == 1, "redraw: background changes keep their distance");
        SDL_Delay(260);
        lz_svc_ui_poll(true);
        CHECK(g_redraws == 1, "redraw: waits while a finger is down");
        lz_svc_ui_poll(false);
        CHECK(g_redraws == 2, "redraw: the trailing change is drawn");
        lz_core_on_battery(0x31, 50);
        SDL_Delay(260);
        lz_svc_ui_poll(false);
        CHECK(g_redraws == 2, "redraw: node facts wait longer than messages");
        lz_svc_send_text(lz_svc_channel_thread(), "mine");
        lz_svc_ui_poll(true);
        CHECK(g_redraws == 3, "redraw: the user's own message shows at once");
        lz_core_on_text(0x31, LZ_BROADCAST, "x", 1, -5.0f);
        lz_svc_ui_drawn();
        SDL_Delay(260);
        CHECK(!lz_svc_ui_poll(false), "redraw: a screen that rebuilt itself owes nothing");
        lz_svc_set_dirty_cb(NULL);
    }

    /* 18. delayed saves: messages are on the card at once, the rest follows */
    {
        extern void lz_store_init(const char *datadir);
        extern int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
        extern int  lz_store_load_nodes(lz_node_rt *out, int cap);
        extern int  lz_store_load_threads(lz_thread_rt *out, int cap);
        extern int  lz_store_save_nodes_step(const lz_node_rt *nodes, int n, int lines);
        extern void lz_store_append(const char *addr, const lz_msg_rt *m);
        extern bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id, uint32_t new_pkt_id,
                                             uint8_t status, uint8_t retries, uint8_t fail_reason);
        const char *dir = "lzdata_saves", *peer = "!00000042";
        static lz_msg_rt ring[LZ_TAIL_MAX];
        static lz_node_rt nds[LZ_MAX_NODES];
        static lz_thread_rt ths[LZ_MAX_THREADS];
        sim_reset_dir(dir); sim_mkdirs(dir);
        lz_svc_init(dir, false);
        uint32_t me = lz_svc_identity()->num;
        lz_core_on_text(0x42, me, "first", 0, -5.0f);
        lz_core_on_text(0x42, me, "second", 0, -5.0f);
        lz_store_init(dir);                                     /* = power cut here */
        CHECK(lz_store_load_tail(peer, ring, LZ_TAIL_MAX) == 2 && strcmp(ring[1].text, "second") == 0,
              "saves: messages are stored on arrival");
        CHECK(lz_store_load_threads(ths, LZ_MAX_THREADS) >= 1, "saves: a new chat is indexed at once");

        /* index left one message behind: the next boot catches up */
        lz_svc_flush();
        lz_svc_open_thread(lz_svc_thread_for_node(lz_svc_node_by_num(0x42)));
        lz_svc_flush();
        lz_msg_rt lost = { .ts = lz_svc_epoch() + 60 };
        snprintf(lost.text, sizeof lost.text, "after the index");
        lz_store_append(peer, &lost);
        lz_svc_init(dir, false);
        lz_thread_rt *t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42));
        CHECK(t && t->unread == 1 && strcmp(t->last_text, "after the index") == 0,
              "saves: a message newer than the index is unread after reboot");

        /* staged boot: the same catch-up, one chat per step, with the UI running */
        lz_svc_open_thread(t);
        lz_svc_flush();
        lz_msg_rt sent = { .self = true, .ts = lz_svc_epoch() + 120, .status = LZ_MSG_DELIVERED, .pkt_id = 0x70000000 };
        snprintf(sent.text, sizeof sent.text, "mine");
        lz_store_append(peer, &sent);
        lost.ts = sent.ts + 1;
        lz_store_append(peer, &lost);
        lz_svc_init_core(dir, false);
        t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42));
        CHECK(t && t->unread == 0, "boot steps: chats are listed before their history is read");
        CHECK(lz_svc_init_history_step() && t->unread == 1, "boot steps: history step catches up");
        while(lz_svc_init_history_step()) {}
        CHECK(t->unread == 1 && !lz_svc_init_history_step(), "boot steps: history ends and counts once");
        lz_svc_init_core(dir, false);                           /* again, sending before the steps ran */
        t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42));
        lz_svc_open_thread(t);
        lz_svc_send_text(t, "early");
        {
            int k = lz_store_load_tail(peer, ring, LZ_TAIL_MAX);
            CHECK(k > 0 && strcmp(ring[k - 1].text, "early") == 0 && ring[k - 1].pkt_id && ring[k - 1].pkt_id != 0x70000000,
                  "boot steps: an early message still gets a fresh packet id");
            CHECK(t->unread == 0, "boot steps: an open chat stays read");
        }
        {   /* the backend only queues: a later radio failure must reach the message */
            const lz_msg_rt *tl; int k;
            lz_svc_open_thread(lz_svc_channel_thread());
            lz_svc_send_text(lz_svc_channel_thread(), "queued");
            k = lz_svc_tail(&tl);
            CHECK(k > 0 && tl[k - 1].pkt_id && tl[k - 1].status == LZ_MSG_NONE, "tx queue: a queued channel message looks sent");
            lz_core_on_tx_failed(tl[k - 1].pkt_id);
            CHECK(tl[k - 1].status == LZ_MSG_FAILED && tl[k - 1].fail_reason == LZ_FAIL_RADIO_SEND,
                  "tx queue: a failed send shows on the message");
            k = lz_store_load_tail("longfast", ring, LZ_TAIL_MAX);
            CHECK(k > 0 && ring[k - 1].status == LZ_MSG_FAILED, "tx queue: ...and is stored");
            lz_core_on_tx_failed(0x12345678);       /* not ours: ignored */
            CHECK(lz_svc_resend(k - 1) && tl[k - 1].status == LZ_MSG_NONE, "tx queue: a failed channel message can be sent again");
        }
        {   /* DMs without an answer: repeated with the same id, so a receiver that got
             * one copy drops the others, and an answer to any of them counts */
            extern void sim_backend_mute(bool on);
            extern int  sim_backend_sends(uint32_t *last_id);
            const lz_msg_rt *tl; int k; uint32_t id, first;
            #define DM_STATE() (k = lz_svc_tail(&tl), tl[k - 1].status)
            #define PASS(ms) do { g_tick_skip += (ms); lz_svc_loop(); } while(0)
            t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42));
            lz_svc_open_thread(t);
            sim_backend_mute(true);
            lz_svc_send_text(t, "one");
            sim_backend_sends(&first);
            PASS(8000);  CHECK(sim_backend_sends(NULL) == 1, "dm: no repeat before 8.2 s");
            PASS(400);   CHECK(sim_backend_sends(&id) == 2 && id == first, "dm: first repeat, same packet id");
            PASS(9900);  CHECK(sim_backend_sends(NULL) == 2, "dm: second wait is 10 s");
            PASS(300);   CHECK(sim_backend_sends(&id) == 3 && id == first, "dm: second repeat, same packet id");
            PASS(9900);  CHECK(DM_STATE() == LZ_MSG_SENDING, "dm: still waiting for an answer to the last one");
            PASS(300);   CHECK(DM_STATE() == LZ_MSG_FAILED && tl[k - 1].fail_reason == LZ_FAIL_RETRY_LIMIT && sim_backend_sends(NULL) == 3,
                               "dm: failed after three sends, 29 s");
            lz_svc_open_thread(lz_svc_channel_thread());
            lz_core_on_ack(0x42, first);
            lz_svc_open_thread(t);
            CHECK(DM_STATE() == LZ_MSG_DELIVERED, "dm: an answer after giving up still counts, also with the chat closed");

            sim_backend_mute(true);
            lz_svc_send_text(t, "two");
            sim_backend_sends(&first);
            PASS(8400); lz_core_on_ack(0x42, first); PASS(60000);
            CHECK(DM_STATE() == LZ_MSG_DELIVERED && sim_backend_sends(NULL) == 2, "dm: late answer to the first try ends it");

            sim_backend_mute(true);
            lz_svc_send_text(t, "three");
            sim_backend_sends(&first);
            lz_core_on_echo(first, 0x77);
            PASS(19000); CHECK(sim_backend_sends(NULL) == 1, "dm: relayed by a neighbour: waits 20 s");
            PASS(1500);  CHECK(sim_backend_sends(&id) == 2 && id == first, "dm: ...then one repeat");
            lz_core_on_echo(first, 0x77);
            PASS(20500); CHECK(sim_backend_sends(NULL) == 2 && DM_STATE() == LZ_MSG_FAILED, "dm: ...and only one");
            CHECK(lz_svc_resend(k - 1) && sim_backend_sends(&id) == 3 && id != first && tl[k - 1].retries == 0, "dm: sent again by hand: new packet id");
            lz_core_on_ack(0x42, first);
            CHECK(DM_STATE() == LZ_MSG_DELIVERED, "dm: an answer to the packet before that counts");

            sim_backend_mute(true);
            lz_svc_send_text(t, "four");
            sim_backend_sends(&first);
            lz_core_on_nak(0x42, first, true);
            PASS(5100); CHECK(sim_backend_sends(&id) == 2 && id != first, "dm: receiver lacked our key: once more, as a new packet");
            lz_core_on_nak(0x42, id, true);
            CHECK(DM_STATE() == LZ_MSG_FAILED && tl[k - 1].fail_reason == LZ_FAIL_REFUSED, "dm: ...then failed");
            lz_svc_send_text(t, "five");
            sim_backend_sends(&id);
            lz_core_on_nak(0x42, id, false);
            PASS(60000);
            CHECK(DM_STATE() == LZ_MSG_FAILED && sim_backend_sends(NULL) == 3, "dm: receiver cannot decrypt it: not repeated");

            lz_svc_send_text(t, "whose");           /* only the receiver can confirm it */
            sim_backend_sends(&first);
            lz_core_on_ack(0x43, first);
            CHECK(DM_STATE() == LZ_MSG_SENDING, "dm: an answer from another node does not make it delivered");
            lz_core_on_nak(0x43, first, false);
            CHECK(DM_STATE() == LZ_MSG_SENDING, "dm: ...nor failed");
            lz_core_on_ack(0x42, first);
            CHECK(DM_STATE() == LZ_MSG_DELIVERED, "dm: the receiver's answer does");

            /* restart while it waits: go on only if it is known to be recent */
            #define RESTART() do { lz_svc_init(dir, false); sim_backend_mute(true); t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42)); } while(0)
            lz_svc_send_text(t, "seven");
            sim_backend_sends(&first);
            RESTART();
            PASS(8300); CHECK(sim_backend_sends(&id) == 1 && id == first, "dm: restart, sent a moment ago: repeated with the same id");
            lz_svc_open_thread(t);
            lz_svc_send_text(t, "eight");
            sim_backend_sends(&first);
            lz_svc_set_time(lz_svc_epoch() + 3 * 86400);
            RESTART();
            PASS(60000); lz_svc_open_thread(t); PASS(60000);
            CHECK(sim_backend_sends(NULL) == 0 && DM_STATE() == LZ_MSG_FAILED && tl[k - 2].status == LZ_MSG_FAILED,
                  "dm: restart three days later: failed, not sent again");
            #undef RESTART

            static uint32_t ids[2000];              /* packet ids: part of the encryption nonce */
            int same = 0, close = 0, zero = 0;
            for(int i = 0; i < 2000; i++) {
                ids[i] = lz_svc_packet_id();
                zero += !ids[i];
                if(i) { uint32_t d = ids[i] - ids[i - 1]; close += d < 65536 || d > 0xFFFF0000u; }
                for(int j = 0; j < i; j++) same += ids[j] == ids[i];
            }
            CHECK(!same && !zero && close < 5, "packet ids: random, never 0, no repeats");
            sim_backend_mute(false);
            #undef DM_STATE
            #undef PASS
        }
        lz_svc_init(dir, false);
        {   /* a DM without an answer, across restarts */
            extern void sim_backend_mute(bool on);
            extern int  sim_backend_sends(uint32_t *last_id);
            const lz_msg_rt *tl; uint32_t first, id; int k;
            #define DM_STATE() (k = lz_svc_tail(&tl), tl[k - 1].status)
            #define PASS(ms) do { g_tick_skip += (ms); lz_svc_loop(); } while(0)
            #define RESTART() do { lz_svc_init(dir, false); sim_backend_mute(true); t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42)); } while(0)
            lz_svc_set_time(1800000000);
            sim_backend_mute(true);
            t = lz_svc_thread_for_node(lz_svc_node_by_num(0x42));
            lz_svc_open_thread(t);
            lz_svc_send_text(t, "whose");           /* only the receiver can confirm it */
            sim_backend_sends(&first);
            lz_core_on_ack(0x43, first);
            CHECK(DM_STATE() == LZ_MSG_SENDING, "dm: an answer from another node does not make it delivered");
            lz_core_on_ack(0x42, first);
            CHECK(DM_STATE() == LZ_MSG_DELIVERED, "dm: the receiver's answer does");
            lz_svc_send_text(t, "recent");
            RESTART();
            PASS(31000);
            CHECK(sim_backend_sends(NULL) == 1, "dm: restart, sent a moment ago: goes on");
            lz_svc_open_thread(t);
            lz_svc_send_text(t, "old");
            lz_svc_set_time(lz_svc_epoch() + 3 * 86400);
            RESTART();
            PASS(60000); lz_svc_open_thread(t); PASS(60000);
            CHECK(sim_backend_sends(NULL) == 0 && DM_STATE() == LZ_MSG_FAILED && tl[k - 2].status == LZ_MSG_FAILED,
                  "dm: restart three days later: failed, not sent again");
            CHECK(lz_svc_resend(k - 1) && sim_backend_sends(NULL) == 1 && DM_STATE() == LZ_MSG_SENDING, "dm: ...it can be sent again by hand");
            #undef RESTART
            #undef PASS
            #undef DM_STATE

            static uint32_t ids[2000];              /* packet ids: part of the encryption nonce */
            int same = 0, close = 0, zero = 0;
            for(int i = 0; i < 2000; i++) {
                ids[i] = lz_svc_packet_id();
                zero += !ids[i];
                if(i) { uint32_t d = ids[i] - ids[i - 1]; close += d < 65536 || d > 0xFFFF0000u; }
                for(int j = 0; j < i; j++) same += ids[j] == ids[i];
            }
            CHECK(!same && !zero && close < 5, "packet ids: random, never 0, no repeats");
            sim_backend_mute(false);
        }
        lz_svc_init(dir, false);

        /* sliced nodes.db: old file stays whole until the last step */
        for(int i = 0; i < 9; i++) { memset(&nds[i], 0, sizeof nds[i]); nds[i].num = 100 + i;
                                     snprintf(nds[i].id, sizeof nds[i].id, "!%08x", 100 + i);
                                     snprintf(nds[i].name, sizeof nds[i].name, "n%d", i); }
        static lz_node_rt got[LZ_MAX_NODES];
        int before = lz_store_load_nodes(got, LZ_MAX_NODES), steps = 1;
        lz_store_save_nodes_step(nds, 9, 4);
        CHECK(lz_store_load_nodes(got, LZ_MAX_NODES) == before, "saves: half-written nodes.db is not used");
        while(lz_store_save_nodes_step(nds, 9, 4) == 0) steps++;
        CHECK(steps == 3 && lz_store_load_nodes(got, LZ_MAX_NODES) == 9 && got[8].num == 108,
              "saves: sliced nodes.db is complete");
        rename("lzdata_saves/nodes.db", "lzdata_saves/nodes.db.tmp");
        CHECK(lz_store_load_nodes(got, LZ_MAX_NODES) == 9, "saves: power cut mid-swap still loads nodes");

        /* tail and delivery hints give the same answer as a full read */
        lz_store_init(dir);
        for(int i = 0; i < 100; i++) {
            lz_msg_rt m = { .self = i % 2, .ts = 1000 + i, .status = i % 2 ? LZ_MSG_SENDING : 0,
                            .pkt_id = i % 2 ? 0x500 + i : 0 };
            snprintf(m.text, sizeof m.text, "%0*d", 1 + i % 50, i);
            lz_store_append("hints", &m);
            if(i == 60 || i == 80) lz_store_load_tail("hints", ring, LZ_TAIL_MAX);
        }
        bool same = lz_store_update_delivery("hints", 0x500 + 99, 0x900, LZ_MSG_SENDING, 1, 0) &&
                    lz_store_update_delivery("hints", 0x900, 0x900, LZ_MSG_DELIVERED, 1, 0) &&   /* hinted twice */
                    lz_store_update_delivery("hints", 0x500 + 3, 0x503, LZ_MSG_FAILED, 0, 0);     /* long gone from hints */
        for(int pass = 0; pass < 2; pass++) {
            same = same && lz_store_load_tail("hints", ring, LZ_TAIL_MAX) == LZ_TAIL_MAX;
            for(int i = 0; i < LZ_TAIL_MAX; i++)
                same = same && ring[i].ts == (uint32_t)(1000 + 100 - LZ_TAIL_MAX + i) && atoi(ring[i].text) == 100 - LZ_TAIL_MAX + i;
            same = same && ring[LZ_TAIL_MAX - 1].status == LZ_MSG_DELIVERED && ring[LZ_TAIL_MAX - 1].pkt_id == 0x900;
            lz_store_init(dir);                                 /* second pass: no hints */
        }
        CHECK(same, "saves: hinted log reads match a full read");
        lz_svc_init(NULL, false);
        sim_reset_dir(dir);
        lz_dbg_ring_clear();            /* the trace selftest below needs room in the ring */
    }

    /* 19. SD writes: a block the card did not take is never reported as saved */
    {
        lz_sd_wstat_t st;
        memset(&st, 0, sizeof st);
        memset(&CARD, 0, sizeof CARD);
        CARD.answer = -1; CARD.busy_len = 20;
        {
            static const uint8_t FROM20[] = { 20, 20, 10, 4, 4, 4, 0 }, FROM10[] = { 10, 10, 4, 4, 4, 0 }, FROM4[] = { 4, 4, 4, 4, 0 };
            bool ok = true;
            for(int i = 0; i < 7; i++) ok = ok && lz_sd_try(20, i) == FROM20[i] && lz_sd_try(99, i) == FROM20[i];
            for(int i = 0; i < 6; i++) ok = ok && lz_sd_try(10, i) == FROM10[i];
            for(int i = 0; i < 5; i++) ok = ok && lz_sd_try(4, i) == FROM4[i];
            CHECK(ok, "sd start: at least three attempts at the slowest speed, whatever the first one is");
        }
        CHECK(card_try(true, 1, &st), "sd write: a good block is written once");
        CARD.spoil = 2;
        CHECK(card_try(true, 3, &st) && st.resent == 2, "sd write: a garbled block is sent again");
        CARD.spoil = 9;
        CHECK(card_try(false, 1 + LZ_SD_RESENDS, &st), "sd write: ...but not for ever, then it is an error");
        CARD.spoil = 0;
        CARD.answer = 0xED; CHECK(card_try(false, 1, &st) && st.refused == 1, "sd write: a write error is an error");
        CARD.answer = 0xFF; CHECK(card_try(false, 1, &st) && st.no_answer == 1, "sd write: no answer is an error");
        CARD.answer = 0x00; CHECK(card_try(false, 1, &st), "sd write: nonsense is an error");
        CARD.answer = -1;
        CARD.status = 0x04; CHECK(card_try(false, 1, &st), "sd write: a failed programming is an error"); CARD.status = 0;
        CARD.cmd24 = 0x20;  CHECK(card_try(false, 0, &st), "sd write: a refused command is an error");    CARD.cmd24 = 0;
        CARD.late = 2; CARD.float_n = 2; CARD.busy_len = 300;
        CHECK(card_try(true, 1, &st), "sd write: a line that floats high is not taken for ready");
        CARD.late = CARD.float_n = 0;
        CARD.busy = 50;
        CHECK(card_try(true, 1, &st), "sd write: waits for a card that is still busy");
        uint32_t t = st.timeouts;
        CARD.busy_len = -1;
        CHECK(card_try(false, 1, &st) && st.timeouts == t + 1, "sd write: a card that stays busy is an error");
        CHECK(card_try(false, 0, &st) && st.timeouts == t + 2, "sd write: ...and gets no command meanwhile");
    }

#ifndef _WIN32
    /* 20. a write that fails half way: the history before it stays readable */
    {
        extern void lz_store_init(const char *datadir);
        extern int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
        extern void lz_store_append(const char *addr, const lz_msg_rt *m);
        extern bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id, uint32_t new_pkt_id,
                                             uint8_t status, uint8_t retries, uint8_t fail_reason);
        static lz_msg_rt ring[LZ_TAIL_MAX];
        const char *dir = "lzdata_full";
        sim_reset_dir(dir); sim_mkdirs(dir);
        lz_store_init(dir);
        lz_msg_rt m = { .self = true, .ts = 1000, .status = LZ_MSG_SENDING, .pkt_id = 0x77 };
        snprintf(m.text, sizeof m.text, "before");
        lz_store_append("x", &m);
        long size = path_size("lzdata_full/m_x.log");
        struct rlimit old, lim;
        getrlimit(RLIMIT_FSIZE, &old);
        void (*sig)(int) = signal(SIGXFSZ, SIG_IGN);
        lim = old; lim.rlim_cur = (rlim_t)size + 5;               /* "card full" inside the record */
        setrlimit(RLIMIT_FSIZE, &lim);
        lz_msg_rt lost = { .ts = 1001 };
        snprintf(lost.text, sizeof lost.text, "does not fit");
        lz_store_append("x", &lost);
        long after = path_size("lzdata_full/m_x.log");
        lim.rlim_cur = 0;
        setrlimit(RLIMIT_FSIZE, &lim);
        bool refused = !lz_store_update_delivery("x", 0x77, 0x77, LZ_MSG_DELIVERED, 0, 0);
        setrlimit(RLIMIT_FSIZE, &old);
        signal(SIGXFSZ, sig);
        CHECK(size > 0 && after == size, "store: half a record is taken off again");
        lost.ts = 1002; snprintf(lost.text, sizeof lost.text, "after");
        lz_store_append("x", &lost);
        while(lz_store_save_unsaved()) {}
        lz_store_init(dir);
        CHECK(lz_store_load_tail("x", ring, LZ_TAIL_MAX) == 3 && !strcmp(ring[0].text, "before") &&
              !strcmp(ring[1].text, "does not fit") && !strcmp(ring[2].text, "after"),
              "store: messages around a failed write are intact, and it is made up for");
        CHECK(refused || ring[0].status == LZ_MSG_DELIVERED, "store: a delivery state is saved or reported as failed");
        lz_store_init(NULL);
        sim_reset_dir(dir);
        lz_dbg_ring_clear();
    }
#endif

    /* 21. power cuts: small files are the old or the new version, never neither */
    {
        extern void lz_store_init(const char *datadir);
        extern int  lz_store_test_cut;
        extern void lz_store_save_settings(const lz_user_settings_t *s);
        extern bool lz_store_load_settings(lz_user_settings_t *s);
        extern void lz_store_save_identity(const char *longn, const char *shortn);
        extern bool lz_store_load_identity(char *longn, int ln, char *shortn, int sn);
        extern void lz_store_save_mc_key(const uint8_t *k);
        extern bool lz_store_load_mc_key(uint8_t *k);
        extern void lz_store_save_mt_key(const uint8_t *k);
        extern bool lz_store_load_mt_key(uint8_t *k);
        extern bool lz_store_security_status(lz_security_status_t *out);
        extern bool lz_store_security_set_pin(const char *pin, char *err, int err_cap);
        extern bool lz_store_security_check_pin(const char *pin);
        extern bool lz_store_security_clear_pin(const char *pin, char *err, int err_cap);
        #define P(f) "lzdata_cuts/" f
        #define PUT(f, text) do { FILE *w_ = fopen(P(f), "wb"); if(w_) { fputs(text, w_); fclose(w_); } } while(0)
        #define THERE(f) (path_size(P(f)) >= 0)
        const char *dir = "lzdata_cuts";
        char err[64], ln[24], sn[6];
        uint8_t k1[32], k2[32], k[32];
        lz_user_settings_t s1, s2, sg;
        memset(&s1, 0, sizeof s1); s1.net_mt = true; s1.bright = 40;
        s2 = s1; s2.bright = 90; s2.look = 2;
        for(int i = 0; i < 32; i++) { k1[i] = (uint8_t)(i + 1); k2[i] = (uint8_t)(200 - i); }

        /* first cut at every step, with a second cut at every step of the next save */
        bool set_ok = true, id_ok = true, pin_ok = true, both = true;
        for(int c = 1; c <= 4; c++) for(int d = 0; d <= 4; d++) {
            sim_reset_dir(dir); sim_mkdirs(dir);
            lz_store_init(dir);
            lz_store_test_cut = 0;
            lz_store_save_settings(&s1);
            lz_store_save_identity("Old name", "OLD");
            lz_store_security_set_pin("1111", err, sizeof err);
            lz_store_test_cut = c; lz_store_save_settings(&s2);
            lz_store_test_cut = c; lz_store_save_identity("New name", "NEW");
            lz_store_test_cut = c; both = both && !lz_store_security_set_pin("2222", err, sizeof err);
            lz_store_init(dir);                                  /* reboot */
            lz_store_test_cut = d; lz_store_save_settings(&s2);
            lz_store_test_cut = d; lz_store_save_identity("New name", "NEW");
            lz_store_test_cut = d; lz_store_security_set_pin("2222", err, sizeof err);
            lz_store_test_cut = 0;
            lz_store_init(dir);
            memset(&sg, 0, sizeof sg);
            set_ok = set_ok && lz_store_load_settings(&sg) &&
                     ((sg.bright == 40 && sg.look == 0) || (sg.bright == 90 && sg.look == 2)) &&
                     (d || sg.bright == 90);
            id_ok = id_ok && lz_store_load_identity(ln, sizeof ln, sn, sizeof sn) &&
                    ((!strcmp(ln, "Old name") && !strcmp(sn, "OLD")) || (!strcmp(ln, "New name") && !strcmp(sn, "NEW"))) &&
                    (d || !strcmp(sn, "NEW"));
            lz_security_status_t st;
            pin_ok = pin_ok && lz_store_security_status(&st) && st.configured && st.valid &&
                     (lz_store_security_check_pin("1111") != lz_store_security_check_pin("2222")) &&
                     (d || lz_store_security_check_pin("2222"));
        }
        CHECK(set_ok, "power cut: settings survive two cuts in a row");
        CHECK(id_ok, "power cut: the names survive two cuts in a row");
        CHECK(pin_ok && both, "power cut: the PIN is the old or the new one, never gone");

        /* keys: the very first save is cut; after it, a key once stored never changes */
        bool key_ok = true;
        for(int c = 1; c <= 4; c++) {
            sim_reset_dir(dir); sim_mkdirs(dir);
            lz_store_init(dir);
            lz_store_test_cut = c; lz_store_save_mc_key(k1);
            lz_store_test_cut = c; lz_store_save_mt_key(k1);
            lz_store_test_cut = 0;
            lz_store_init(dir);
            bool mc = lz_store_load_mc_key(k), whole = !mc || !memcmp(k, k1, 32);
            bool mt = lz_store_load_mt_key(k); whole = whole && (!mt || !memcmp(k, k1, 32));
            key_ok = key_ok && whole && mc == mt && mc == (c >= 3);
            lz_store_save_mc_key(mc ? k2 : k1);                  /* k2 must be refused */
            lz_store_save_mt_key(mt ? k2 : k1);
            key_ok = key_ok && lz_store_load_mc_key(k) && !memcmp(k, k1, 32) &&
                     lz_store_load_mt_key(k) && !memcmp(k, k1, 32);
        }
        CHECK(key_ok, "power cut: keys are whole or absent, and a good key is never replaced");

        /* damaged files: a whole .tmp wins, and the damaged one is kept */
        sim_reset_dir(dir); sim_mkdirs(dir);
        lz_store_init(dir);
        PUT("settings.cfg", "5 1 0 0 3");
        CHECK(!lz_store_load_settings(&sg) && THERE("settings.cfg"), "damaged: broken settings are not used, nor deleted");
        PUT("settings.cfg.tmp", "5 1 0 0 3 0 74 1 0 0 0 0 0 0 0");      /* no newline: cut off */
        CHECK(!lz_store_load_settings(&sg), "damaged: a cut-off .tmp is not used");
        lz_store_save_settings(&s2);
        CHECK(lz_store_load_settings(&sg) && sg.bright == 90 && path_size(P("settings.cfg.bad")) == 9,
              "damaged: saving over broken settings keeps them as .bad");
        PUT("mc_id.txt", "0102");
        lz_store_save_mc_key(k2);
        CHECK(lz_store_load_mc_key(k) && !memcmp(k, k2, 32) && path_size(P("mc_id.txt.bad")) == 4,
              "damaged: a new key does not erase the broken one");
        rename(P("mc_id.txt"), P("mc_id.txt.tmp")); PUT("mc_id.txt", "");
        CHECK(lz_store_load_mc_key(k) && !memcmp(k, k2, 32) && !THERE("mc_id.txt.tmp"),
              "damaged: an empty key file is replaced by its .tmp");
        PUT("identity.txt", "Base|B1");                                   /* hand-made, no newline */
        CHECK(lz_store_load_identity(ln, sizeof ln, sn, sizeof sn) && !strcmp(ln, "Base") && !strcmp(sn, "B1"),
              "old files: identity without a newline still loads");
        PUT("security.cfg", "1|pin-sha256|2048|00");
        lz_security_status_t st;
        CHECK(!lz_store_security_status(&st) && st.configured && !st.valid && !strcmp(st.error, "corrupt verifier"),
              "damaged: a broken PIN file is reported, not taken for no PIN");
        PUT("security.cfg", "");
        CHECK(!lz_store_security_status(&st) && st.configured && !st.valid && !strcmp(st.error, "empty verifier"),
              "damaged: an empty PIN file is reported too");
        lz_store_security_set_pin("3333", err, sizeof err);
        lz_store_test_cut = 3; lz_store_security_set_pin("4444", err, sizeof err); lz_store_test_cut = 0;
        CHECK(THERE("security.cfg.tmp") && lz_store_security_check_pin("3333") &&
              lz_store_security_clear_pin("3333", err, sizeof err) &&
              !lz_store_security_status(&st) && !st.configured, "power cut: a removed PIN does not come back from a .tmp");
#ifndef _WIN32
        if(geteuid() != 0) {              /* a card that fails for a moment */
            lz_store_save_settings(&s1);
            chmod(P("mc_id.txt"), 0); chmod(P("settings.cfg"), 0);
            bool none = !lz_store_load_mc_key(k);
            lz_store_save_mc_key(k1);
            lz_store_save_settings(&s2);
            chmod(P("mc_id.txt"), 0600); chmod(P("settings.cfg"), 0600);
            CHECK(none && lz_store_load_mc_key(k) && !memcmp(k, k2, 32) && lz_store_load_settings(&sg) && sg.bright == 40,
                  "damaged: files that cannot be read just now are not replaced");
        }
#endif
        #undef P
        #undef PUT
        #undef THERE
        lz_store_init(NULL);
        sim_reset_dir(dir);
        lz_dbg_ring_clear();
    }

    { char herr[64] = ""; CHECK(lz_svc_heard_selftest(herr, sizeof herr) == 0, "mesh: heard-by relay counting"); }

    { char m[40];
      lz_term_mask_login("mc login base secret", m, sizeof m); bool ok1 = strcmp(m, "mc login base ******") == 0;
      lz_term_mask_login("mc login base", m, sizeof m);        bool ok2 = strcmp(m, "mc login base") == 0;
      lz_term_mask_login("nodes", m, sizeof m);                bool ok3 = strcmp(m, "nodes") == 0;
      lz_term_mask_login("  mc login base pw", m, sizeof m);   bool ok4 = strcmp(m, "  mc login base **") == 0;
      CHECK(ok1 && ok2 && ok3 && ok4, "terminal: login password masked while typing"); }

    { char derr[80] = ""; CHECK(lz_dbg_selftest(derr, sizeof derr) == 0, "debug: trace ring, mask and sink"); }
    { char merr[80] = ""; int mr = lz_mirror_selftest(merr, sizeof merr); if(mr) printf("  mirror: %s\n", merr);
      CHECK(mr == 0, "debug: screen mirror encoder, tiles, pointer, timeouts"); }

    { char perr[80] = ""; CHECK(touchq_selftest(perr, sizeof perr) == 0, "touch: no press or release lost");
      if(perr[0]) printf("      %s\n", perr); }
    { char perr[120] = ""; CHECK(disp_phase_selftest(perr, sizeof perr) == 0, "display: in step with the refresh");
      if(perr[0]) printf("  phase: %s\n", perr); }

    { extern int appstore_selftest(void); fails += appstore_selftest(); }

    CHECK(strcmp(lz_view_name(LZ_V_HOME), "Home") == 0 && strcmp(lz_key_name(LZ_K_ENTER), "enter") == 0,
          "debug: view and key names");

    #undef CHECK
    printf(fails ? "\nCODEC SELFTEST: %d FAILURE(S)\n" : "\nCODEC SELFTEST: all passed\n", fails);
    return fails;
}

static void pix_line(const char *l) { puts(l); }

/* `perf empty` may send nothing while it runs, and must leave drawing as it was */
static int perf_selftest(void)
{
    static lv_color_t was[LZ_W * LZ_H];
    lv_refr_now(NULL);
    memcpy(was, fb, sizeof fb);
    unsigned long sent = flushed_px;
    lz_perf_empty(3, pix_line);
    bool quiet = flushed_px == sent;
    memset(fb, 0xA5, sizeof fb);
    lv_refr_now(NULL);
    bool ok = quiet && !memcmp(was, fb, sizeof fb);
    puts(ok ? "perf empty: PASS" : "perf empty: FAIL");
    /* the stages must add up to the whole frame (only our own renderer has
     * markers here: LVGL's stages need the T-Deck's linker) */
    lz_perf_frame("on", pix_line);
    lz_prof_frame(LZ_W * LZ_H);                      /* a pause: not counted */
    for(int i = 0; i < 20; i++) {
        lv_obj_invalidate(lv_scr_act());
        lv_refr_now(NULL);
        lz_prof_frame(i == 7 ? 100 : LZ_W * LZ_H);
    }
    lz_perf_frame("", pix_line);
    lz_perf_frame("off", pix_line);
    return !ok;
}

int appstore_cli(int argc, char **argv);        /* appstore_test.c */
int ota_cli(int argc, char **argv);             /* ota_test.c */

/* The App Store as a person uses it, with real key presses and the server in
 * LZ_APPSTORE_URL, which offers test.app. No window. */
static int store_ui(void)
{
    int fails = 0;
    #define UI_CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: store ui: %s\n", ok_ ? "ok  " : "FAIL", msg); fails += !ok_; } while(0)
    #define WAIT(cond) for(int i_ = 0; i_ < 400 && !(cond); i_++) pump(20)
    lz_local_app_t apps[LZ_MAX_LOCAL_APPS];
    int before = lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS);
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild();
    lz_go(LZ_V_APPSTORE); pump(400);
    lz_ui_key(LZ_K_ENTER, 0);
    UI_CHECK(S.view == LZ_V_WIFI, "without Wi-Fi the first row leads to the Wi-Fi screen");
    sim_store_wifi(true);
    lz_ui_key(LZ_K_BACK, 0);
    WAIT(lz_as_catalog() && lz_as_phase() == LZ_AS_IDLE);
    pump(300);
    UI_CHECK(S.view == LZ_V_APPSTORE && lz_as_find("test.app") && lz_as_list_error() == LZ_AS_OK, "back in the store the list loads by itself");
    S.focus = 0; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    UI_CHECK(S.view == LZ_V_STOREAPP, "Enter opens the app's page");
    lz_ui_key(LZ_K_ENTER, 0);
    UI_CHECK(lz_as_installing("test.app"), "Enter on Get starts the download");
    UI_CHECK(!lz_as_app_opened(), "no app opens during an install");
    lz_go(LZ_V_HOME);
    WAIT(lz_as_phase() == LZ_AS_IDLE);
    pump(300);
    UI_CHECK(lz_as_app_error("test.app") == LZ_AS_OK &&
             lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == before + 1, "it finishes while Home is open, and Home knows the app");
    lz_ui_key(LZ_K_BACK, 0);
    if(S.view != LZ_V_STOREAPP) lz_store_open("test.app");
    lz_ui_key(LZ_K_ENTER, 0);
    UI_CHECK(S.view == LZ_V_LOCALAPP_RUN && !S.local_app_run.error[0], "Get became Open, and Open runs the app");
    UI_CHECK(!lz_as_install(S.settings.app_source, lz_as_find("test.app")) && lz_as_app_error("test.app") == LZ_AS_E_OPEN, "a running app is not replaced");
    lz_ui_key(LZ_K_BACK, 0);
    UI_CHECK(lz_as_app_opened(), "closing it allows that again");
    lz_as_app_closed();
    S.focus = lz_nav_count() - 1; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    UI_CHECK(S.view == LZ_V_LOCALAPP, "Data and removal opens");
    S.focus = lz_nav_count() - 1; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0); pump(100);
    UI_CHECK(S.view == LZ_V_APPSTORE && lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS) == before, "the app can be removed");
    return fails != 0;
}

/* ===== the two Lua samples from the store, through the screens: --storeplay ===== */

static int g_play_fails;
static void play_check(bool ok, const char *what)
{
    printf("%s: store play: %s\n", ok ? "ok  " : "FAIL", what);
    g_play_fails += !ok;
}
static void play_shot(const char *name)
{
    char path[200];
    if(!getenv("LZ_SHOT_DIR")) return;
    snprintf(path, sizeof path, "%s/%s.bmp", getenv("LZ_SHOT_DIR"), name);
    lv_refr_now(NULL);
    write_bmp(path);
}

/* a label with this text that is on the screen */
static lv_obj_t *seen(lv_obj_t *o, const char *text)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if(lv_obj_has_class(o, &lv_label_class) && !strcmp(lv_label_get_text(o), text) &&
       a.x1 >= 0 && a.x2 < LZ_W && a.y1 >= 0 && a.y2 < LZ_H && lv_obj_is_visible(o)) return o;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *f = seen(lv_obj_get_child(o, i), text);
        if(f) return f;
    }
    return NULL;
}

static bool play_from_home(const char *name)            /* a finger on its tile */
{
    for(int p = 0; p < 4; p++) {
        S.view = LZ_V_HOME; S.nav_depth = 0; S.home_page = p;
        lz_rebuild(); pump(100);
        lv_obj_t *l = seen(lv_scr_act(), name);
        if(!l) continue;
        lv_area_t a;
        lv_obj_get_coords(l, &a);
        play_shot("store-home");
        tap_at((a.x1 + a.x2) / 2, a.y1 - 18);
        return S.view == LZ_V_LOCALAPP_RUN;
    }
    return false;
}
static bool play_running(void)
{
    for(int i = 0; i < 100 && lz_rt_state() != LZ_RT_RUNNING; i++) pump(10);
    pump(100);
    return S.view == LZ_V_LOCALAPP_RUN && lz_rt_canvas();
}
static void play_idle(void) { for(int i = 0; i < 1000 && lz_as_phase() != LZ_AS_IDLE; i++) pump(10); pump(300); }

static void play_get(const char *id)                    /* Enter on Get or Update */
{
    char what[80];
    lz_store_open(id); pump(100);
    play_shot(lz_as_find(id) ? "store-page" : "store-missing");
    lz_ui_key(LZ_K_ENTER, 0);
    bool began = lz_as_installing(id);
    play_idle();
    snprintf(what, sizeof what, "%s: Enter on Get or Update installs it", id);
    play_check(began && lz_as_app_error(id) == LZ_AS_OK, what);
}
static void play_remove(const char *id, bool keep)
{
    lz_store_open(id); pump(50);
    S.focus = lz_nav_count() - 1; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0); pump(50);
    S.focus = lz_nav_count() - (keep ? 2 : 1); lz_rebuild();
    if(keep) play_shot("store-remove");
    lz_ui_key(LZ_K_ENTER, 0); pump(100);
}

/* a label with this text anywhere, also scrolled away or inside a longer one */
static bool says(lv_obj_t *o, const char *text)
{
    if(lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), text)) return true;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if(says(lv_obj_get_child(o, i), text)) return true;
    return false;
}

/* Serves until a game is over and its score is on the card. How long that takes is up
 * to the ball: a serve while it is still in play does nothing, so a fixed number of
 * them sometimes ends with a life left, and then there is nothing to save. */
static bool play_a_game(void)
{
    uint32_t t0 = lz_tick_ms();
    for(int i = 0; lz_tick_ms() - t0 < 120000; i++) {
        lz_ui_key(LZ_K_ENTER, 0);
        for(int k = 0; k < 10; k++) lz_ui_key(LZ_K_CHAR, i / 4 % 2 ? 'a' : 'd');       /* out of the way */
        pump(500);
        FILE *f = fopen("lzdata_play/apps/bricks.game/data/best.kv", "rb");
        if(f) { fclose(f); return true; }
    }
    return false;
}

/* the page that asks about the data of a removed app; its row is the last but `after` */
static bool play_kept(const char *name, int after)
{
    lz_go(LZ_V_HOME); lz_go(LZ_V_APPSTORE); pump(100);
    S.focus = lz_nav_count() - 1 - after; lz_rebuild(); pump(50);
    play_shot("store-kept");
    lz_ui_key(LZ_K_ENTER, 0); pump(50);
    return S.view == LZ_V_STOREAPP && says(lv_scr_act(), "Delete this data?") && says(lv_scr_act(), name);
}

/* test.app from the user's own list, then the same id from the Official one */
static int store_play_community(void)
{
    sim_store_wifi(true); pump(300);
    S.settings.app_source = LZ_APP_SOURCE_COMMUNITY;
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild();
    lz_go(LZ_V_APPSTORE);
    play_idle();
    play_shot("community-list");
    lz_store_open("test.app"); pump(100);
    play_check(says(lv_scr_act(), "Source"), "the page tells the source");
    lz_ui_key(LZ_K_ENTER, 0); pump(100);
    play_shot("community-ask");
    play_check(!lz_as_installing(NULL) && seen(lv_scr_act(), "Install this app?") &&
               says(lv_scr_act(), "send messages for you"), "Get on a Community app first asks, and tells what it can do");
    lz_ui_key(LZ_K_ENTER, 0); pump(100);
    play_check(!lz_as_installing(NULL) && !says(lv_scr_act(), "Install this app?"), "Enter again cancels");
    lz_ui_key(LZ_K_ENTER, 0); lz_ui_key(LZ_K_BACK, 0); lz_store_open("test.app"); pump(100);
    play_check(!lz_as_installing(NULL) && !says(lv_scr_act(), "Install this app?"), "so does going back");
    lz_ui_key(LZ_K_ENTER, 0);
    lz_ui_key(LZ_K_RIGHT, 0);
    lz_ui_key(LZ_K_ENTER, 0);
    play_check(lz_as_installing("test.app"), "Install installs");
    play_idle();
    int at = 0, n = lz_svc_scan_apps(lz_app_lists()->apps, LZ_MAX_LOCAL_APPS);
    while(at < n && strcmp(lz_app_lists()->apps[at].id, "test.app")) at++;
    play_check(at < n, "it is there");
    if(at == n) return 1;
    lz_open_app_details(&lz_app_lists()->apps[at]); pump(100);
    play_check(says(lv_scr_act(), "Community, key "), "the installed app's page tells its source");
    play_shot("community-installed");

    lz_go(LZ_V_SETTINGS); S.settings.app_source = LZ_APP_SOURCE_OFFICIAL;
    lz_go(LZ_V_APPSTORE);
    play_check(!lz_as_catalog(), "another source: the old list is gone at once");
    play_idle();
    play_shot("official-list");
    play_check(says(lv_scr_act(), "Official") && says(lv_scr_act(), "Name in use"), "the Official app of that name is no update");
    lz_store_open("test.app"); pump(100);
    play_shot("official-page");
    play_check(says(lv_scr_act(), "not from this publisher"), "its page says why");
    lz_ui_key(LZ_K_ENTER, 0);
    play_check(!lz_as_installing(NULL), "and offers no button");
    play_check(!lz_as_install(S.settings.app_source, lz_as_find("test.app")) &&
               lz_as_app_error("test.app") == LZ_AS_E_OTHER_APP, "the installer refuses it as well");
    return g_play_fails != 0;
}

/* steps: "install", then a new list, then "update"; or "community" */
static int store_play(const char *step)
{
    lz_rt_stats_t st;
    if(!strcmp(step, "community")) return store_play_community();
    sim_store_wifi(true); pump(300);
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild();
    lz_go(LZ_V_APPSTORE);
    play_idle();
    play_shot("store-list");
    play_check(lz_as_find("bricks.game") && lz_as_find("calc.pocket"), "the list has both apps");

    if(!strcmp(step, "install")) {
        play_get("bricks.game");
        play_get("calc.pocket");

        play_check(play_from_home("Brick Out") && play_running(), "Brick Out opens from Home");
        play_check(!lz_as_install(S.settings.app_source, lz_as_find("calc.pocket")) && lz_as_app_error("calc.pocket") == LZ_AS_E_OPEN,
                   "nothing is installed while it runs");
        bool over = play_a_game();
        play_shot("store-play");
        lz_rt_stats(&st);
        play_check(over && lz_rt_state() == LZ_RT_RUNNING && st.frames > 60, "a whole game is played, and its score is saved");
        tap_at(290, 12);                                /* Close */
        play_check(S.view == LZ_V_HOME, "Close goes back to Home");
        for(int i = 0; i < 50 && lz_rt_state() != LZ_RT_OFF; i++) pump(5);
        pump(20);
        play_check(!lz_app_run_closing() && lz_as_app_opened(), "its memory is free, and the store may work again");
        lz_as_app_closed();

        play_check(play_from_home("Pocket Calc") && play_running(), "Pocket Calc opens from Home");
        for(const char *c = "6*7"; *c; c++) lz_ui_key(LZ_K_CHAR, *c);
        lz_ui_key(LZ_K_ENTER, 0); pump(600);
        play_shot("store-calc");
        lz_ui_key(LZ_K_BACK, 0); pump(200);

        /* an app opened during a refresh of the list waits for it to stop, then starts */
        lz_go(LZ_V_APPSTORE); pump(50);
        play_check(lz_as_refresh(S.settings.app_source), "a refresh starts");
        int at = 0;
        while(at < LZ_MAX_LOCAL_APPS - 1 && strcmp(lz_app_lists()->apps[at].id, "bricks.game")) at++;
        lz_open_local_app(&lz_app_lists()->apps[at]);
        play_check(play_running() && lz_as_phase() == LZ_AS_IDLE, "an app opened meanwhile stops it and starts");
        lz_ui_key(LZ_K_BACK, 0); pump(200);
        return g_play_fails != 0;
    }

    play_get("bricks.game");
    play_check(play_from_home("Brick Out") && play_running(), "the new Brick Out opens from Home");
    play_shot("store-updated");
    lz_ui_key(LZ_K_BACK, 0); pump(200);

    lz_go(LZ_V_APPSTORE); pump(50);
    play_remove("calc.pocket", true);
    play_check(!play_from_home("Pocket Calc"), "Pocket Calc is gone from Home, its data kept");
    lz_kept_data_t kept[2];
    play_check(play_kept("Pocket Calc", 1), "the store lists that data, and asks before it is deleted");
    play_shot("store-kept-ask");
    lz_ui_key(LZ_K_ENTER, 0); pump(50);
    play_check(S.view == LZ_V_APPSTORE && lz_svc_kept_data(kept, 2) == 1, "Enter again cancels");
    play_get("calc.pocket");
    play_check(play_from_home("Pocket Calc") && play_running(), "installed again, it opens");
    play_shot("store-calc-again");
    lz_ui_key(LZ_K_BACK, 0); pump(200);
    play_check(lz_svc_kept_data(kept, 2) == 0, "its data is back in the app");
    play_remove("bricks.game", true);
    S.settings.app_source = LZ_APP_SOURCE_LOCAL_ONLY;
    play_check(play_kept("Brick Out", 0), "the data of Brick Out is there with Local only as well");
    lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_ENTER, 0); pump(50);
    play_check(S.view == LZ_V_APPSTORE && lz_svc_kept_data(kept, 2) == 0 && !says(lv_scr_act(), "DATA OF REMOVED APPS"), "Delete deletes it");
    S.settings.app_source = LZ_APP_SOURCE_OFFICIAL;
    play_check(!play_from_home("Brick Out"), "Brick Out is removed");
    return g_play_fails != 0;
}

/* what the open chat says below our last message, without the time; NULL = nothing */
static const char *sent_line(const lv_obj_t *o)
{
    const char *t = lv_obj_has_class(o, &lv_label_class) ? strstr(lv_label_get_text(o), " \xC2\xB7 ") : NULL;
    if(t && (!strcmp(t + 4, "sent") || !strncmp(t + 4, "heard by ", 9))) return t + 4;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if((t = sent_line(lv_obj_get_child(o, (int32_t)i)))) return t;
    return NULL;
}
/* the main loop a moment later: redraws the chat if there is news for it */
static const char *says_now(void)
{
    g_tick_skip += 5000;
    lz_svc_ui_poll(LZ_UI_IDLE);
    const char *t = sent_line(lz_ui_root());
    return t ? t : "nothing";
}
/* Repeaters pass on our channel message: the open chat counts them, for MeshCore in the same words as
 * for Meshtastic. MeshCore packets have no number, so the frames are real ones and their hash is used,
 * as in the driver, which tests/radio_bus runs itself. Repeaters add 1 or 3 bytes of their key there;
 * of the three only the second one differs. */
static int heard_selftest(void)
{
    extern int sim_backend_sends(uint32_t *last_id);
    extern void sim_backend_mute(bool on);
    static const struct { const char *what; uint8_t path[3], hops; bool other; const char *says; } STEP[] = {
        { "sent",                                 { 0 },                0, false, "sent" },
        { "one repeater",                         { 0x9d },             1, false, "heard by 1 node" },
        { "the same one again",                   { 0x9d },             1, false, "heard by 1 node" },
        { "a second one, by way of the first",    { 0x9d, 0x4f },       2, false, "heard by 2 nodes" },
        { "the first one, by way of the second",  { 0x4f, 0x9d },       2, false, "heard by 2 nodes" },
        { "another node with our name and text",  { 0x33 },             1, true,  "heard by 2 nodes" },
        { "the next message",                     { 0 },                0, false, "sent" },
        { "a third one",                          { 0x9d, 0x4f, 0x71 }, 3, false, "heard by 1 node" },
    };
    int bad = 0;
    uint32_t now = lz_svc_epoch();
    sim_backend_mute(true);                     /* only we repeat anything */
    static const char *const WAY[] = { "Meshtastic", "MeshCore", "MeshCore, 3 bytes", "a private channel" };
    uint32_t chan = 0;
    if(lz_chan_new("Repeated", &chan) != LZ_CHAN_OK) { puts("FAIL: heard: no private channel to test with"); bad++; }
    for(int way = 0; way < 4; way++) {
        int mc = way < 3 ? way : 0;             /* 0 = Meshtastic, 1 and 2 = MeshCore with 1 and 3 bytes */
        lz_thread_rt *t = way == 3 ? lz_svc_chan_thread(chan) : mc ? lz_svc_mc_channel_thread() : lz_svc_channel_thread();
        if(!t) { bad++; continue; }
        lz_open_convo(t);
        uint32_t id = 0;
        uint8_t ours[200], other[200];
        int n = 0, m = 0;
        for(int i = 0; i < (int)(sizeof STEP / sizeof *STEP); i++) {
            mc_pkt_t p = { 0 };
            if(!STEP[i].hops) {
                now += 10;
                n = mc_group_encode(ours, sizeof ours, MC_PUBLIC_SECRET, now, "Me", "who hears this?");
                m = mc_group_encode(other, sizeof other, MC_PUBLIC_SECRET, now + 1, "Me", "who hears this?");
                mc_set_path_mode(ours, mc == 2 ? 2 : 0);
                if(!mc) { lz_svc_send_text(t, "who hears this?"); sim_backend_sends(&id); }
                else if(mc_parse(ours, n, &p)) lz_core_on_mc_channel_self("who hears this?", id = mc_payload_hash(&p));
            } else if(mc) {                     /* the frame as the last repeater sends it */
                uint8_t f[220] = { ours[0], ours[1] | STEP[i].hops };
                int k = 2, len = STEP[i].other ? m : n;
                for(int h = 0; h < STEP[i].hops; h++) {
                    if(mc == 2) f[k++] = 0x9d;
                    f[k++] = STEP[i].path[h];
                    if(mc == 2) f[k++] = 0x11;
                }
                memcpy(f + k, (STEP[i].other ? other : ours) + 2, (size_t)len - 2);
                if(mc_parse(f, k + len - 2, &p)) lz_core_on_echo(mc_payload_hash(&p), p.relay);
            } else lz_core_on_echo(STEP[i].other ? id + 1 : id, STEP[i].path[STEP[i].hops - 1]);
            const char *says = says_now();
            if(strcmp(says, STEP[i].says)) { printf("FAIL: heard: %s, %s: \"%s\" instead of \"%s\"\n", WAY[way], STEP[i].what, says, STEP[i].says); bad++; }
        }
        if(!mc) {                               /* one that is refused must not take over the count of the one before */
            sim_backend_mute(false);
            lz_backend_set_networks(false, S.net_mc);
            lz_svc_send_text(t, "with the radio off");
            if(lz_svc_heard_count(t) != -1) { printf("FAIL: heard: %s: a message that was refused counts as heard\n", WAY[way]); bad++; }
            lz_apply_networks();
            sim_backend_mute(true);
            continue;
        }
        lz_core_on_mc_channel_self("[not sent] who hears this?", 0);
        lz_core_on_echo(id, 0x44);
        if(strcmp(says_now(), "nothing")) { printf("FAIL: heard: a message that did not go out says \"%s\"\n", says_now()); bad++; }
    }
    sim_backend_mute(false);
    S.convo = NULL;
    lz_chan_leave(chan);
    if(!bad) puts("ok  : heard: repeaters of our channel messages, MeshCore and private channels say the same as LongFast");
    return bad;
}

int main(int argc, char **argv)
{
    if(argc >= 2 && strcmp(argv[1], "--selftest") == 0 && codec_selftest()) return 1;
    if(argc >= 2 && strcmp(argv[1], "--simtest") == 0)  return sim_scenario_run();
    if(argc >= 2 && strcmp(argv[1], "--chantest") == 0) return mt_channels_selftest() + mt_preset_selftest() != 0;
    if(argc >= 2 && strcmp(argv[1], "--tracetest") == 0) return mt_trace_selftest() != 0;
    if(argc >= 2 && strcmp(argv[1], "--postest") == 0)  return mt_position_selftest() != 0;
    if(argc >= 3 && strcmp(argv[1], "--chandump") == 0) return mt_channels_dump(argv[2]);
    if(argc >= 2 && strcmp(argv[1], "--store") == 0)    return appstore_cli(argc - 2, argv + 2);
    if(argc >= 2 && strcmp(argv[1], "--ota") == 0)      return ota_cli(argc - 2, argv + 2);

    bool uitest = argc >= 2 && (strcmp(argv[1], "--selftest") == 0 || strcmp(argv[1], "--focustest") == 0 ||
                                strcmp(argv[1], "--apptest") == 0 || strcmp(argv[1], "--chanuitest") == 0 || strcmp(argv[1], "--posuitest") == 0 || strcmp(argv[1], "--updatetest") == 0 ||
                                strcmp(argv[1], "--phonetest") == 0 || strcmp(argv[1], "--traceuitest") == 0);
    bool scrolltest = argc >= 2 && strcmp(argv[1], "--scrolltest") == 0;
    bool newstest = argc >= 2 && strcmp(argv[1], "--newstest") == 0;
    uitest = uitest || scrolltest || newstest;
#ifdef LZ_DRAW_COUNT
    uitest = true;                             /* the only thing this build does */
#endif
    bool appshots = argc >= 3 && strcmp(argv[1], "--appshots") == 0;
    bool gallery = argc >= 3 && strcmp(argv[1], "--gallery") == 0;
    bool storeui = argc >= 2 && strcmp(argv[1], "--storeui") == 0;
    bool storeplay = argc >= 3 && strcmp(argv[1], "--storeplay") == 0;
    bool headless = uitest || storeui || storeplay || (argc >= 3 && (strcmp(argv[1], "--shots") == 0 || strcmp(argv[1], "--vcheck") == 0 ||
                                                        gallery || appshots));
    g_headless = headless;
    g_device = argc >= 2 && strcmp(argv[1], "--device") == 0;
    if(!headless && !g_device && argc >= 2) {      /* a mistyped test option must not open a window */
        fprintf(stderr, "unknown option or missing folder: %s\n", argv[1]);
        return 2;
    }
    if(headless) lq_lens_set_animate(false);   /* screenshots show the lens settled */

#ifndef LZ_DRAW_COUNT
    if(headless && !uitest && !appshots && !storeui && !storeplay) g_shot_ms = 1000;       /* apps and the store work in real time */
#endif
    SDL_Init(headless || g_device ? 0 : SDL_INIT_VIDEO);
    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, draw_buf_mem, NULL, LZ_W * 60);
    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = LZ_W;
    disp_drv.ver_res = LZ_H;
    disp_drv.flush_cb = flush_cb;
    disp_drv.draw_buf = &draw_buf;
#ifdef LZ_DRAW_COUNT
    lv_disp_draw_buf_init(&draw_buf, draw_buf_mem, NULL, LZ_W * 48);     /* as on the device */
    disp_drv.draw_ctx_init = draw_count_ctx_init;
    disp_drv.monitor_cb = draw_count_frame;
    lv_disp_drv_register(&disp_drv);           /* counts LVGL's own drawing: no compositor */
    (void)SC_OPS; (void)sc_monitor;
#else
    disp_drv.monitor_cb = sc_monitor;
    lz_sc_init(lv_disp_drv_register(&disp_drv), &SC_OPS);
#endif

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = mouse_read_cb;
    indev_drv.feedback_cb = lz_press_feedback;
    indev_drv.scroll_limit = 6;          /* as on the device */
    g_mouse = lv_indev_drv_register(&indev_drv);

    if(!headless && !g_device) {
        win = SDL_CreateWindow("LimitlezzOS — T-Deck simulator",
                               SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               LZ_W * SCALE, LZ_H * SCALE, 0);
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565,
                                SDL_TEXTUREACCESS_STREAMING, LZ_W, LZ_H);
    }

    /* persistent store on disk so history survives restarts. Headless uses a
     * dedicated dir wiped first, so seeded history persists within the run
     * (the conversation shows full threads) yet shots stay deterministic. */
    lz_svc_set_dirty_cb(on_dirty);
    const char *datadir = g_device ? "lzdata_device" : "lzdata";
    if(g_device) sim_mkdirs(datadir);
    if(storeplay) sim_mkdirs(datadir = "lzdata_play");       /* kept: the second step finds what the first left */
    else if(headless) {
        datadir = "lzdata_shots";
        sim_reset_dir(datadir);
        sim_seed_local_app(datadir);
        sim_seed_appfs(datadir);
    }
    {
        char appfs[160];
        snprintf(appfs, sizeof appfs, "%s/appfs", datadir);
        lz_svc_set_appfs_root(appfs);
    }
    lz_svc_init(datadir, true);
    lz_svc_set_time(1781274180);   /* sim: pretend NTP synced so the clock shows */
    lz_wifi_init();
    lz_dbg_init(g_device ? dev_sink : dbg_stderr_sink, lz_tick_ms);
    static const lz_mirror_io_t mirror_io = { dev_write, lz_tick_ms, malloc };
    lz_mirror_init(&mirror_io);
    lz_dbg_set_input_src("sim");
    {   /* LZ_DEBUG="ui input" overrides the mask; unknown words (-1) ignored */
        const char *dbgenv = getenv("LZ_DEBUG");
        if(dbgenv) {
            long m = lz_dbg_parse_mask(dbgenv);
            if(m >= 0) lz_dbg_set_mask((uint32_t)m);
        }
    }
    lz_ui_init(lv_scr_act());

#ifdef LZ_DRAW_COUNT
    return draw_count_run(fb);
#endif
    if(uitest) {
        extern int focus_selftest(const lv_color_t *fb, const unsigned long *flushed);
        extern int scroll_selftest(const lv_color_t *fb, bool prepared);
        extern int home_touch_test(void (*finger)(int x, int y, bool down));
        extern int news_selftest(const lv_color_t *fb, const unsigned long *flushed, bool prepared);
        extern int app_rt_selftest(const char *datadir, void (*bmp)(const char *), const char *shot_dir);
        extern int card_selftest(void);           /* last: it starts the services again and again */
        extern int settings_selftest(void);
        if(strcmp(argv[1], "--apptest") == 0)
            return app_rt_selftest(datadir, NULL, NULL) + (getenv("LZ_CARD_ONLY") ? card_selftest() : 0) ? 1 : 0;
        extern int mt_channels_ui_test(void);
        extern int mt_preset_ui_test(void);
        extern int mt_phone_ui_test(void);
        extern int mt_trace_ui_test(void);
        if(strcmp(argv[1], "--traceuitest") == 0) return mt_trace_ui_test() != 0;
        if(strcmp(argv[1], "--chanuitest") == 0) return mt_channels_ui_test() + mt_preset_ui_test() + settings_selftest() != 0;
        if(strcmp(argv[1], "--phonetest") == 0) return mt_phone_ui_test() != 0;
        extern int mt_position_ui_test(void);
        extern int ota_ui_selftest(void), ota_selftest(void);
        if(strcmp(argv[1], "--updatetest") == 0) return ota_selftest() + ota_ui_selftest() != 0;
        if(strcmp(argv[1], "--posuitest") == 0) return mt_position_ui_test() != 0;
        if(scrolltest) return scroll_selftest(fb, false);
        if(newstest) return news_selftest(fb, &flushed_px, false);
        bool all = strcmp(argv[1], "--selftest") == 0;
        int bad = all ? lz_pix_selftest(4000, pix_line) + perf_selftest() : 0;
        unsigned sc = lz_sc_frames();
        bad += home_touch_test(sim_finger);
        if(lz_sc_frames() == sc) { printf("FAIL: scroll: Home's page swipes did not go through the compositor\n"); bad++; }
        bad += focus_selftest(fb, &flushed_px);
        bad += news_selftest(fb, &flushed_px, true);
        bad += scroll_selftest(fb, true);
        if(all) bad += mt_channels_ui_test() + mt_preset_ui_test() + mt_phone_ui_test() + mt_position_ui_test();
        bad += heard_selftest() + settings_selftest();
        bad += ota_ui_selftest();
        if(all) bad += app_rt_selftest(datadir, NULL, NULL);
        if(all) bad += mt_trace_ui_test() + card_selftest();
        return bad ? 1 : 0;
    }
    if(appshots) {
        extern int app_rt_selftest(const char *datadir, void (*bmp)(const char *), const char *shot_dir);
        sim_mkdirs(argv[2]);
        return app_rt_selftest(datadir, write_bmp, argv[2]) ? 1 : 0;
    }
    if(storeui) return store_ui();
    if(storeplay) return store_play(argv[2]);
    if(gallery) {
        extern int lq_gallery_shots(const char *dir, void (*wb)(const char *));
        return lq_gallery_shots(argv[2], write_bmp);
    }
    if(headless) {
        if(argc >= 4) { S.settings.look = atoi(argv[3]); lq_set_look((lq_look_t)S.settings.look); }
        if(strcmp(argv[1], "--vcheck") == 0) {
            g_vcheck = argv[2];
            vcheck_init();
            int fails = shots(argv[2]);
            vcheck_states(pump, vcheck_shot);
            return vcheck_report() || fails || g_no_glyph;
        }
        int fails = shots(argv[2]);
        return fails + g_no_glyph;
    }

    if(g_device) {
        dev_mx = SDL_CreateMutex();
        SDL_DetachThread(SDL_CreateThread(dev_reader, "stdin", NULL));
        while(dev_poll()) {
            services_tick();
            lv_timer_handler();
            lz_sc_run();
            lz_mirror_poll(lz_sc_moving() ? 0 : 6);
            SDL_Delay(2);
        }
        return 0;
    }

    bool quit = false;
    while(!quit) {
        SDL_Event e;
        while(SDL_PollEvent(&e)) {
            if(e.type == SDL_QUIT) quit = true;
            else if(e.type == SDL_KEYDOWN) {
                SDL_Keycode k = e.key.keysym.sym;
                /* Ctrl+key: simulated-radio injection controls (don't reach the
                 * UI composer). Ctrl held -> SDL_TEXTINPUT won't fire for these. */
                if(e.key.keysym.mod & KMOD_CTRL) {
                    switch(k) {
                        case SDLK_d: sim_inject_mc_dm_from_limitlezz("hey, you on MeshCore now?"); break;
                        case SDLK_p: sim_inject_mc_public("Limitlezz", "public net check, all good here"); break;
                        case SDLK_n: sim_inject_mc_advert(); break;
                        case SDLK_m: sim_inject_mt_channel_text("anyone on the ridge?"); break;
                        case SDLK_t: sim_inject_mt_dm_to_us("Ridge Hiker", "you copy? need a relay check"); break;
                        case SDLK_i: { static int r; switch(r++ % 3) {
                                          case 0: sim_inject_mt_nodeinfo(); break;
                                          case 1: sim_inject_mt_position(); break;
                                          case 2: sim_inject_mt_telemetry(); break; } break; }
                        case SDLK_b: sim_inject_burst(); break;
                        case SDLK_a: sim_set_auto_traffic(!sim_get_auto_traffic());
                                     printf("[sim] ambient traffic %s\n",
                                            sim_get_auto_traffic() ? "ON" : "OFF"); break;
                        default: break;
                    }
                    lz_note_activity();   /* injected radio activity wakes the screen */
                    lz_rebuild();
                    break;                /* consume; don't fall through to UI keys */
                }
                if(k == SDLK_UP)            lz_ui_key(LZ_K_UP, 0);
                else if(k == SDLK_DOWN)     lz_ui_key(LZ_K_DOWN, 0);
                else if(k == SDLK_LEFT)     lz_ui_key(LZ_K_LEFT, 0);
                else if(k == SDLK_RIGHT)    lz_ui_key(LZ_K_RIGHT, 0);
                else if(k == SDLK_PAGEUP)   lz_ui_key(LZ_K_ENTER, 0);  /* trackball press */
                else if(k == SDLK_RETURN)   lz_ui_key(LZ_K_ENTER, 0);
                else if(k == SDLK_ESCAPE)    lz_ui_key(LZ_K_BACK, 0);   /* nav back */
                else if(k == SDLK_BACKSPACE) lz_ui_key(LZ_K_DEL, 0);    /* delete char / back */
            }
            else if(e.type == SDL_TEXTINPUT) {
                for(const char *p = e.text.text; *p; p++)
                    if(*p > 0) lz_ui_key(LZ_K_CHAR, *p);
            }
            else if(e.type == SDL_MOUSEMOTION) {
                m_x = e.motion.x / SCALE;
                m_y = e.motion.y / SCALE;
            }
            else if(e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                m_x = e.button.x / SCALE;
                m_y = e.button.y / SCALE;
                m_down = true;
                lz_note_activity();         /* touch counts as activity */
            }
            else if(e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT) {
                m_x = e.button.x / SCALE;
                m_y = e.button.y / SCALE;
                m_down = false;
            }
        }
        services_tick();
        lv_timer_handler();
        lz_sc_run();
        SDL_Delay(5);
    }
    SDL_Quit();
    return 0;
}
