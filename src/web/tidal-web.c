/*
 * tidal-web - the bedside screen, served from the QNX target itself.
 *
 * A small single-threaded HTTP server (poll()) at low priority:
 *   GET  /              dashboard (embedded HTML)
 *   GET  /stream        Server-Sent Events: waveforms at 250 Hz + status
 *   GET  /api/state     one JSON status snapshot
 *   POST /api/settings  ?pinsp=&peep=&rate=&ti=&trig=&rise=&ppeak=&vtlow=&apnea=
 *   POST /api/patient   ?r=&c=&effort=&ebpm=&fault=none|disconnect|occlusion|stuck
 *   POST /api/action    ?do=kill|hang|resume|storm_on|storm_off|rt_on|rt_off|
 *                           guard_on|guard_off|ack|reset_stats|rogue|crash_guard
 *
 * Least privilege: the server opens the driver read-only and maps the shared
 * state read-only, binds its port, then drops root (uid TIDAL_WEB_UID). It cannot
 * write shared memory, signal the controller or change the plant; every
 * fault-lab action (patient-circuit faults included) is a request to tidal-guard, which carries them out only if it was started with -L.
 * Bind address: -b ADDR (default 0.0.0.0, needed behind QEMU port forwarding).
 *
 * Settings go to ventd by MsgSend() (QNX priority inheritance: ventd's settings
 * thread runs at this low priority while it handles the request, so a busy
 * dashboard can never disturb the 1 kHz loop).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/socket.h>
#include <sys/syspage.h>
#include "tidal.h"

extern const char _binary_index_html_start[];
extern const char _binary_index_html_end[];

#define MAX_CLIENTS 16
#define PUSH_NS (40ull * 1000000ull)
#define DECIM 4

typedef struct {
    int fd;
    int stream;
    uint64_t next;          /* next ring index to send */
    char req[2048];
    int reqlen;
    int pushes;
} client_t;

static const tidal_shm_t *shm;           /* read-only mapping */
static _Atomic uint32_t storm_threads;
static int guard_coid = -1;
static const char *bind_addr = "0.0.0.0";
static int hw_fd = -1;
static _Atomic uint32_t hw_gen;           /* driver generation hw_fd was opened on */
static int vent_coid = -1;
static client_t cl[MAX_CLIENTS];
static int port = 8080;

/* The driver may be restarted by the guard: reopen (read only) once a new
 * one has published itself, and never wait on it for long. */
static int hw(void)
{
    uint32_t g = atomic_load(&shm->driver_gen);
    if (g != atomic_load(&hw_gen)) {
        int nfd = open(TIDAL_HW_PATH, O_RDONLY | O_CLOEXEC);
        if (nfd >= 0) { int old = hw_fd; hw_fd = nfd; atomic_store(&hw_gen, g); if (old >= 0) close(old); }
    }
    return hw_fd;
}

static int get_patient(tidal_patient_t *p)
{
    return tidal_devctl_timed(hw(), DCMD_TIDAL_GET_PATIENT, p, sizeof *p, 20000000ull);
}

/* ---------------- load generator ---------------- */
static _Atomic int storm_on;
static pthread_t storm_th[8];
static int storm_n;

static void *storm_spin(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "storm-cpu");
    struct sched_param sp = { .sched_priority = PRIO_STORM };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    volatile uint64_t x = 0;
    while (atomic_load(&storm_on)) {
        for (int i = 0; i < 100000; i++) x += (uint64_t)i * 2654435761u;
    }
    atomic_fetch_sub(&storm_threads, 1);
    return NULL;
}

static void *storm_ipc(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "storm-devctl");
    struct sched_param sp = { .sched_priority = PRIO_STORM };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    tidal_patient_t p;
    while (atomic_load(&storm_on)) {
        if (tidal_devctl_timed(hw_fd, DCMD_TIDAL_GET_PATIENT, &p, sizeof p, 20000000ull) != EOK)   /* flood the driver */
            usleep(1000);
    }
    atomic_fetch_sub(&storm_threads, 1);
    return NULL;
}

