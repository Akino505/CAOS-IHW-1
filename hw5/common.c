#include "common.h"

volatile sig_atomic_t g_stop = 0;
static double t0 = -1;

static void on_sigint(int s) {
    (void)s;
    g_stop = 1;
}

void install_sigint(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

void say(const char *tag, const char *fmt, ...) {
    char buf[MSG_MAX + 64];
    if (t0 < 0)
        t0 = now_ms();
    int n = snprintf(buf, sizeof buf, "[%7.2f] %-11s ",
                     (now_ms() - t0) / 1000.0, tag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof buf - n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(buf);
    buf[len++] = '\n';
    if (write(STDOUT_FILENO, buf, len) < 0) { /* вывод не критичен */
    }
}

double rnd01(void) { return rand() / (RAND_MAX + 1.0); }

int config_load(const char *path, config_t *c) {
    memset(c, 0, sizeof *c);
    c->ticks = 100;
    c->tick_ms = 200;
    c->power_limit = 1e9;
    c->stale_limit = 10;
    c->fatal_ticks = 5;

    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    char line[256], key[32];
    int ln = 0, ok = 1;
    int have_res[MAX_RES] = {0}, have_pump[MAX_PUMP] = {0};

    while (fgets(line, sizeof line, f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h)
            *h = 0;
        if (sscanf(line, "%31s", key) != 1)
            continue;
        int id, r = 0;
        if (!strcmp(key, "ticks"))
            r = sscanf(line, "%*s %d", &c->ticks);
        else if (!strcmp(key, "tick_ms"))
            r = sscanf(line, "%*s %d", &c->tick_ms);
        else if (!strcmp(key, "strategy"))
            r = sscanf(line, "%*s %d", &c->strategy);
        else if (!strcmp(key, "delay_max"))
            r = sscanf(line, "%*s %d", &c->delay_max);
        else if (!strcmp(key, "stale_limit"))
            r = sscanf(line, "%*s %d", &c->stale_limit);
        else if (!strcmp(key, "fatal_ticks"))
            r = sscanf(line, "%*s %d", &c->fatal_ticks);
        else if (!strcmp(key, "power_limit"))
            r = sscanf(line, "%*s %lf", &c->power_limit);
        else if (!strcmp(key, "loss_prob"))
            r = sscanf(line, "%*s %lf", &c->loss_prob);
        else if (!strcmp(key, "dup_prob"))
            r = sscanf(line, "%*s %lf", &c->dup_prob);
        else if (!strcmp(key, "reservoir")) { /* id vol init low high */
            reservoir_cfg t;
            r = sscanf(line, "%*s %d %lf %lf %lf %lf", &id, &t.vol, &t.init,
                       &t.low, &t.high);
            if (r == 5 && id >= 0 && id < MAX_RES && t.low < t.high &&
                t.high <= t.vol && t.init >= 0 && t.init <= t.vol) {
                c->res[id] = t;
                have_res[id] = 1;
                if (id + 1 > c->nres)
                    c->nres = id + 1;
            } else
                r = 0;
        } else if (!strcmp(key, "pump")) {
            pump_cfg t;
            r = sscanf(line, "%*s %d %d %d %lf %lf %lf", &id, &t.from, &t.to,
                       &t.cap, &t.power, &t.pipe_cap);
            if (r == 6 && id >= 0 && id < MAX_PUMP && t.to >= 0 &&
                t.to < MAX_RES && t.from >= -1 && t.from < MAX_RES &&
                t.from != t.to) {
                c->pump[id] = t;
                have_pump[id] = 1;
                if (id + 1 > c->npump)
                    c->npump = id + 1;
            } else
                r = 0;
        } else if (!strcmp(key, "district")) {
            district_cfg t;
            r = sscanf(line, "%*s %d %d %lf %lf %d", &id, &t.res, &t.base,
                       &t.amp, &t.period);
            if (r == 5 && id >= 0 && id < MAX_DIST && t.res >= 0 &&
                t.res < MAX_RES && t.period > 0) {
                c->dist[id] = t;
                if (id + 1 > c->ndist)
                    c->ndist = id + 1;
            } else
                r = 0;
        } else {
            fprintf(stderr, "%s:%d: unknown key '%s'\n", path, ln, key);
            ok = 0;
            continue;
        }
        if (r < 1) {
            fprintf(stderr, "%s:%d: bad value for '%s'\n", path, ln, key);
            ok = 0;
        }
    }
    fclose(f);

    for (int i = 0; i < c->nres; i++)
        if (!have_res[i]) {
            fprintf(stderr, "%s: reservoir ids must be 0..n-1 (missing %d)\n",
                    path, i);
            ok = 0;
        }
    for (int i = 0; i < c->npump; i++)
        if (!have_pump[i]) {
            fprintf(stderr, "%s: pump ids must be 0..n-1 (missing %d)\n", path,
                    i);
            ok = 0;
        }
    for (int i = 0; i < c->npump; i++)
        if (c->pump[i].to >= c->nres || c->pump[i].from >= c->nres) {
            fprintf(stderr, "%s: pump %d refers to unknown reservoir\n", path,
                    i);
            ok = 0;
        }
    for (int i = 0; i < c->ndist; i++)
        if (c->dist[i].res >= c->nres) {
            fprintf(stderr, "%s: district %d refers to unknown reservoir\n",
                    path, i);
            ok = 0;
        }
    if (c->nres == 0 || c->npump == 0 || c->ndist == 0) {
        fprintf(stderr, "%s: need reservoirs, pumps and districts\n", path);
        ok = 0;
    }
    if (c->ticks < 0 || c->tick_ms < 1 || c->strategy < 0 || c->strategy > 1 ||
        c->delay_max < 0 || c->stale_limit < 0 || c->fatal_ticks <= 0 ||
        !isfinite(c->power_limit) || c->power_limit < 0 ||
        !isfinite(c->loss_prob) || c->loss_prob < 0 || c->loss_prob > 1 ||
        !isfinite(c->dup_prob) || c->dup_prob < 0 || c->dup_prob > 1) {
        fprintf(stderr, "%s: invalid global numeric parameter\n", path);
        ok = 0;
    }

    for (int i = 0; i < c->nres; i++) {
        const reservoir_cfg *v = &c->res[i];
        if (!have_res[i] || !isfinite(v->vol) || !isfinite(v->init) ||
            !isfinite(v->low) || !isfinite(v->high) || v->vol <= 0 ||
            v->init < 0 || v->init > v->vol || v->low < 0 ||
            v->low >= v->high || v->high > v->vol) {
            fprintf(stderr,
                    "%s: invalid physical parameters for reservoir %d\n", path,
                    i);
            ok = 0;
        }
    }
    for (int i = 0; i < c->npump; i++) {
        const pump_cfg *v = &c->pump[i];
        if (!have_pump[i] || !isfinite(v->cap) || !isfinite(v->power) ||
            !isfinite(v->pipe_cap) || v->cap <= 0 || v->power <= 0 ||
            v->pipe_cap <= 0) {
            fprintf(stderr, "%s: invalid physical parameters for pump %d\n",
                    path, i);
            ok = 0;
        }
    }
    for (int i = 0; i < c->ndist; i++) {
        const district_cfg *v = &c->dist[i];
        if (!isfinite(v->base) || !isfinite(v->amp) || v->base < 0 ||
            v->amp < 0 || v->period <= 0) {
            fprintf(stderr, "%s: invalid parameters for district %d\n", path,
                    i);
            ok = 0;
        }
    }
    return ok ? 0 : -1;
}

int addr_make(struct sockaddr_in *a, const char *ip, int port) {
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    return inet_pton(AF_INET, ip, &a->sin_addr) == 1 ? 0 : -1;
}

int udp_open(const char *bind_ip, int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    if (port >= 0) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a;
        if (addr_make(&a, bind_ip ? bind_ip : "0.0.0.0", port) < 0) {
            fprintf(stderr, "bad IP address '%s'\n", bind_ip);
            close(fd);
            return -1;
        }
        if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
            perror("bind");
            close(fd);
            return -1;
        }
    }
    return fd;
}

