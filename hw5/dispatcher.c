#include "common.h"

#define SEEN 32

static config_t cfg;
static int fd;
static struct sockaddr_in srv;
static const char *TAG = "DISPATCHER";

static double blevel[MAX_RES];
static long btm[MAX_RES];
static int bknown[MAX_RES], stale_flag[MAX_RES];
static long seen[MAX_RES][SEEN];
static int seen_pos[MAX_RES];
static int cmd_on[MAX_PUMP];
static int denied[MAX_PUMP];
static unsigned long sync_generation, sync_mask;
static int sync_expected, sync_active;
static long n_new, n_dup, n_stale, n_cmd;

static void on_report(const char *buf) {
    int r;
    long seq, tm;
    double level;
    if (sscanf(buf, "REPORT %d %ld %ld %lf", &r, &seq, &tm, &level) != 4 ||
        r < 0 || r >= cfg.nres)
        return;
    for (int i = 0; i < SEEN; i++)
        if (seen[r][i] == seq && seq != 0) {
            n_dup++;
            say_remote(fd, &srv, TAG,
                       "DUPLICATE seq=%ld from sensor %d ignored", seq, r);
            return;
        }
    seen[r][seen_pos[r]] = seq;
    seen_pos[r] = (seen_pos[r] + 1) % SEEN;
    if (bknown[r] && tm <= btm[r]) {
        n_stale++;
        say_remote(fd, &srv, TAG,
                   "OLD report seq=%ld (t=%ld) from sensor %d ignored: newer "
                   "data (t=%ld) already known",
                   seq, tm, r, btm[r]);
        return;
    }
    blevel[r] = level;
    btm[r] = tm;
    bknown[r] = 1;
    stale_flag[r] = 0;
    n_new++;
    say_remote(fd, &srv, TAG,
               "RECEIVED seq=%ld: res %d belief=%.1f (measured at t=%ld)", seq,
               r, level, tm);
}

static void send_cmd(int p, int on, const char *why) {
    cmd_on[p] = on;
    n_cmd++;
    msg_send(fd, &srv, "CMD %d %d", p, on);
    say_remote(fd, &srv, TAG, "COMMAND pump %d -> %s (%s)", p,
               on ? "ON" : "OFF", why);
}

static double eff(int p) {
    double f = cfg.pump[p].cap < cfg.pump[p].pipe_cap ? cfg.pump[p].cap
                                                      : cfg.pump[p].pipe_cap;
    return f / cfg.pump[p].power;
}
static double urgency(int p) {
    int to = cfg.pump[p].to;
    return blevel[to] / cfg.res[to].vol;
}