static void storm_set(int on)
{
    if (on && !atomic_load(&storm_on)) {
        atomic_store(&storm_on, 1);
        int ncpu = _syspage_ptr->num_cpu;
        storm_n = 0;
        for (int i = 0; i < ncpu + 1 && storm_n < 7; i++) {
            atomic_fetch_add(&storm_threads, 1);
            pthread_create(&storm_th[storm_n++], NULL, storm_spin, NULL);
        }
        atomic_fetch_add(&storm_threads, 1);
        pthread_create(&storm_th[storm_n++], NULL, storm_ipc, NULL);
    } else if (!on && atomic_load(&storm_on)) {
        atomic_store(&storm_on, 0);
        for (int i = 0; i < storm_n; i++) pthread_join(storm_th[i], NULL);
        storm_n = 0;
    }
}

/* ---------------- helpers ---------------- */
static int qget(const char *q, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    const char *p = q;
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            p += kl + 1;
            size_t i = 0;
            while (*p && *p != '&' && *p != ' ' && i + 1 < n) out[i++] = *p++;
            out[i] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static int qfloat(const char *q, const char *key, float *v)
{
    char b[32];
    if (!qget(q, key, b, sizeof b)) return 0;
    char *end;
    float f = strtof(b, &end);
    if (end == b) return 0;
    *v = f;
    return 1;
}

/* Sockets are non-blocking; a client that cannot take a small reply within
 * 300 ms is dropped so one stuck browser can never stall the server loop. */
static void send_all(int fd, const char *buf, size_t len)
{
    uint64_t deadline = tidal_now_ns() + 300000000ull;
    while (len) {
        ssize_t w = send(fd, buf, len, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) {
            if (tidal_now_ns() > deadline) return;
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            poll(&p, 1, 20);
            continue;
        }
        if (w <= 0) return;
        buf += w; len -= (size_t)w;
    }
}

static void reply(int fd, const char *status, const char *ctype, const char *body, size_t len)
{
    char h[256];
    int n = snprintf(h, sizeof h,
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", status, ctype, len);
    send_all(fd, h, (size_t)n);
    send_all(fd, body, len);
}

static int status_json(char *b, size_t n)
{
    tidal_settings_t s = shm->settings;
    tidal_patient_t p = { 0 };
    get_patient(&p);
    uint64_t now = tidal_now_ns();
    char why[48];                  /* copy, keep only plain printable characters for JSON */
    for (size_t k = 0; k < sizeof why; k++) {
        char c = shm->takeover_why[k];
        why[k] = (c == 0 || k == sizeof why - 1) ? 0 : (c < 32 || c > 126 || c == '"' || c == '\\') ? ' ' : c;
        if (!why[k]) break;
    }
    char dwhy[40];
    for (size_t k = 0; k < sizeof dwhy; k++) {
        char c = shm->driver_why[k];
        dwhy[k] = (c == 0 || k == sizeof dwhy - 1) ? 0 : (c < 32 || c > 126 || c == '"' || c == '\\') ? ' ' : c;
        if (!dwhy[k]) break;
    }
    int o = snprintf(b, n,
        "{\"now_ms\":%llu,\"settings\":{\"pinsp\":%.1f,\"peep\":%.1f,\"rate\":%.1f,\"ti\":%.2f,\"trig\":%.1f,"
        "\"rise\":%.0f,\"ppeak\":%.0f,\"vtlow\":%.0f,\"apnea\":%.0f},"
        "\"patient\":{\"r\":%.1f,\"c\":%.1f,\"effort\":%.1f,\"ebpm\":%.0f,\"fault\":%u},"
        "\"breath\":{\"vt\":%.0f,\"vti\":%.0f,\"ppeak\":%.1f,\"peep\":%.1f,\"rr\":%.1f,\"count\":%u,\"trig\":%u,\"phase\":%u},"
        "\"alarms\":%u,\"latched\":%u,\"owner\":%u,\"driving\":%u,\"guard\":{\"armed\":%u,\"state\":%u,"
        "\"takeovers\":%u,\"restarts\":%u,\"gap_us\":%u,\"handovers\":%u,\"why\":\"%s\",\"since_takeover_ms\":%lld,\"since_handback_ms\":%lld},"
        "\"pids\":{\"ventd\":%d,\"guard\":%d,\"lungsim\":%d,\"plant\":%d},"
        "\"driver\":{\"gen\":%u,\"restarts\":%u,\"down_ms\":%u,\"detect_us\":%u,\"why\":\"%s\",\"since_lost_ms\":%lld},"
        "\"hw\":{\"gap_max_us\":%u,\"last_gap_us\":%u,\"wd_trips\":%u,\"vm_pauses\":%u,\"vm_pause_max_us\":%u},"
        "\"timing\":{\"cycles\":%llu,\"miss\":%llu,\"skipped\":%llu,\"guard_pauses\":%u,\"guard_pause_max_us\":%u,\"guard_tick_max_us\":%u,\"period_us\":%.3f,\"lat_max_us\":%.1f,\"exec_max_us\":%.1f,"
        "\"ctl_prio\":%u,\"storm\":%u,\"hist\":[",
        (unsigned long long)(now / 1000000ull),
        s.pinsp_cmh2o, s.peep_cmh2o, s.rate_bpm, s.ti_s, s.trigger_lpm, s.rise_ms,
        s.alarm_ppeak, s.alarm_vt_low_ml, s.apnea_s,
        p.r_cmh2o_lps, p.c_ml_cmh2o, p.effort_cmh2o, p.effort_bpm, p.fault,
        shm->vt_ml, shm->vti_ml, shm->ppeak, shm->peep_meas, shm->rr_meas,
        atomic_load(&shm->breath_count), atomic_load(&shm->breath_triggered), atomic_load(&shm->breath_phase),
        atomic_load(&shm->alarms), atomic_load(&shm->alarms_latched), atomic_load(&shm->owner), atomic_load(&shm->driving),
        atomic_load(&shm->guard_armed), atomic_load(&shm->guard_state),
        atomic_load(&shm->takeovers), atomic_load(&shm->restarts), atomic_load(&shm->last_gap_us), atomic_load(&shm->handovers), why,
        atomic_load(&shm->last_takeover_ns) ? (long long)((now - atomic_load(&shm->last_takeover_ns)) / 1000000) : -1LL,
        atomic_load(&shm->last_handback_ns) ? (long long)((now - atomic_load(&shm->last_handback_ns)) / 1000000) : -1LL,
        atomic_load(&shm->ventd_pid), atomic_load(&shm->guard_pid), atomic_load(&shm->lungsim_pid), atomic_load(&shm->plant_pid),
        atomic_load(&shm->driver_gen), atomic_load(&shm->driver_restarts), atomic_load(&shm->driver_down_ms), atomic_load(&shm->driver_detect_us), dwhy,
        atomic_load(&shm->driver_lost_ns) ? (long long)((now - atomic_load(&shm->driver_lost_ns)) / 1000000) : -1LL,
        atomic_load(&shm->hw_gap_max_us), atomic_load(&shm->hw_last_gap_us), atomic_load(&shm->hw_wd_trips),
        atomic_load(&shm->vm_pauses), atomic_load(&shm->vm_pause_max_us),
        (unsigned long long)atomic_load(&shm->cycles), (unsigned long long)atomic_load(&shm->deadline_miss),
        (unsigned long long)atomic_load(&shm->skipped), atomic_load(&shm->guard_pauses), atomic_load(&shm->guard_pause_max_us), atomic_load(&shm->guard_tick_max_us), atomic_load(&shm->period_ps) / 1e6,
        atomic_load(&shm->lat_max_ns) / 1000.0, atomic_load(&shm->exec_max_ns) / 1000.0,
        atomic_load(&shm->ctl_prio), atomic_load(&storm_threads));
    for (int i = 0; i < LAT_BUCKETS && o < (int)n - 32; i++)
        o += snprintf(b + o, n - o, "%s%llu", i ? "," : "", (unsigned long long)atomic_load(&shm->lat_hist[i]));
    o += snprintf(b + o, n - o, "]}}");
    return o;
}

static int vent_send(tidal_msg_t *m, tidal_reply_t *r)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (vent_coid < 0) vent_coid = name_open(TIDAL_VENT_NAME, 0);
        if (vent_coid < 0) return ENOENT;
        if (MsgSend(vent_coid, m, sizeof *m, r, sizeof *r) >= 0) return r->status;
        name_close(vent_coid);          /* ventd was restarted: reconnect once */
        vent_coid = -1;
    }
    return EIO;
}

