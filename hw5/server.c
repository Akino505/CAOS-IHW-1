#include "common.h"

#define MAX_OBS 16
#define OBS_TIMEOUT_MS 5000
#define PEER_TIMEOUT_MS 5000
#define SYNC_RETRY_MS 750

typedef struct {
    int used;
    struct sockaddr_in addr;
    double seen;
} peer_t;

static config_t cfg;
static int fd;
static peer_t sens[MAX_RES], pmp[MAX_PUMP], disp, obs[MAX_OBS];
static double vol[MAX_RES], flow[MAX_PUMP];
static int pump_on[MAX_PUMP], zone[MAX_RES];
static long tick = 0;
static int running = 0, deficit_streak = 0;
static unsigned long sync_generation = 0;
static unsigned long dispatcher_sync_generation = 0;
static double dispatcher_sync_last = 0;
static int dispatcher_sync_acked = 1;
static long n_overflow, n_deficit, n_violation, n_relayed, n_obs_total;
static const char *end_reason = "interrupted by user";

static void to_observers(const char *text) {
    for (int i = 0; i < MAX_OBS; i++)
        if (obs[i].used)
            msg_send(fd, &obs[i].addr, "EV %ld %s", tick, text);
}

static void emit(const char *fmt, ...) {
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    say("SERVER", "%s", text);
    to_observers(text);
}

static double used_power(void) {
    double s = 0;
    for (int p = 0; p < cfg.npump; p++)
        if (pump_on[p])
            s += cfg.pump[p].power;
    return s;
}

static void status_line(char *out, size_t sz) {
    int n = snprintf(out, sz, "ACTUAL levels:");
    for (int r = 0; r < cfg.nres && n < (int)sz; r++)
        n += snprintf(out + n, sz - n, " res%d=%.1f/%.0f", r, vol[r],
                      cfg.res[r].vol);
    n += snprintf(out + n, sz - n,
                  " | power %.0f/%.0f | pumps ON:", used_power(),
                  cfg.power_limit);
    int any = 0;
    for (int p = 0; p < cfg.npump && n < (int)sz; p++)
        if (pump_on[p]) {
            n += snprintf(out + n, sz - n, " %d", p);
            any = 1;
        }
    if (!any && n < (int)sz)
        snprintf(out + n, sz - n, " none");
}

static int missing(void) {
    int m = disp.used ? 0 : 1;
    for (int r = 0; r < cfg.nres; r++)
        if (!sens[r].used)
            m++;
    for (int p = 0; p < cfg.npump; p++)
        if (!pmp[p].used)
            m++;
    return m;
}

static void notify_pstate(int p, const char *why) {
    if (disp.used)
        msg_send(fd, &disp.addr, "PSTATE %d %d %s", p, pump_on[p], why);
}

static void send_dispatcher_snapshot(void) {
    if (!disp.used || dispatcher_sync_acked)
        return;
    msg_send(fd, &disp.addr, "SYNC_BEGIN %lu %d", dispatcher_sync_generation,
             cfg.npump);
    for (int p = 0; p < cfg.npump; p++)
        msg_send(fd, &disp.addr, "PSTATE %d %d sync", p, pump_on[p]);
    msg_send(fd, &disp.addr, "SYNC_END %lu", dispatcher_sync_generation);
    dispatcher_sync_last = now_ms();
}

static peer_t *peer_of(const char *role, int id) {
    if (!strcmp(role, "sensor"))
        return (id >= 0 && id < cfg.nres) ? &sens[id] : NULL;
    if (!strcmp(role, "pump"))
        return (id >= 0 && id < cfg.npump) ? &pmp[id] : NULL;
    if (!strcmp(role, "dispatcher"))
        return &disp;
    return NULL;
}