int msg_send(int fd, const struct sockaddr_in *to, const char *fmt, ...) {
    char buf[MSG_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if (n >= (int)sizeof buf)
        n = sizeof buf - 1;
    return (int)sendto(fd, buf, (size_t)n, 0, (const struct sockaddr *)to,
                       sizeof *to);
}

int msg_recv(int fd, char *buf, size_t sz, struct sockaddr_in *from) {
    socklen_t len = sizeof *from;
    ssize_t n = recvfrom(fd, buf, sz - 1, 0, (struct sockaddr *)from, &len);
    if (n < 0)
        return -1;
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    return (int)n;
}

int wait_readable(int fd, int ms) {
    struct pollfd p = {fd, POLLIN, 0};
    int r = poll(&p, 1, ms);
    return r < 0 ? -1 : r;
}

int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr &&
           a->sin_port == b->sin_port;
}

int client_register(int fd, const struct sockaddr_in *srv, const char *role,
                    int id, long *tick) {
    char buf[MSG_MAX];
    struct sockaddr_in from;
    int attempt = 0;
    while (!g_stop) {
        msg_send(fd, srv, "HELLO %s %d", role, id);
        if (attempt++ % 5 == 0)
            say(role, "connecting to server...");
        double until = now_ms() + 1000;
        while (!g_stop && now_ms() < until) {
            int r = wait_readable(fd, (int)(until - now_ms()) + 1);
            if (r <= 0)
                continue;
            if (msg_recv(fd, buf, sizeof buf, &from) < 0)
                continue;
            if (!strncmp(buf, "WELCOME", 7)) {
                long t = 0;
                sscanf(buf, "WELCOME %ld", &t);
                if (tick)
                    *tick = t;
                return 0;
            }
            if (!strncmp(buf, "SHUTDOWN", 8))
                return -1;
            if (!strncmp(buf, "ERR", 3) || !strncmp(buf, "FULL", 4)) {
                say(role, "server refused: %s", buf);
                return -1;
            }
        }
    }
    return -1;
}

void say_remote(int fd, const struct sockaddr_in *srv, const char *tag,
                const char *fmt, ...) {
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    say(tag, "%s", text);
    msg_send(fd, srv, "LOG %s: %s", tag, text);
}
