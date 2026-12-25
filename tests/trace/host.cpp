/* The device among stock ones: the real radio driver with RadioLib on the simulated board (../radio_bus), the
 * real services and the real link of the phone app. For trace_test.py.
 *   host <port> <data folder>
 * Commands on stdin, one a line, each answered with "ok" or "err":
 *   console <line>   "mt <line>" of the serial console; what it prints later comes as "said <line>"
 *   hear <hex>       a frame arrives over LoRa, with 6 dB as between stock ones
 *   id               our node id
 * Each frame that goes on the air is printed as "air <hex>" when it starts. */
#include "../radio_bus/board.h"
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include "backend_sx1262.cpp"
extern "C" {
#include "services/mt_channels.h"
void lz_mtc_poll(void);
void lz_mtc_ble_poll(void);
void lz_mtc_set_active(bool on);
}
bool phone_open(int port);
void phone_poll(void);

void board_sign(uint8_t sig[64], const uint8_t *, const void *, size_t, int) { memset(sig, 0, 64); }      /* MeshCore only */
/* no key pair for direct messages: traces never use one */
void           lz_mtpki_init(void) {}
bool           lz_mtpki_ready(void) { return false; }
const uint8_t *lz_mtpki_pubkey(void) { return nullptr; }
bool           lz_mtpki_secret(const uint8_t *, uint8_t *) { return false; }
int            lz_mtpki_decrypt(const uint8_t *, uint32_t, uint32_t, const uint8_t *, int, uint8_t *, int) { return -1; }
int            lz_mtpki_encrypt(const uint8_t *, uint32_t, uint32_t, const uint8_t *, int, uint8_t *, int) { return -1; }
int            SerialPort::printf(const char *, ...) { return 0; }
extern "C" uint32_t lz_tick_ms(void) { return millis(); }

static bool in_command;
static void say(const char *line) { printf("%s%s\n", in_command ? "" : "said ", line); }

static bool command(char *line)
{
    if(!strncmp(line, "console ", 8)) { lz_chan_command(line + 8, say); return true; }
    if(!strcmp(line, "id")) { printf("!%08x\n", (unsigned)lz_svc_identity()->num); return true; }
    if(!strncmp(line, "hear ", 5)) {
        std::string s;
        for(char *p = line + 5; p[0] && p[1]; p += 2) { char h[3] = { p[0], p[1], 0 }; s += (char)strtol(h, nullptr, 16); }
        const rf_prof_t &r = g_prof[PROF_MT];
        board_radio.air.push_back({ board_now() + MS(1), r.freq, r.sf, r.bw, 16, s });
        return true;
    }
    return false;
}

static double real_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int port;
static const char *folder;
static void loop_task(void *)
{
    board_radio.snr = 6 * 4;
    lz_svc_init(folder, false);
    lz_backend_set_networks(true, false);
    lz_backend_init();
    lz_mtc_set_active(true);
    puts("ready");
    static char line[1200];
    size_t len = 0, sent = 0;
    double zero = real_ms() - board_now() / 1e6;
    for(;;) {
        struct pollfd p = { 0, POLLIN, 0 };
        while(poll(&p, 1, 0) > 0) {
            char c;
            if(read(0, &c, 1) != 1) _exit(0);                /* the test is over */
            if(c != '\n') { if(len < sizeof line - 1) line[len++] = c; continue; }
            line[len] = 0; len = 0;
            in_command = true;
            bool ok = command(line);
            puts(ok ? "ok" : "err");
            in_command = false;
        }
        phone_poll();
        lz_mtc_poll();
        lz_mtc_ble_poll();
        lz_svc_loop();
        lz_backend_loop();
        for(; sent < board_radio.sent.size(); sent++) {
            printf("air ");
            for(unsigned char c : board_radio.sent[sent].data) printf("%02x", c);
            puts("");
        }
        delay(4);
        double ahead = board_now() / 1e6 - (real_ms() - zero);          /* the board's clock keeps up with ours */
        if(ahead > 1) usleep((useconds_t)(ahead * 1000));
    }
}

int main(int argc, char **argv)
{
    if(argc < 3) return 2;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    port = atoi(argv[1]); folder = argv[2];
    if(!phone_open(port)) { perror("port"); return 1; }
    srand((unsigned)time(nullptr) ^ (unsigned)getpid());
    board_run(loop_task);
}