static void on_hello(const char *role, int id, const struct sockaddr_in *from) {
    double now = now_ms();
    char who[64];
    if (!strcmp(role, "observer")) {
        int slot = -1;
        for (int i = 0; i < MAX_OBS; i++)
            if (obs[i].used && same_addr(&obs[i].addr, from)) {
                slot = i;
                break;
            }
        if (slot < 0)
            for (int i = 0; i < MAX_OBS; i++)
                if (!obs[i].used) {
                    slot = i;
                    break;
                }
        if (slot < 0) {
            msg_send(fd, from, "FULL");
            return;
        }
        int fresh = !obs[slot].used;
        obs[slot].used = 1;
        obs[slot].addr = *from;
        obs[slot].seen = now;
        msg_send(fd, from, "WELCOME %ld", tick);
        if (fresh) {
            char st[300];
            status_line(st, sizeof st);
            msg_send(fd, from, "EV %ld snapshot on connect: %s", tick, st);
            n_obs_total++;
            int cnt = 0;
            for (int i = 0; i < MAX_OBS; i++)
                cnt += obs[i].used;
            emit("observer %s:%d connected (%d active)",
                 inet_ntoa(from->sin_addr), ntohs(from->sin_port), cnt);
        }
        return;
    }
    peer_t *p = peer_of(role, id);
    if (!p) {
        msg_send(fd, from, "ERR bad role/id");
        return;
    }
    int fresh = !p->used || !same_addr(&p->addr, from);
    p->used = 1;
    p->addr = *from;
    p->seen = now;
    msg_send(fd, from, "WELCOME %ld", tick);

    if (!strcmp(role, "dispatcher")) {
        dispatcher_sync_generation = ++sync_generation;
        dispatcher_sync_acked = 0;
        dispatcher_sync_last = 0;
        send_dispatcher_snapshot();
    }

    if (!fresh)
        return;
    snprintf(who, sizeof who, "%s %d", role, id);
    emit("%s connected from %s:%d%s", who, inet_ntoa(from->sin_addr),
         ntohs(from->sin_port), running ? " (rejoined running system)" : "");
    if (!strcmp(role, "pump") && pump_on[id]) {
        pump_on[id] = 0;
        emit("pump %d restarted -> state reset to OFF", id);
        notify_pstate(id, "restart");
    }
    if (!running) {
        int m = missing();
        if (m)
            emit("waiting for %d more participant(s)", m);
    }
}

static void on_bye(const char *role, int id, const struct sockaddr_in *from) {
    if (!strcmp(role, "observer")) {
        for (int i = 0; i < MAX_OBS; i++)
            if (obs[i].used && same_addr(&obs[i].addr, from)) {
                obs[i].used = 0;
                emit("observer %s:%d disconnected", inet_ntoa(from->sin_addr),
                     ntohs(from->sin_port));
            }
        return;
    }
    peer_t *p = peer_of(role, id);
    if (!p || !p->used || !same_addr(&p->addr, from))
        return;
    p->used = 0;
    emit("%s %d disconnected", role, id);
    if (!strcmp(role, "pump") && pump_on[id]) {
        pump_on[id] = 0;
        emit("pump %d lost -> OFF", id);
        notify_pstate(id, "lost");
    }
}

static void on_pack(int p, int on) {
    if (p < 0 || p >= cfg.npump)
        return;
    if (on == pump_on[p])
        return;
    if (on && used_power() + cfg.pump[p].power > cfg.power_limit + 1e-9) {
        n_violation++;
        emit("POWER LIMIT would be exceeded by pump %d (%.0f+%.0f>%.0f): "
             "forced OFF",
             p, used_power(), cfg.pump[p].power, cfg.power_limit);
        if (pmp[p].used)
            msg_send(fd, &pmp[p].addr, "CMD %d 0", p);
        notify_pstate(p, "rejected");
        return;
    }
    pump_on[p] = on;
    emit("pump %d switched %s (power now %.0f/%.0f)", p, on ? "ON" : "OFF",
         used_power(), cfg.power_limit);
    notify_pstate(p, "ok");
}

static int registered_sender(const struct sockaddr_in *from) {
    if (disp.used && same_addr(&disp.addr, from))
        return 1;
    for (int i = 0; i < cfg.nres; i++)
        if (sens[i].used && same_addr(&sens[i].addr, from))
            return 1;
    for (int i = 0; i < cfg.npump; i++)
        if (pmp[i].used && same_addr(&pmp[i].addr, from))
            return 1;
    for (int i = 0; i < MAX_OBS; i++)
        if (obs[i].used && same_addr(&obs[i].addr, from))
            return 1;
    return 0;
}

