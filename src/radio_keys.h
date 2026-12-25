/* Public-key work, kept off the main loop. Part of backend_sx1262.cpp.
 *
 * On this chip a signature check takes 97 ms, signing 58, and the secret we share with a
 * node 56 (MeshCore) or 34 (Meshtastic): up to six pictures of a list that scrolls. So a
 * task on the other core does it, one job at a time, and the secrets are kept: every
 * message to or from a node needs the same one.
 * The task sees its job and our own keys, and nothing else. Those do not change once they
 * are there, and nobody asks before: the card may fail at the start. A packet that needs
 * something waits in the queue until it is there, with all that came after it (rx_drain):
 * the main loop handles them in the order they came, as ever. */

static uint8_t g_mc_prv[32], g_mc_pub[32];      /* our MeshCore identity */

enum { PK_NONE, PK_MT, PK_MC, PK_VERIFY, PK_SIGN };     /* the secret shared with `pub`; signatures */
typedef struct {
    uint8_t kind, len;                          /* len: of msg */
    bool    ok;                                 /* the result, and in `out` the secret or our signature */
    uint8_t pub[32];
    uint8_t msg[32 + 4 + MC_MAX_ADVERT_DATA_SIZE];
    uint8_t out[64];                            /* PK_VERIFY: the signature to check */
} pk_job_t;

#define PK_KEEP       64                        /* secrets; the oldest is replaced */
#define PK_TASK_STACK 3072                      /* deepest call path 1632 bytes (PK_MC), one interrupt frame and the vector registers 540: 900 to spare */
static pk_job_t *g_pk;                          /* PSRAM. [0]: the job the task has or had last; then the secrets */
static uint32_t  g_pk_busy;                     /* [0] is the task's. The main loop sets it, the task clears it */
static int       g_pk_n;
static struct { uint32_t task, here, max_ms; } g_pk_stats;      /* `rf` */

static void pk_run(pk_job_t *j)
{
    j->ok = true;
    switch(j->kind) {
        case PK_MT:     j->ok = lz_mtpki_secret(j->pub, j->out); break;
        case PK_MC:     mc_ed25519_dh(j->out, j->pub, g_mc_prv); break;
        case PK_SIGN:   Ed25519::sign(j->out, g_mc_prv, j->pub, j->msg, j->len); break;
        case PK_VERIFY: j->ok = Ed25519::verify(j->out, j->pub, j->msg, j->len); break;
    }
}

#ifndef LZ_HOP_HOST
static TaskHandle_t g_pk_task;
static void pk_task(void *)
{
    for(;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if(!__atomic_load_n(&g_pk_busy, __ATOMIC_ACQUIRE)) continue;
        uint32_t t0 = millis();
        pk_run(&g_pk[0]);
        t0 = millis() - t0;
        if(t0 > g_pk_stats.max_ms) g_pk_stats.max_ms = t0;
        __atomic_store_n(&g_pk_busy, 0, __ATOMIC_RELEASE);
    }
}
static void pk_wake(void) { xTaskNotifyGive(g_pk_task); }
static void pk_start(void)
{
    g_pk = (pk_job_t *)heap_caps_calloc(1 + PK_KEEP, sizeof(pk_job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(g_pk) xTaskCreatePinnedToCore(pk_task, "lz_keys", PK_TASK_STACK, NULL, 1, &g_pk_task, 0);
}
static uint32_t pk_stack_free(void) { return g_pk_task ? uxTaskGetStackHighWaterMark(g_pk_task) : 0; }
#else                                           /* host tests: no task, all at once */
static void *g_pk_task;
static void pk_wake(void) {}
static void pk_start(void) {}
static uint32_t pk_stack_free(void) { return 0; }
#endif

static pk_job_t pk_secret(int kind, const uint8_t pub[32])
{
    pk_job_t j;
    memset(&j, 0, sizeof j);
    j.kind = (uint8_t)kind;
    memcpy(j.pub, pub, 32);
    return j;
}

/* this job, done */
static const pk_job_t *pk_find(const pk_job_t *q)
{
    bool busy = __atomic_load_n(&g_pk_busy, __ATOMIC_ACQUIRE);
    for(int i = busy; g_pk && i <= PK_KEEP; i++) {
        const pk_job_t *j = &g_pk[i];
        if(j->kind == q->kind && j->len == q->len && !memcmp(j->pub, q->pub, 32) && !memcmp(j->msg, q->msg, q->len) &&
           (q->kind != PK_VERIFY || !memcmp(j->out, q->out, 64))) return j;
    }
    return NULL;
}

static void pk_keep(const pk_job_t *j)
{
    if(g_pk && (j->kind == PK_MT || j->kind == PK_MC)) g_pk[1 + g_pk_n++ % PK_KEEP] = *j;
}

/* Can pk_get() answer at once? If not, the task is given the job, as soon as it is free:
 * ask again in the next pass. */
static bool pk_ask(const pk_job_t *q)
{
    if(!g_pk_task || pk_find(q)) return true;
    if(__atomic_load_n(&g_pk_busy, __ATOMIC_ACQUIRE)) return false;
    pk_keep(&g_pk[0]);
    g_pk[0] = *q;
    g_pk_stats.task++;
    __atomic_store_n(&g_pk_busy, 1, __ATOMIC_RELEASE);
    pk_wake();
    return false;
}

/* the job, done: here and now if it was not asked for */
static const pk_job_t *pk_get(pk_job_t *q)
{
    const pk_job_t *j = pk_find(q);
    if(j) return j;
    pk_run(q);
    pk_keep(q);
    g_pk_stats.here++;
    return q;
}