/* fault-lab request to tidal-guard (the only process allowed to carry it out) */
static int lab(int what)
{
    tidal_msg_t m = { .type = MSG_LAB, .subtype = (uint16_t)what };
    tidal_reply_t r = { 0 };
    for (int attempt = 0; attempt < 2; attempt++) {
        if (guard_coid < 0) guard_coid = name_open(TIDAL_GUARD_LAB_NAME, 0);
        if (guard_coid < 0) return ENOENT;
        if (MsgSend(guard_coid, &m, sizeof m, &r, sizeof r) >= 0) return r.status;
        if (what == LAB_CRASH_GUARD) return EOK;
        name_close(guard_coid);         /* guard was restarted: reconnect once */
        guard_coid = -1;
    }
    return EIO;
}

static int lab_patient(const tidal_patient_t *p)
{
    tidal_msg_t m = { .type = MSG_LAB, .subtype = LAB_SET_PATIENT, .patient = *p };
    tidal_reply_t r = { 0 };
    for (int attempt = 0; attempt < 2; attempt++) {
        if (guard_coid < 0) guard_coid = name_open(TIDAL_GUARD_LAB_NAME, 0);
        if (guard_coid < 0) return ENOENT;
        if (MsgSend(guard_coid, &m, sizeof m, &r, sizeof r) >= 0) return r.status;
        name_close(guard_coid);
        guard_coid = -1;
    }
    return EIO;
}

