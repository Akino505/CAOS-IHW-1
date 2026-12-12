#include "common.h"

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <server_ip> <port>\n", argv[0]);
        return 2;
    }
    struct sockaddr_in srv;
    if (addr_make(&srv, argv[1], atoi(argv[2])) < 0) {
        fprintf(stderr, "bad server IP\n");
        return 1;
    }
    int fd = udp_open(NULL, -1);
    if (fd < 0)
        return 1;
    install_sigint();

    long t = 0;
    if (client_register(fd, &srv, "observer", 0, &t) < 0)
        return 0;
    say("OBSERVER", "connected, current tick %ld", t);

    double last_rx = now_ms(), last_ping = now_ms();
    char buf[MSG_MAX];
    struct sockaddr_in from;
    while (!g_stop) {
        int r = wait_readable(fd, 500);
        double now = now_ms();
        if (now - last_ping > 1000) {
            msg_send(fd, &srv, "PING");
            last_ping = now;
        }
        if (r <= 0) {
            if (r == 0 && now - last_rx > SERVER_SILENCE_MS) {
                say("OBSERVER", "server is silent - exiting");
                break;
            }
            continue;
        }
        if (msg_recv(fd, buf, sizeof buf, &from) < 0)
            continue;
        last_rx = now;
        if (!strncmp(buf, "SHUTDOWN", 8)) {
            say("OBSERVER", "server finished - exiting");
            break;
        }
        if (!strncmp(buf, "EV ", 3)) {
            long tk = 0;
            int off = 0;
            sscanf(buf, "EV %ld %n", &tk, &off);
            say("OBS", "t=%-4ld %s", tk, buf + off);
        }
    }
    msg_send(fd, &srv, "BYE observer 0");
    close(fd);
    return 0;
}