static void handle(char *buf, const struct sockaddr_in *from) {
    char cmd[16] = {0}, role[16];
    int a = 0, b = 0;
    if (sscanf(buf, "%15s", cmd) != 1)
        return;
    if (!strcmp(cmd, "HELLO")) {
        if (sscanf(buf, "HELLO %15s %d", role, &a) == 2)
            on_hello(role, a, from);
    } else if (!strcmp(cmd, "BYE")) {
        if (sscanf(buf, "BYE %15s %d", role, &a) == 2)
            on_bye(role, a, from);
    } else if (!strcmp(cmd, "PING")) {
        double now = now_ms();
        if (disp.used && same_addr(&disp.addr, from))
            disp.seen = now;
        for (int i = 0; i < cfg.nres; i++)
            if (sens[i].used && same_addr(&sens[i].addr, from))
                sens[i].seen = now;
        for (int i = 0; i < cfg.npump; i++)
            if (pmp[i].used && same_addr(&pmp[i].addr, from))
                pmp[i].seen = now;
        for (int i = 0; i < MAX_OBS; i++)
            if (obs[i].used && same_addr(&obs[i].addr, from))
                obs[i].seen = now;
    } else if (!strcmp(cmd, "SYNC_ACK")) {
        unsigned long generation = 0;
        if (disp.used && same_addr(&disp.addr, from) &&
            sscanf(buf, "SYNC_ACK %lu", &generation) == 1 &&
            generation == dispatcher_sync_generation) {
            dispatcher_sync_acked = 1;
            emit("dispatcher state synchronization %lu acknowledged",
                 generation);
        }
    } else if (!strcmp(cmd, "REPORT")) {
        long seq, tm;
        double level;
        if (sscanf(buf, "REPORT %d %ld %ld %lf", &a, &seq, &tm, &level) == 4 &&
            a >= 0 && a < cfg.nres && sens[a].used &&
            same_addr(&sens[a].addr, from) && seq > 0 && tm >= 0 &&
            isfinite(level) && level >= 0 && level <= cfg.res[a].vol) {
            if (disp.used) {
                msg_send(fd, &disp.addr, "%s", buf);
                n_relayed++;
            }
        } else {
            emit("rejected REPORT from unregistered sensor or with invalid "
                 "data");
        }
    } else if (!strcmp(cmd, "CMD")) {
        if (!disp.used || !same_addr(&disp.addr, from))
            return;
        if (sscanf(buf, "CMD %d %d", &a, &b) == 2 && a >= 0 && a < cfg.npump &&
            (b == 0 || b == 1)) {
            if (pmp[a].used)
                msg_send(fd, &pmp[a].addr, "CMD %d %d", a, b);
            else {
                emit("command for pump %d dropped: pump is not connected", a);
                pump_on[a] = 0;
                notify_pstate(a, "offline");
            }
        }
    } else if (!strcmp(cmd, "PACK")) {
        if (sscanf(buf, "PACK %d %d", &a, &b) == 2 && a >= 0 && a < cfg.npump &&
            pmp[a].used && same_addr(&pmp[a].addr, from) && (b == 0 || b == 1))
            on_pack(a, b);
        else
            emit("rejected PACK from unregistered pump or with invalid data");
    } else if (!strcmp(cmd, "LOG")) {
        if (registered_sender(from))
            to_observers(buf + 4);
    }
}