static void handle_settings(int fd, const char *q)
{
    tidal_msg_t m = { .type = MSG_SET_SETTINGS };
    m.settings = shm->settings;
    qfloat(q, "pinsp", &m.settings.pinsp_cmh2o);
    qfloat(q, "peep", &m.settings.peep_cmh2o);
    qfloat(q, "rate", &m.settings.rate_bpm);
    qfloat(q, "ti", &m.settings.ti_s);
    qfloat(q, "trig", &m.settings.trigger_lpm);
    qfloat(q, "rise", &m.settings.rise_ms);
    qfloat(q, "ppeak", &m.settings.alarm_ppeak);
    qfloat(q, "vtlow", &m.settings.alarm_vt_low_ml);
    qfloat(q, "apnea", &m.settings.apnea_s);
    tidal_reply_t r = { 0 };
    int st = vent_send(&m, &r);
    char b[160];
    int n = snprintf(b, sizeof b, "{\"ok\":%s,\"error\":\"%s\"}", st == EOK ? "true" : "false",
                     st == EOK ? "" : (st == EINVAL ? "rejected by ventd: out of safe range" : strerror(st)));
    reply(fd, st == EOK ? "200 OK" : "400 Bad Request", "application/json", b, (size_t)n);
}

static void handle_patient(int fd, const char *q)
{
    tidal_patient_t p;
    if (get_patient(&p) != EOK) { const char *e = "{\"ok\":false,\"error\":\"driver not answering\"}"; reply(fd, "503 Service Unavailable", "application/json", e, strlen(e)); return; }
    qfloat(q, "r", &p.r_cmh2o_lps);
    qfloat(q, "c", &p.c_ml_cmh2o);
    qfloat(q, "effort", &p.effort_cmh2o);
    qfloat(q, "ebpm", &p.effort_bpm);
    char f[24];
    if (qget(q, "fault", f, sizeof f)) {
        p.fault = !strcmp(f, "disconnect") ? FAULT_DISCONNECT : !strcmp(f, "occlusion") ? FAULT_OCCLUSION
                : !strcmp(f, "stuck") ? FAULT_SENSOR_STUCK : FAULT_NONE;
    }
    int st = lab_patient(&p);          /* the guard applies it, if the fault lab is enabled */
    const char *b = st == EOK ? "{\"ok\":true}" : "{\"ok\":false}";
    reply(fd, "200 OK", "application/json", b, strlen(b));
}

