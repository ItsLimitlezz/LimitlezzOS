#include "services/ota_boot.h"
#include <stdio.h>
#include <string.h>

static void boot_reason(lz_ota_boot_decision_t *out, const char *reason)
{
    snprintf(out->reason, sizeof out->reason, "%s", reason);
}

static bool decide(lz_ota_boot_decision_t *out, lz_ota_boot_action_t action,
                   bool apps, bool updates, const char *reason)
{
    out->action = action;
    out->allow_app_launch = apps;
    out->allow_new_update = updates;
    boot_reason(out, reason);
    return true;
}

const char *lz_ota_boot_action_name(lz_ota_boot_action_t action)
{
    switch(action) {
    case LZ_OTA_BOOT_CLEAN:          return "clean";
    case LZ_OTA_BOOT_PENDING_VERIFY: return "pending-verify";
    case LZ_OTA_BOOT_MARK_VALID:     return "mark-valid";
    case LZ_OTA_BOOT_ROLLBACK:       return "rollback";
    default:                         return "unknown";
    }
}

bool lz_ota_boot_decide(const lz_ota_boot_signals_t *signals,
                        lz_ota_boot_decision_t *out)
{
    if(!out) return false;
    memset(out, 0, sizeof *out);
    if(!signals)
        return decide(out, LZ_OTA_BOOT_ROLLBACK, false, false, "missing boot signals");
    if(!signals->pending_verify)
        return decide(out, LZ_OTA_BOOT_CLEAN, true, true, "normal boot");
    if(signals->critical_fault)
        return decide(out, LZ_OTA_BOOT_ROLLBACK, false, false, "critical fault before confirmation");
    if(!signals->boot_selftest_passed)
        return decide(out, LZ_OTA_BOOT_ROLLBACK, false, false, "boot selftest failed");
    if(signals->user_confirmed)
        return decide(out, LZ_OTA_BOOT_MARK_VALID, true, true, "confirmed healthy");
    return decide(out, LZ_OTA_BOOT_PENDING_VERIFY, false, false, "waiting for confirmation");
}

void lz_ota_health_begin(lz_ota_health_t *h, uint32_t now_ms)
{
    memset(h, 0, sizeof *h);
    h->begin_ms = h->last_ms = h->steady_ms = now_ms;
}

void lz_ota_health_tick(lz_ota_health_t *h, uint32_t now_ms, bool ready, uint32_t frames,
                        lz_ota_boot_signals_t *out)
{
    if((ready && !h->ready) || now_ms - h->last_ms > LZ_OTA_STALL_MS) h->steady_ms = now_ms;
    if(ready && !h->ready) h->frames = frames;
    h->ready = ready;
    h->last_ms = now_ms;
    out->user_confirmed = ready && frames != h->frames && now_ms - h->steady_ms >= LZ_OTA_STEADY_MS;
    out->boot_selftest_passed = out->user_confirmed || now_ms - h->begin_ms < LZ_OTA_TRIAL_MS;
}

static bool self_check(bool expr, char *err, int err_cap, const char *msg)
{
    if(expr) return true;
    if(err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg);
    return false;
}

bool lz_ota_boot_selftest(char *err, int err_cap)
{
    if(err && err_cap > 0) err[0] = 0;
    lz_ota_boot_decision_t d;
    lz_ota_boot_signals_t s;

    memset(&s, 0, sizeof s);
    if(!self_check(lz_ota_boot_decide(&s, &d) &&
                   d.action == LZ_OTA_BOOT_CLEAN &&
                   d.allow_app_launch && d.allow_new_update,
                   err, err_cap, "clean boot failed"))
        return false;

    memset(&s, 0, sizeof s);
    s.pending_verify = true;
    s.boot_selftest_passed = true;
    if(!self_check(lz_ota_boot_decide(&s, &d) &&
                   d.action == LZ_OTA_BOOT_PENDING_VERIFY &&
                   !d.allow_app_launch && !d.allow_new_update,
                   err, err_cap, "pending boot failed"))
        return false;

    s.user_confirmed = true;
    if(!self_check(lz_ota_boot_decide(&s, &d) &&
                   d.action == LZ_OTA_BOOT_MARK_VALID &&
                   d.allow_app_launch && d.allow_new_update,
                   err, err_cap, "confirm boot failed"))
        return false;

    memset(&s, 0, sizeof s);
    s.pending_verify = true;
    if(!self_check(lz_ota_boot_decide(&s, &d) &&
                   d.action == LZ_OTA_BOOT_ROLLBACK &&
                   !d.allow_app_launch && !d.allow_new_update &&
                   strcmp(d.reason, "boot selftest failed") == 0,
                   err, err_cap, "failed selftest decision failed"))
        return false;

    s.boot_selftest_passed = true;
    s.user_confirmed = true;
    s.critical_fault = true;
    if(!self_check(lz_ota_boot_decide(&s, &d) &&
                   d.action == LZ_OTA_BOOT_ROLLBACK &&
                   strcmp(d.reason, "critical fault before confirmation") == 0,
                   err, err_cap, "fault decision failed"))
        return false;

    /* the trial, from 1 s before the clock wraps around, one tick per 100 ms */
    static const struct { uint32_t ready_at, frame_at, stall_at, valid_at; } T[] = {
        { 3000, 3100, 0, 23000 }, { 3000, 30000, 0, 30000 }, { 3000, 3100, 20000, 46000 },
        { 3000, UINT32_MAX, 0, 0 }, { UINT32_MAX, 100, 0, 0 },          /* 0 = goes back */
    };
    for(int i = 0; i < (int)(sizeof T / sizeof T[0]); i++) {
        lz_ota_health_t h;
        uint32_t t0 = UINT32_MAX - 1000, t = 0;
        lz_ota_health_begin(&h, t0);
        memset(&s, 0, sizeof s);
        s.pending_verify = true;
        do {
            t += 100;
            if(T[i].stall_at && t == T[i].stall_at) t += 6000;
            lz_ota_health_tick(&h, t0 + t, t >= T[i].ready_at, t >= T[i].frame_at ? 2 : 1, &s);
            lz_ota_boot_decide(&s, &d);
        } while(d.action == LZ_OTA_BOOT_PENDING_VERIFY && t < 2 * LZ_OTA_TRIAL_MS);
        if(!self_check(T[i].valid_at ? d.action == LZ_OTA_BOOT_MARK_VALID && t == T[i].valid_at
                                     : d.action == LZ_OTA_BOOT_ROLLBACK && t == LZ_OTA_TRIAL_MS,
                       err, err_cap, "health check failed"))
            return false;
    }

    return true;
}