static void decide(long t) {
    int want[MAX_PUMP];
    char why[96];

    for (int r = 0; r < cfg.nres; r++)
        if (bknown[r] && t - btm[r] > cfg.stale_limit && !stale_flag[r]) {
            stale_flag[r] = 1;
            say_remote(fd, &srv, TAG,
                       "WARNING: data for res %d is STALE (last measurement "
                       "t=%ld, now t=%ld)",
                       r, btm[r], t);
        }

    for (int p = 0; p < cfg.npump; p++) {
        int to = cfg.pump[p].to, fr = cfg.pump[p].from;
        int need = bknown[to] && blevel[to] <= cfg.res[to].low;
        int full = bknown[to] && blevel[to] >= cfg.res[to].high;
        int srcpoor = fr >= 0 && bknown[fr] && blevel[fr] <= cfg.res[fr].low;
        want[p] = (full || srcpoor) ? 0 : (need ? 1 : -1);
        if (want[p] != 1)
            denied[p] = 0;
    }
    for (int p = 0; p < cfg.npump; p++)
        if (want[p] == 0 && cmd_on[p]) {
            int to = cfg.pump[p].to, fr = cfg.pump[p].from;
            if (bknown[to] && blevel[to] >= cfg.res[to].high)
                snprintf(why, sizeof why, "res %d believed full: %.1f", to,
                         blevel[to]);
            else
                snprintf(why, sizeof why, "source res %d believed low: %.1f",
                         fr, fr >= 0 ? blevel[fr] : 0.0);
            send_cmd(p, 0, why);
        }
    int cand[MAX_PUMP], n = 0;
    for (int p = 0; p < cfg.npump; p++)
        if (want[p] == 1 && !cmd_on[p])
            cand[n++] = p;
    for (int i = 1; i < n; i++) {
        int x = cand[i], j = i - 1;
        while (j >= 0 && (cfg.strategy == 1 ? eff(cand[j]) < eff(x)
                                            : urgency(cand[j]) > urgency(x))) {
            cand[j + 1] = cand[j];
            j--;
        }
        cand[j + 1] = x;
    }
    double power = 0;
    for (int p = 0; p < cfg.npump; p++)
        if (cmd_on[p])
            power += cfg.pump[p].power;
    for (int i = 0; i < n; i++) {
        int p = cand[i], to = cfg.pump[p].to;
        if (power + cfg.pump[p].power <= cfg.power_limit + 1e-9) {
            snprintf(why, sizeof why,
                     "res %d believed low: %.1f<=%.0f, power %.0f/%.0f", to,
                     blevel[to], cfg.res[to].low, power + cfg.pump[p].power,
                     cfg.power_limit);
            send_cmd(p, 1, why);
            power += cfg.pump[p].power;
            denied[p] = 0;
        } else if (!denied[p]) {
            denied[p] = 1;
            say_remote(fd, &srv, TAG,
                       "pump %d NOT switched on: power limit (%.0f+%.0f>%.0f)",
                       p, power, cfg.pump[p].power, cfg.power_limit);
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s <server_ip> <port> <config>\n", argv[0]);
        return 2;
    }
    if (config_load(argv[3], &cfg) < 0)
        return 1;
    if (addr_make(&srv, argv[1], atoi(argv[2])) < 0) {
        fprintf(stderr, "bad server IP\n");
        return 1;
    }
    fd = udp_open(NULL, -1);
    if (fd < 0)
        return 1;
    install_sigint();
    if (client_register(fd, &srv, "dispatcher", 0, NULL) < 0)
        return 0;
    say(TAG, "registered, strategy %d (%s), power limit %.0f", cfg.strategy,
        cfg.strategy == 1 ? "pump efficiency" : "reservoir urgency",
        cfg.power_limit);

    double last_rx = now_ms(), last_ping = now_ms();
    char buf[MSG_MAX];
    struct sockaddr_in from;
    while (!g_stop) {
        int r = wait_readable(fd, 250);
        double now = now_ms();
        if (now - last_ping >= 1000) {
            msg_send(fd, &srv, "PING");
            last_ping = now;
        }
        if (r <= 0) {
            if (r == 0 && now - last_rx > SERVER_SILENCE_MS) {
                say(TAG, "server is silent - exiting");
                break;
            }
            continue;
        }
        if (msg_recv(fd, buf, sizeof buf, &from) < 0)
            continue;
        last_rx = now_ms();
        if (!strncmp(buf, "SHUTDOWN", 8)) {
            say(TAG, "server finished - exiting");
            break;
        }
        if (!strncmp(buf, "REPORT", 6))
            on_report(buf);
        else if (!strncmp(buf, "SYNC_BEGIN", 10)) {
            unsigned long generation;
            int expected;
            if (sscanf(buf, "SYNC_BEGIN %lu %d", &generation, &expected) == 2 &&
                expected >= 0 && expected <= MAX_PUMP) {
                sync_generation = generation;
                sync_expected = expected;
                sync_mask = 0;
                sync_active = 1;
                say(TAG,
                    "receiving authoritative pump-state snapshot %lu (%d "
                    "pumps)",
                    generation, expected);
            }
        } else if (!strncmp(buf, "PSTATE", 6)) {
            int p, on;
            char how[16] = "";
            if (sscanf(buf, "PSTATE %d %d %15s", &p, &on, how) >= 2 && p >= 0 &&
                p < cfg.npump && (on == 0 || on == 1)) {
                if (cmd_on[p] != on)
                    say_remote(
                        fd, &srv, TAG,
                        "pump %d actual state is %s (%s): belief corrected", p,
                        on ? "ON" : "OFF", how);
                cmd_on[p] = on;
                if (sync_active)
                    sync_mask |= (1UL << p);
            }
        } else if (!strncmp(buf, "SYNC_END", 8)) {
            unsigned long generation;
            if (sync_active && sscanf(buf, "SYNC_END %lu", &generation) == 1 &&
                generation == sync_generation) {
                unsigned long expected_mask =
                    sync_expected == 0 ? 0 : ((1UL << sync_expected) - 1UL);
                if (sync_mask == expected_mask) {
                    msg_send(fd, &srv, "SYNC_ACK %lu", sync_generation);
                    say(TAG,
                        "pump-state snapshot %lu complete and acknowledged",
                        sync_generation);
                    sync_active = 0;
                } else {
                    say(TAG,
                        "incomplete pump-state snapshot %lu; waiting for "
                        "server retry",
                        sync_generation);
                    sync_active = 0;
                }
            }
        } else if (!strncmp(buf, "TICK", 4)) {
            long t;
            if (sscanf(buf, "TICK %ld", &t) == 1)
                decide(t);
        }
    }
    msg_send(fd, &srv, "BYE dispatcher 0");
    say(TAG, "stats: new=%ld duplicates=%ld old=%ld commands=%ld", n_new, n_dup,
        n_stale, n_cmd);
    close(fd);
    return 0;
}