static void handle_action(int fd, const char *q)
{
    char a[24] = "";
    qget(q, "do", a, sizeof a);
    int ok = 1;
    static const struct { const char *name; int what; } labs[] = {
        { "kill", LAB_KILL }, { "hang", LAB_HANG }, { "resume", LAB_RESUME },
        { "rt_on", LAB_RT_ON }, { "rt_off", LAB_RT_OFF }, { "guard_on", LAB_GUARD_ON },
        { "guard_off", LAB_GUARD_OFF }, { "reset_stats", LAB_RESET_STATS }, { "crash_guard", LAB_CRASH_GUARD },
        { "crash_driver", LAB_CRASH_DRIVER }, { "hang_driver", LAB_HANG_DRIVER } };
    int what = 0;
    for (size_t i = 0; i < sizeof labs / sizeof labs[0]; i++) if (!strcmp(a, labs[i].name)) what = labs[i].what;
    if (what) {
        int st = lab(what);
        char b[96];
        int n = snprintf(b, sizeof b, "{\"ok\":%s,\"error\":\"%s\"}", st == EOK ? "true" : "false",
                         st == EOK ? "" : st == EPERM ? "fault lab disabled in tidal-guard" : strerror(st));
        reply(fd, st == EOK ? "200 OK" : "403 Forbidden", "application/json", b, (size_t)n);
        return;
    }
    if (!strcmp(a, "storm_on")) storm_set(1);
    else if (!strcmp(a, "storm_off")) storm_set(0);
    else if (!strcmp(a, "rogue") || !strcmp(a, "rogue_hb")) {
        char b[400];
        tidal_rogue_probe(shm, hw(), a[5] ? 500 : 0, b, sizeof b);
        reply(fd, "200 OK", "application/json", b, strlen(b));
        return;
    } else if (!strcmp(a, "ack")) {
        tidal_msg_t m = { .type = MSG_ACK_ALARMS };
        tidal_reply_t r;
        ok = vent_send(&m, &r) == EOK;
    } else ok = 0;
    const char *b = ok ? "{\"ok\":true}" : "{\"ok\":false}";
    reply(fd, ok ? "200 OK" : "400 Bad Request", "application/json", b, strlen(b));
}

static void close_client(client_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->stream = 0;
    c->reqlen = 0;
}

static void handle_request(client_t *c)
{
    char method[8] = "", path[256] = "";
    sscanf(c->req, "%7s %255s", method, path);
    char *q = strchr(path, '?');
    const char *query = "";
    if (q) { *q = 0; query = q + 1; }

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        reply(c->fd, "200 OK", "text/html; charset=utf-8", _binary_index_html_start,
              (size_t)(_binary_index_html_end - _binary_index_html_start));
    } else if (!strcmp(path, "/stream")) {
        const char *h = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                        "Cache-Control: no-store\r\nConnection: keep-alive\r\n\r\n";
        send_all(c->fd, h, strlen(h));
        int sb = 256 * 1024;
        setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
        uint64_t head = atomic_load(&shm->ring_head);
        c->next = head > 2000 ? head - 2000 : 0;
        c->stream = 1;
        c->pushes = 0;
        return;
    } else if (!strcmp(path, "/api/state")) {
        static char b[8192];
        int n = status_json(b, sizeof b);
        reply(c->fd, "200 OK", "application/json", b, (size_t)n);
    } else if (!strcmp(path, "/api/settings")) {
        handle_settings(c->fd, query);
    } else if (!strcmp(path, "/api/patient")) {
        handle_patient(c->fd, query);
    } else if (!strcmp(path, "/api/action")) {
        handle_action(c->fd, query);
    } else {
        reply(c->fd, "404 Not Found", "text/plain", "not found\n", 10);
    }
    close_client(c);
}