static void do_tick(void) {
    tick++;
    for (int p = 0; p < cfg.npump; p++) {
        const pump_cfg *pc = &cfg.pump[p];
        double f = 0;
        if (pump_on[p]) {
            f = pc->cap < pc->pipe_cap ? pc->cap : pc->pipe_cap;
            if (pc->from >= 0 && f > vol[pc->from])
                f = vol[pc->from];
        }
        if (f > 0) {
            if (pc->from >= 0)
                vol[pc->from] -= f;
            vol[pc->to] += f;
        }
        if (f > pc->pipe_cap + 1e-9)
            emit("BUG: flow exceeds pipe capacity on pump %d", p);
        if (fabs(f - flow[p]) > 1e-9) {
            if (pc->from >= 0)
                emit("FLOW pump %d (res %d -> res %d): %.1f -> %.1f u/tick%s",
                     p, pc->from, pc->to, flow[p], f,
                     (pump_on[p] && pc->cap > pc->pipe_cap)
                         ? " [limited by pipe]"
                         : "");
            else
                emit("FLOW pump %d (source -> res %d): %.1f -> %.1f u/tick%s",
                     p, pc->to, flow[p], f,
                     (pump_on[p] && pc->cap > pc->pipe_cap)
                         ? " [limited by pipe]"
                         : "");
        }
        flow[p] = f;
    }
    for (int r = 0; r < cfg.nres; r++)
        if (vol[r] > cfg.res[r].vol + 1e-9) {
            emit("ALARM OVERFLOW res %d: %.1f units lost", r,
                 vol[r] - cfg.res[r].vol);
            vol[r] = cfg.res[r].vol;
            n_overflow++;
        }
    for (int d = 0; d < cfg.ndist; d++) {
        const district_cfg *dc = &cfg.dist[d];
        double dem = dc->base + dc->amp * sin(2 * M_PI * tick / dc->period);
        if (dem < 0)
            dem = 0;
        double srv = dem < vol[dc->res] ? dem : vol[dc->res];
        vol[dc->res] -= srv;
        emit("CONSUME district %d (res %d): demand %.1f served %.1f", d,
             dc->res, dem, srv);
        if (srv < dem - 1e-9) {
            emit("ALARM DEFICIT district %d: short by %.1f", d, dem - srv);
            n_deficit++;
        }
    }
    int any_water = 0;
    for (int r = 0; r < cfg.nres; r++)
        if (vol[r] > 1e-9)
            any_water = 1;
    deficit_streak = any_water ? 0 : deficit_streak + 1;

    for (int r = 0; r < cfg.nres; r++) {
        int z =
            vol[r] <= cfg.res[r].low ? -1 : (vol[r] >= cfg.res[r].high ? 1 : 0);
        if (z != zone[r]) {
            if (z == -1)
                emit("THRESHOLD res %d reached LOW (%.1f <= %.0f)", r, vol[r],
                     cfg.res[r].low);
            else if (z == 1)
                emit("THRESHOLD res %d reached HIGH (%.1f >= %.0f)", r, vol[r],
                     cfg.res[r].high);
            else
                emit("THRESHOLD res %d back in normal range (%.1f)", r, vol[r]);
            zone[r] = z;
        }
    }

    char st[300];
    status_line(st, sizeof st);
    emit("TICK %ld %s", tick, st);
    for (int r = 0; r < cfg.nres; r++)
        if (sens[r].used)
            msg_send(fd, &sens[r].addr, "SENSE %ld %d %.3f", tick, r, vol[r]);
    for (int p = 0; p < cfg.npump; p++)
        if (pmp[p].used)
            msg_send(fd, &pmp[p].addr, "TICK %ld", tick);
    if (disp.used)
        msg_send(fd, &disp.addr, "TICK %ld", tick);
}

