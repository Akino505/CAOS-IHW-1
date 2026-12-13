#include "common.h"

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s <server_ip> <port> <config> <pump_id>\n",
                argv[0]);
        return 2;
    }
    config_t cfg;
    if (config_load(argv[3], &cfg) < 0)
        return 1;
    int me = atoi(argv[4]);
    if (me < 0 || me >= cfg.npump) {
        fprintf(stderr, "no such pump\n");
        return 1;
    }
    const pump_cfg *pc = &cfg.pump[me];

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
    snprintf(tag, sizeof tag, "PUMP %d", me);
    if (client_register(fd, &srv, "pump", me, NULL) < 0)
        return 0;
    say(tag,
        "registered: cap %.1f, power %.0f, pipe cap %.1f, source %d -> res %d "
        "(state OFF)",
        pc->cap, pc->power, pc->pipe_cap, pc->from, pc->to);

    int on = 0;
    long switches = 0;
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
        int p, v;
        if (sscanf(buf, "CMD %d %d", &p, &v) == 2 && p == me) {
            v = v ? 1 : 0;
            if (v != on) {
                on = v;
                switches++;
                say_remote(fd, &srv, tag, "command received: switch %s",
                           on ? "ON" : "OFF");
            }
            msg_send(fd, &srv, "PACK %d %d", me, on);
        }
    }
    msg_send(fd, &srv, "BYE pump %d", me);
    say(tag, "stats: switches=%ld, final state %s", switches,
        on ? "ON" : "OFF");
    close(fd);
    return 0;
}