static void push_stream(client_t *c)
{
    static char b[65536];
    uint64_t head = atomic_load_explicit(&shm->ring_head, memory_order_acquire);
    if (head - c->next > TIDAL_RING - 64) c->next = head - (TIDAL_RING - 64);
    int o = snprintf(b, sizeof b, "data: {\"w\":[");
    int first = 1;
    for (uint64_t i = c->next; i < head && o < (int)sizeof b - 256; i++) {
        if (i % DECIM) continue;
        tidal_frame_t f = shm->ring[i & (TIDAL_RING - 1)];
        o += snprintf(b + o, sizeof b - o, "%s[%llu,%.2f,%.2f,%.0f,%.2f,%u,%u,%u]",
                      first ? "" : ",", (unsigned long long)(f.t_ns / 1000000ull),
                      f.paw, f.flow, f.vol_ml, f.target, f.phase, f.owner, f.lat_ns / 1000);
        first = 0;
    }
    c->next = head;
    o += snprintf(b + o, sizeof b - o, "]");
    if (c->pushes++ % 8 == 0) {
        o += snprintf(b + o, sizeof b - o, ",\"s\":");
        o += status_json(b + o, sizeof b - o);
    }
    o += snprintf(b + o, sizeof b - o, "}\n\n");
    ssize_t w = send(c->fd, b, (size_t)o, MSG_NOSIGNAL);
    if (w != o) close_client(c);    /* slow or gone: drop, browser reconnects */
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "p:b:")) != -1) {
        if (opt == 'p') port = atoi(optarg);
        if (opt == 'b') bind_addr = optarg;
    }
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < 100 && !shm; i++) { shm = tidal_shm_map_ro(); if (!shm) usleep(50000); }
    for (int i = 0; i < 100 && shm && hw_fd < 0; i++) {   /* read only: sensors and status */
        atomic_store(&hw_gen, atomic_load(&shm->driver_gen));
        hw_fd = open(TIDAL_HW_PATH, O_RDONLY | O_CLOEXEC);
        if (hw_fd < 0) usleep(50000);
    }
    if (!shm || hw_fd < 0) { fprintf(stderr, "tidal-web: lungsim not running\n"); return 1; }
    tidal_set_fifo(PRIO_WEB);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, bind_addr, &a.sin_addr) != 1 ||
        bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 16) < 0) {
        perror("tidal-web: bind");
        return 1;
    }
    /* Everything privileged is done: keep only the right to use real-time
     * priorities (for the storm demo, at most PRIO_WEB), then drop root. */
    if (getuid() == 0) {
        if (procmgr_ability(0, PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW | PROCMGR_AOP_SUBRANGE | PROCMGR_AOP_LOCK |
                               PROCMGR_AID_PRIORITY, (uint64_t)1, (uint64_t)PRIO_WEB,
                            PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN_SETUID,
                            PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
                            PROCMGR_AID_EOL) != EOK ||
            setgid(TIDAL_WEB_UID) < 0 || setuid(TIDAL_WEB_UID) < 0) {
            perror("tidal-web: dropping root");
            return 1;
        }
    }
    fcntl(ls, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < MAX_CLIENTS; i++) cl[i].fd = -1;
    printf("tidal-web: http://%s:%d/ (uid %d)\n", bind_addr, port, (int)getuid());
    fflush(stdout);

    uint64_t next_push = tidal_now_ns() + PUSH_NS;
    for (;;) {
        struct pollfd pf[MAX_CLIENTS + 1];
        int map[MAX_CLIENTS + 1], n = 0;
        pf[n].fd = ls; pf[n].events = POLLIN; map[n++] = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (cl[i].fd >= 0) { pf[n].fd = cl[i].fd; pf[n].events = POLLIN; map[n++] = i; }
        }
        uint64_t now = tidal_now_ns();
        int to = now >= next_push ? 0 : (int)((next_push - now) / 1000000ull) + 1;
        poll(pf, (nfds_t)n, to);
        for (int k = 0; k < n; k++) {
            if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            if (map[k] < 0) {
                int fd;
                while ((fd = accept(ls, NULL, NULL)) >= 0) {
                    int slot = -1;
                    for (int i = 0; i < MAX_CLIENTS; i++) if (cl[i].fd < 0) { slot = i; break; }
                    if (slot < 0) { close(fd); continue; }
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    fcntl(fd, F_SETFL, O_NONBLOCK);
                    cl[slot].fd = fd; cl[slot].reqlen = 0; cl[slot].stream = 0;
                }
                continue;
            }
            client_t *c = &cl[map[k]];
            ssize_t r = recv(c->fd, c->req + c->reqlen, sizeof c->req - 1 - c->reqlen, 0);
            if (r <= 0) { close_client(c); continue; }
            if (c->stream) continue;               /* ignore anything after SSE start */
            c->reqlen += (int)r;
            c->req[c->reqlen] = 0;
            if (strstr(c->req, "\r\n\r\n") || c->reqlen >= (int)sizeof c->req - 1) handle_request(c);
        }
        now = tidal_now_ns();
        if (now >= next_push) {
            next_push = now + PUSH_NS;
            for (int i = 0; i < MAX_CLIENTS; i++) if (cl[i].fd >= 0 && cl[i].stream) push_stream(&cl[i]);
        }
    }
}