static void broadcast_all(const char *fmt, const char *arg) {
    for (int i = 0; i < MAX_RES; i++)
        if (sens[i].used)
            msg_send(fd, &sens[i].addr, fmt, arg);
    for (int i = 0; i < MAX_PUMP; i++)
        if (pmp[i].used)
            msg_send(fd, &pmp[i].addr, fmt, arg);
    if (disp.used)
        msg_send(fd, &disp.addr, fmt, arg);
    for (int i = 0; i < MAX_OBS; i++)
        if (obs[i].used)
            msg_send(fd, &obs[i].addr, fmt, arg);
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s <bind_ip> <port> <config>\n", argv[0]);
        return 2;
    }
    if (config_load(argv[3], &cfg) < 0)
        return 1;
    fd = udp_open(argv[1], atoi(argv[2]));
    if (fd < 0)
        return 1;
    install_sigint();

    for (int r = 0; r < cfg.nres; r++)
        vol[r] = cfg.res[r].init;
    for (int r = 0; r < cfg.nres; r++)
        zone[r] =
            vol[r] <= cfg.res[r].low ? -1 : (vol[r] >= cfg.res[r].high ? 1 : 0);

    emit("UDP server on %s:%s | %d reservoirs, %d pumps, %d districts | power "
         "limit %.0f | %s",
         argv[1], argv[2], cfg.nres, cfg.npump, cfg.ndist, cfg.power_limit,
         cfg.ticks ? "limited run" : "unlimited run (Ctrl+C to stop)");
    emit("waiting for %d participant(s): 1 dispatcher, %d sensors, %d pumps",
         missing(), cfg.nres, cfg.npump);

    double next_tick = 0, last_hb = 0;
    char buf[MSG_MAX];
    struct sockaddr_in from;

    while (!g_stop) {
        double now = now_ms();

        for (int i = 0; i < MAX_OBS; i++)
            if (obs[i].used && now - obs[i].seen > OBS_TIMEOUT_MS) {
                obs[i].used = 0;
                emit("observer %s:%d timed out",
                     inet_ntoa(obs[i].addr.sin_addr),
                     ntohs(obs[i].addr.sin_port));
            }
        if (disp.used && now - disp.seen > PEER_TIMEOUT_MS) {
            disp.used = 0;
            dispatcher_sync_acked = 1;
            emit("dispatcher %s:%d timed out", inet_ntoa(disp.addr.sin_addr),
                 ntohs(disp.addr.sin_port));
            for (int p = 0; p < cfg.npump; p++)
                if (pump_on[p]) {
                    if (pmp[p].used)
                        msg_send(fd, &pmp[p].addr, "CMD %d 0", p);
                    pump_on[p] = 0;
                    emit("pump %d forced OFF: dispatcher unavailable", p);
                    notify_pstate(p, "dispatcher-timeout");
                }
        }
        for (int i = 0; i < cfg.nres; i++)
            if (sens[i].used && now - sens[i].seen > PEER_TIMEOUT_MS) {
                sens[i].used = 0;
                emit("sensor %d timed out", i);
            }
        for (int i = 0; i < cfg.npump; i++)
            if (pmp[i].used && now - pmp[i].seen > PEER_TIMEOUT_MS) {
                pmp[i].used = 0;
                emit("pump %d timed out", i);
                if (pump_on[i]) {
                    pump_on[i] = 0;
                    emit("pump %d lost -> OFF", i);
                    notify_pstate(i, "timeout");
                }
            }
        if (disp.used && !dispatcher_sync_acked &&
            now - dispatcher_sync_last >= SYNC_RETRY_MS)
            send_dispatcher_snapshot();

        if (!running) {
            if (missing() == 0) {
                running = 1;
                next_tick = now;
                emit("all participants connected - simulation starts");
            } else if (now - last_hb > 1000) {
                last_hb = now;
                broadcast_all("HB %s", "wait");
            }
        }
        if (running && now >= next_tick) {
            do_tick();
            next_tick += cfg.tick_ms;
            if (next_tick < now)
                next_tick = now;
            if (cfg.ticks > 0 && tick >= cfg.ticks) {
                end_reason = "simulation period finished";
                break;
            }
            if (deficit_streak >= cfg.fatal_ticks) {
                end_reason =
                    "ACCIDENT: water supply impossible (all reservoirs empty)";
                emit("%s", end_reason);
                break;
            }
        }

        int wait = 100;
        if (running) {
            int w = (int)(next_tick - now_ms());
            if (w < wait)
                wait = w < 0 ? 0 : w;
        }
        if (wait_readable(fd, wait) > 0) {
            for (int k = 0; k < 200 && wait_readable(fd, 0) > 0; k++)
                if (msg_recv(fd, buf, sizeof buf, &from) > 0)
                    handle(buf, &from);
        }
    }

    emit("FINISH: %s", end_reason);
    emit("STATS ticks=%ld overflows=%ld deficits=%ld "
         "power_violations_prevented=%ld reports_relayed=%ld "
         "observers_total=%ld",
         tick, n_overflow, n_deficit, n_violation, n_relayed, n_obs_total);
    for (int k = 0; k < 3; k++) {
        broadcast_all("SHUTDOWN %s", "server finished");
        usleep(50000);
    }
    close(fd);
    return 0;
}
