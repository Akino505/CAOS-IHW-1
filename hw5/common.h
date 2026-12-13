/* common.h - общие типы, конфигурация и сетевые помощники для ИДЗ-5 (вариант
 * 48) */
#ifndef COMMON_H
#define COMMON_H

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_RES 8
#define MAX_PUMP 16
#define MAX_DIST 16
#define MSG_MAX 512
#define SERVER_SILENCE_MS 15000

typedef struct {
    double vol, init, low, high;
} reservoir_cfg; /* объём, начальный, пороги */
typedef struct {
    int from, to;
    double cap, power, pipe_cap;
} pump_cfg; /* from=-1: внешний источник */
typedef struct {
    int res;
    double base, amp;
    int period;
} district_cfg; /* потребление: base+amp*sin */

typedef struct {
    int ticks;
    int tick_ms;
    int strategy;
    int delay_max;
    int stale_limit;
    int fatal_ticks;
    double power_limit, loss_prob, dup_prob;
    int nres, npump, ndist;
    reservoir_cfg res[MAX_RES];
    pump_cfg pump[MAX_PUMP];
    district_cfg dist[MAX_DIST];
} config_t;

int config_load(const char *path, config_t *c);

extern volatile sig_atomic_t g_stop;
void install_sigint(void);
double now_ms(void);
void say(const char *tag, const char *fmt, ...);
double rnd01(void);

int addr_make(struct sockaddr_in *a, const char *ip, int port);
int udp_open(const char *bind_ip, int port);
int msg_send(int fd, const struct sockaddr_in *to, const char *fmt, ...);
int msg_recv(int fd, char *buf, size_t sz, struct sockaddr_in *from);
int wait_readable(int fd, int ms);
int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b);

int client_register(int fd, const struct sockaddr_in *srv, const char *role,
                    int id, long *tick);
void say_remote(int fd, const struct sockaddr_in *srv, const char *tag,
                const char *fmt, ...);

#endif
