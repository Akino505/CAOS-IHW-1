#include "common.h"

#define QMAX 64
typedef struct {
    int used;
    long due, seq, tm;
    char text[96];
} pending_t;

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr,
                "usage: %s <server_ip> <port> <config> <res_id> [seed]\n",
                argv[0]);
        return 2;
    }
    config_t cfg;
    if (config_load(argv[3], &cfg) < 0)
        return 1;
    int me = atoi(argv[4]);
    if (me < 0 || me >= cfg.nres) {
        fprintf(stderr, "no such reservoir\n");
        return 1;
    }
    unsigned seed = argc > 5 ? (unsigned)atoi(argv[5])
                             : (unsigned)time(NULL) ^ (unsigned)getpid();
    srand(seed + (unsigned)me);

    struct sockaddr_in srv;
    if (addr_make(&srv, argv[1], atoi(argv[2])) < 0) {
        fprintf(stderr, "bad server IP\n");
        return 1;
    }
    int fd = udp_open(NULL, -1);
    if (fd < 0)
        return 1;
    install_sigint();

    char tag[32];
    snprintf(tag, sizeof tag, "SENSOR %d", me);
    long tick0 = 0;
    if (client_register(fd, &srv, "sensor", me, &tick0) < 0)
        return 0;
    say(tag, "registered (seed %u, loss %.0f%%, dup %.0f%%, delay 0..%d ticks)",
        seed, cfg.loss_prob * 100, cfg.dup_prob * 100, cfg.delay_max);

    long seq = tick0 * 10;
    pending_t q[QMAX];
    memset(q, 0, sizeof q);
    long sent = 0, lost = 0, dups = 0;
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
                say(tag, "server is silent - exiting");
                break;
            }
            continue;
        }
        if (msg_recv(fd, buf, sizeof buf, &from) < 0)
            continue;
        last_rx = now_ms();
        if (!strncmp(buf, "SHUTDOWN", 8)) {
            say(tag, "server finished - exiting");
            break;
        }
        if (strncmp(buf, "SENSE", 5))
            continue;

        long t;
        int res;
        double level;
        if (sscanf(buf, "SENSE %ld %d %lf", &t, &res, &level) != 3 || res != me)
            continue;

        seq++;
        say_remote(fd, &srv, tag, "MEASURE t=%ld level=%.1f seq=%ld", t, level,
                   seq);
        if (rnd01() < cfg.loss_prob) {
            lost++;
            say_remote(fd, &srv, tag, "message seq=%ld LOST in the channel",
                       seq);
        } else {
            long d = (long)(rnd01() * (cfg.delay_max + 1));
            int copies = 1 + (rnd01() < cfg.dup_prob ? 1 : 0);
            for (int c = 0; c < copies; c++) {
                long due =
                    t + d + (c ? 1 + (long)(rnd01() * (cfg.delay_max + 1)) : 0);
                int slot = -1;
                for (int i = 0; i < QMAX; i++)
                    if (!q[i].used) {
                        slot = i;
                        break;
                    }
                if (slot < 0) {
                    say(tag, "delay queue full, message dropped");
                    lost++;
                    continue;
                }
                q[slot].used = 1;
                q[slot].due = due;
                q[slot].seq = seq;
                q[slot].tm = t;
                snprintf(q[slot].text, sizeof q[slot].text,
                         "REPORT %d %ld %ld %.3f", me, seq, t, level);
                if (c) {
                    dups++;
                    say_remote(fd, &srv, tag,
                               "message seq=%ld will be DUPLICATED", seq);
                }
            }
        }
        for (int i = 0; i < QMAX; i++)
            if (q[i].used && q[i].due <= t) {
                msg_send(fd, &srv, "%s", q[i].text);
                sent++;
                say_remote(
                    fd, &srv, tag,
                    "SEND seq=%ld (measured at t=%ld, delayed %ld ticks)",
                    q[i].seq, q[i].tm, t - q[i].tm);
                q[i].used = 0;
            }
    }
    msg_send(fd, &srv, "BYE sensor %d", me);
    say(tag, "stats: sent=%ld lost=%ld duplicated=%ld", sent, lost, dups);
    close(fd);
    return 0;
}
