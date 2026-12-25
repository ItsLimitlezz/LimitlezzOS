/** Which phone may talk to the companion — see mt_pair.h. */
#include "mt_pair.h"
#include <string.h>

void mt_pair_reset(mt_pair_t *p) { memset(p, 0, sizeof *p); }

bool mt_pair_connected(mt_pair_t *p, uint16_t conn, uint32_t now)
{
    if(p->at != MT_PAIR_NONE) return false;
    p->at = MT_PAIR_PHONE;
    p->conn = conn;
    p->since = now;
    p->pin = 0;
    return true;
}

uint32_t mt_pair_show(mt_pair_t *p, uint32_t random, uint32_t now)
{
    uint32_t pin = 100000 + random % 900000;
    if(p->at != MT_PAIR_PHONE && p->at != MT_PAIR_PIN) return pin;           /* nobody to show it to: nobody can know it */
    p->at = MT_PAIR_PIN;
    p->since = now;
    return p->pin = pin;
}

bool mt_pair_done(mt_pair_t *p, uint16_t conn, bool encrypted, bool authenticated)
{
    if(p->at == MT_PAIR_NONE || p->conn != conn) return false;
    if(!encrypted || !authenticated) {
        if(p->at != MT_PAIR_OPEN && p->fails < 255) p->fails++;
        p->at = MT_PAIR_PHONE;                    /* until it is gone */
        p->pin = 0;
        return false;
    }
    p->at = MT_PAIR_OPEN;
    p->pin = 0;
    p->fails = 0;
    return true;
}

bool mt_pair_gone(mt_pair_t *p, uint16_t conn)
{
    if(p->at == MT_PAIR_NONE || p->conn != conn) return false;
    if(p->at == MT_PAIR_PIN && p->fails < 255) p->fails++;
    p->at = MT_PAIR_NONE;
    p->pin = 0;
    return true;
}

bool mt_pair_late(const mt_pair_t *p, uint32_t now)
{
    return (p->at == MT_PAIR_PHONE || p->at == MT_PAIR_PIN) && now - p->since > MT_PAIR_WAIT_MS;
}

bool mt_pair_open(const mt_pair_t *p, uint16_t conn) { return p->at == MT_PAIR_OPEN && p->conn == conn; }
bool mt_pair_wakes(const mt_pair_t *p) { return p->fails < MT_PAIR_QUIET_AT; }
