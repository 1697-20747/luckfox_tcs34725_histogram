/* tcs_logger: TCS34725 light logger for the Luckfox Pico Ultra.
 *
 * One process, two threads:
 *   main thread  : owns the sensor (all I2C traffic), takes a sample at the
 *                  end of every integration, updates the log-binned lux
 *                  histograms and appends to the open recording (CSV).
 *   http thread  : web page and JSON API on :8081,
 *                  one short-lived thread per request.
 *
 * Recordings are labelled (e.g. "A" and "B" for two lens filters) and go to
 * <logdir>/<YYYYmmdd-HHMMSS>_<label>.csv, with <...>_hist.csv written when
 * the recording stops. tools/pull_logs.sh copies them to the Mac and
 * analysis/compare_ab.py compares two of them.
 *
 * Build: tools/build.sh (board, static, uclibc) or `make` (host, --sim only).
 */
#define _GNU_SOURCE
#include "hist.h"
#include "tcs34725.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#define VERSION "1"
#ifndef EREMOTEIO          /* Linux only; lets the --sim build compile on macOS */
#define EREMOTEIO EIO
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#define MAX_LABELS 8
#define LABEL_MAX 32
#define NOTE_MAX 120

/* ---- options ----------------------------------------------------------- */
static const char *opt_i2c = "/dev/i2c-2";
static int opt_addr = TCS_ADDR;
static int opt_port = 8081;
static const char *opt_www = "/root/tcs_logger/www";
static const char *opt_logdir = "/userdata/tcs_logs";
static int opt_sim = 0;

/* ---- shared state (S.mu guards everything below it) -------------------- */
typedef struct {
    char label[LABEL_MAX + 1];
    hist_t h;
    double cn_sum, rn_sum, gn_sum, bn_sum;   /* for on-page mean channel values */
    long used;                               /* LRU stamp */
} label_hist;

static struct {
    pthread_mutex_t mu;
    tcs_dev dev;
    int sensor_ok;
    char err[160];

    double atime_req;   /* requested settings; applied by the main thread */
    int gain_req;
    int autogain;
    int reconfig;

    tcs_sample last;
    double last_t;      /* unix time of the last sample */
    long seq;

    hist_t live;        /* since start / last reset */
    label_hist labels[MAX_LABELS];
    long label_clock;

    FILE *rec;          /* open recording, or NULL */
    char rec_path[512];
    char rec_name[256];
    char rec_label[LABEL_MAX + 1];
    char rec_note[NOTE_MAX + 1];
    double rec_t0;      /* monotonic seconds at start */
    double rec_duration;/* seconds, 0 = until stopped */
    long rec_n;
    long rec_sat;
    double rec_last_sync;
    char last_name[256];/* last finished recording */
} S = {.mu = PTHREAD_MUTEX_INITIALIZER, .atime_req = 100.8, .gain_req = 4};

static volatile sig_atomic_t quit;

static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static double real_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Keep labels and notes safe for file names, CSV and JSON. */
static void sanitize(char *dst, const char *src, size_t max, int for_filename)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j < max; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.')
            dst[j++] = (char)ch;
        else if (!for_filename && (ch == ' ' || ch == '/' || ch == ':' || ch == '+' || ch == '%'))
            dst[j++] = (char)ch;
        else if (for_filename && ch == ' ')
            dst[j++] = '_';
    }
    dst[j] = 0;
    if (for_filename && dst[0] == '.') dst[0] = '_';
}

/* ---- label histograms --------------------------------------------------- */

static label_hist *label_slot(const char *label, int reset)
{
    label_hist *free_slot = NULL, *oldest = &S.labels[0];
    for (int i = 0; i < MAX_LABELS; i++) {
        label_hist *l = &S.labels[i];
        if (l->label[0] && strcmp(l->label, label) == 0) {
            if (reset) {
                hist_reset(&l->h);
                l->cn_sum = l->rn_sum = l->gn_sum = l->bn_sum = 0;
            }
            l->used = ++S.label_clock;
            return l;
        }
        if (!l->label[0] && !free_slot) free_slot = l;
        if (l->used < oldest->used) oldest = l;
    }
    label_hist *l = free_slot ? free_slot : oldest;
    memset(l, 0, sizeof *l);
    snprintf(l->label, sizeof l->label, "%s", label);
    l->used = ++S.label_clock;
    return l;
}

static label_hist *label_find(const char *label)
{
    for (int i = 0; i < MAX_LABELS; i++)
        if (S.labels[i].label[0] && strcmp(S.labels[i].label, label) == 0) return &S.labels[i];
    return NULL;
}

/* ---- recording (call with S.mu held) ------------------------------------ */

static void rec_stop_locked(void)
{
    if (!S.rec) return;
    fflush(S.rec);
    fsync(fileno(S.rec));
    fclose(S.rec);
    S.rec = NULL;

    /* the histogram of this recording, next to it */
    label_hist *l = label_find(S.rec_label);
    char hp[600];
    size_t n = strlen(S.rec_path);
    snprintf(hp, sizeof hp, "%.*s_hist.csv", (int)(n > 4 ? n - 4 : n), S.rec_path);
    FILE *f = fopen(hp, "w");
    if (f && l) {
        fprintf(f, "# tcs_logger %s histogram of lux, %d bins per decade\n", VERSION, HIST_PER_DECADE);
        fprintf(f, "# recording=%s\n# label=%s\n# samples=%ld\n", S.rec_name, S.rec_label, l->h.n);
        fprintf(f, "lo_lux,hi_lux,count\n");
        fprintf(f, "0,%g,%ld\n", hist_edge(0), l->h.under);
        for (int i = 0; i < HIST_BINS; i++)
            fprintf(f, "%g,%g,%ld\n", hist_edge(i), hist_edge(i + 1), l->h.bin[i]);
        fprintf(f, "%g,inf,%ld\n", hist_edge(HIST_BINS), l->h.over);
    }
    if (f) { fflush(f); fsync(fileno(f)); fclose(f); }
    snprintf(S.last_name, sizeof S.last_name, "%s", S.rec_name);
    fprintf(stderr, "tcs_logger: stopped %s (%ld samples, %ld saturated)\n", S.rec_name, S.rec_n, S.rec_sat);
    if (S.dev.sim) tcs_sim_set_filter(1, 1, 1);
}

static void mkdir_p(const char *dir)
{
    char p[512];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}

static int rec_start_locked(const char *label_in, const char *note_in, double duration, char *err, size_t errlen)
{
    char label[LABEL_MAX + 1], note[NOTE_MAX + 1];
    sanitize(label, label_in, LABEL_MAX, 1);
    sanitize(note, note_in, NOTE_MAX, 0);
    if (!label[0]) snprintf(label, sizeof label, "X");

    rec_stop_locked();
    mkdir_p(opt_logdir);

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char stamp[32], iso[40];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    gmtime_r(&now, &tm);
    strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%SZ", &tm);

    snprintf(S.rec_name, sizeof S.rec_name, "%s_%s.csv", stamp, label);
    snprintf(S.rec_path, sizeof S.rec_path, "%s/%s", opt_logdir, S.rec_name);
    S.rec = fopen(S.rec_path, "wx");   /* never overwrite an earlier file */
    if (!S.rec) {
        snprintf(err, errlen, "cannot create %s: %s", S.rec_path, strerror(errno));
        return -1;
    }
    snprintf(S.rec_label, sizeof S.rec_label, "%s", label);
    snprintf(S.rec_note, sizeof S.rec_note, "%s", note);
    S.rec_t0 = mono_now();
    S.rec_last_sync = S.rec_t0;
    S.rec_duration = duration > 0 ? duration : 0;
    S.rec_n = S.rec_sat = 0;
    label_slot(label, 1);

    fprintf(S.rec, "# tcs_logger %s\n# label=%s\n# note=%s\n# sensor_id=0x%02X%s\n# started_utc=%s\n"
                   "# duration_s=%g\n# c_n..b_n are counts/(ms*gain); lux/cct by ams DN40 (open air)\n",
            VERSION, label, note, S.dev.id, S.dev.sim ? " (simulated)" : "", iso, S.rec_duration);
    fprintf(S.rec, "t_unix,t_rel_s,seq,label,atime_ms,gain,c,r,g,b,c_n,r_n,g_n,b_n,ir,lux,cct_k,saturated\n");
    fflush(S.rec);

    /* simulation only: imitate a blue-cutting filter on any label "B" */
    if (S.dev.sim) {
        if (strcmp(label, "B") == 0) tcs_sim_set_filter(0.80, 0.65, 0.30);
        else tcs_sim_set_filter(1, 1, 1);
    }
    fprintf(stderr, "tcs_logger: recording %s\n", S.rec_path);
    return 0;
}

/* ---- sampling (main thread) --------------------------------------------- */

static void take_sample(tcs_sample *s, double t)
{
    pthread_mutex_lock(&S.mu);
    S.last = *s;
    S.last_t = t;
    S.seq++;
    hist_add(&S.live, s->lux);

    if (S.rec) {
        double trel = mono_now() - S.rec_t0;
        label_hist *l = label_slot(S.rec_label, 0);
        hist_add(&l->h, s->lux);
        l->cn_sum += s->cn; l->rn_sum += s->rn; l->gn_sum += s->gn; l->bn_sum += s->bn;
        fprintf(S.rec, "%.3f,%.3f,%ld,%s,%.1f,%d,%u,%u,%u,%u,%.5f,%.5f,%.5f,%.5f,%.1f,%.3f,%.0f,%d\n",
                t, trel, S.seq, S.rec_label, s->atime_ms, s->gain, s->c, s->r, s->g, s->b,
                s->cn, s->rn, s->gn, s->bn, s->ir, s->lux, s->cct, s->saturated);
        fflush(S.rec);
        S.rec_n++;
        S.rec_sat += s->saturated;
        if (trel - (S.rec_last_sync - S.rec_t0) > 5) {   /* bound loss on power cut */
            fsync(fileno(S.rec));
            S.rec_last_sync = mono_now();
        }
        if (S.rec_duration > 0 && trel >= S.rec_duration) rec_stop_locked();
    }

    /* auto-gain: keep the clear channel between ~15% and 85% of full scale */
    if (S.autogain && !S.reconfig) {
        static const int g[4] = {1, 4, 16, 60};
        int gi = tcs_gain_index(s->gain);
        unsigned sat = tcs_saturation(s->atime_ms);
        if (s->c > 0.85 * sat && gi > 0) {
            S.gain_req = g[gi - 1]; S.reconfig = 1;
        } else if (gi < 3 && (double)s->c * g[gi + 1] / g[gi] < 0.6 * sat) {
            S.gain_req = g[gi + 1]; S.reconfig = 1;
        }
    }
    pthread_mutex_unlock(&S.mu);
}

static int sensor_bringup(void)
{
    tcs_dev d;
    int rc = opt_sim ? tcs_open_sim(&d) : tcs_open(&d, opt_i2c, opt_addr);
    pthread_mutex_lock(&S.mu);
    double at = S.atime_req;
    int g = S.gain_req;
    S.reconfig = 0;
    pthread_mutex_unlock(&S.mu);
    if (rc == 0 && tcs_configure(&d, at, g) == 0) {
        pthread_mutex_lock(&S.mu);
        S.dev = d;
        S.sensor_ok = 1;
        S.err[0] = 0;
        pthread_mutex_unlock(&S.mu);
        fprintf(stderr, "tcs_logger: sensor id 0x%02X on %s%s, %.1f ms, %dx\n", d.id,
                opt_sim ? "simulation" : opt_i2c, "", tcs_atime_ms(&d), d.gain);
        return 0;
    }
    int e = errno;
    int bad_id = d.id;
    if (rc == 0) tcs_close(&d);
    pthread_mutex_lock(&S.mu);
    char hint[48] = "";
    if (e == ENODEV) snprintf(hint, sizeof hint, " (chip ID 0x%02X, expected 0x44/0x4D)", bad_id);
    else if (e == EREMOTEIO || e == ENXIO || e == EIO) snprintf(hint, sizeof hint, " (no ACK: check wiring)");
    else if (e == ENOENT) snprintf(hint, sizeof hint, " (I2C2 not enabled yet: reboot)");
    snprintf(S.err, sizeof S.err, "%s @0x%02X: %s%s", opt_i2c, opt_addr, strerror(e), hint);
    S.sensor_ok = 0;
    pthread_mutex_unlock(&S.mu);
    return -1;
}

static void sensor_fault(const char *what)
{
    int e = errno;
    pthread_mutex_lock(&S.mu);
    snprintf(S.err, sizeof S.err, "%s: %s", what, strerror(e));
    S.sensor_ok = 0;
    tcs_close(&S.dev);
    pthread_mutex_unlock(&S.mu);
    fprintf(stderr, "tcs_logger: %s: %s\n", what, strerror(e));
}

static void sample_loop(void)
{
    int skip = 1;          /* first integration after a (re)configure is mixed */
    double last_err_log = 0;
    while (!quit) {
        if (!S.sensor_ok) {
            if (sensor_bringup() < 0) {
                if (mono_now() - last_err_log > 30) {
                    fprintf(stderr, "tcs_logger: sensor: %s (retrying)\n", S.err);
                    last_err_log = mono_now();
                }
                sleep(1);
                continue;
            }
            skip = 1;
        }

        pthread_mutex_lock(&S.mu);
        int recfg = S.reconfig;
        double at = S.atime_req;
        int g = S.gain_req;
        S.reconfig = 0;
        pthread_mutex_unlock(&S.mu);
        if (recfg) {
            if (tcs_configure(&S.dev, at, g) < 0) { sensor_fault("configure"); continue; }
            skip = 1;
        }

        double atime = tcs_atime_ms(&S.dev);
        /* sleep through most of the integration, then poll AINT */
        if (atime > 8) usleep((useconds_t)((atime - 6) * 1000));
        double deadline = mono_now() + (2 * atime + 200) / 1000.0;
        int ready;
        while ((ready = tcs_data_ready(&S.dev)) == 0 && mono_now() < deadline && !quit)
            usleep(2000);
        if (quit) break;
        if (ready < 0) { sensor_fault("status read"); continue; }
        if (ready == 0) { errno = ETIMEDOUT; sensor_fault("no new sample"); continue; }

        tcs_sample s = {0};
        if (tcs_read_raw(&S.dev, &s.c, &s.r, &s.g, &s.b) < 0) { sensor_fault("data read"); continue; }
        double t = real_now();
        if (skip) { skip--; continue; }
        s.atime_ms = atime;
        s.gain = S.dev.gain;
        tcs_compute(&s);
        take_sample(&s, t);
    }
}

/* ---- HTTP --------------------------------------------------------------- */

typedef struct { char *p; size_t n, cap; } sbuf;

static void sb_printf(sbuf *b, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int k = vsnprintf(b->p ? b->p + b->n : NULL, b->p ? b->cap - b->n : 0, fmt, ap);
        va_end(ap);
        if (k < 0) return;
        if (b->p && b->n + (size_t)k < b->cap) { b->n += (size_t)k; return; }
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->n + (size_t)k + 1) cap *= 2;
        char *np = realloc(b->p, cap);
        if (!np) return;
        b->p = np;
        b->cap = cap;
    }
}

static int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static void respond(int fd, int code, const char *ctype, const char *body, size_t len, const char *extra)
{
    const char *msg = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" : "Error";
    char h[512];
    int k = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                                  "Cache-Control: no-store\r\nConnection: close\r\n%s\r\n",
                     code, msg, ctype, len, extra ? extra : "");
    write_all(fd, h, (size_t)k);
    write_all(fd, body, len);
}

static void respond_json(int fd, sbuf *b)
{
    respond(fd, 200, "application/json", b->p ? b->p : "{}", b->p ? b->n : 2, NULL);
}

static void respond_err(int fd, int code, const char *msg)
{
    char b[300];
    int k = snprintf(b, sizeof b, "{\"ok\":0,\"error\":\"%s\"}", msg);
    respond(fd, code, "application/json", b, (size_t)k, NULL);
}

static int hexval(int c)
{
    return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1;
}

/* Value of query parameter `key` (URL-decoded) into out; 1 if present. */
static int qparam(const char *q, const char *key, char *out, size_t outlen)
{
    size_t kl = strlen(key);
    while (q && *q) {
        if (strncmp(q, key, kl) == 0 && q[kl] == '=') {
            const char *v = q + kl + 1;
            size_t j = 0;
            while (*v && *v != '&' && j + 1 < outlen) {
                if (*v == '%' && hexval(v[1]) >= 0 && hexval(v[2]) >= 0) {
                    out[j++] = (char)(hexval(v[1]) * 16 + hexval(v[2]));
                    v += 3;
                } else {
                    out[j++] = *v == '+' ? ' ' : *v;
                    v++;
                }
            }
            out[j] = 0;
            return 1;
        }
        q = strchr(q, '&');
        if (q) q++;
    }
    return 0;
}

static void json_counts(sbuf *b, const hist_t *h)
{
    sb_printf(b, "{\"n\":%ld,\"under\":%ld,\"over\":%ld,\"counts\":[", h->n, h->under, h->over);
    for (int i = 0; i < HIST_BINS; i++) sb_printf(b, "%s%ld", i ? "," : "", h->bin[i]);
    sb_printf(b, "]}");
}

static void api_live(int fd)
{
    sbuf b = {0};
    pthread_mutex_lock(&S.mu);
    const tcs_sample *s = &S.last;
    sb_printf(&b, "{\"ok\":%d,\"sim\":%d,\"sensor_id\":\"0x%02X\",\"error\":\"%s\",\"seq\":%ld,\"t\":%.3f,"
                  "\"atime_ms\":%.1f,\"gain\":%d,\"atime_req\":%.1f,\"gain_req\":%d,\"autogain\":%d,"
                  "\"c\":%u,\"r\":%u,\"g\":%u,\"b\":%u,\"c_n\":%.5f,\"r_n\":%.5f,\"g_n\":%.5f,\"b_n\":%.5f,"
                  "\"ir\":%.1f,\"lux\":%.3f,\"cct\":%.0f,\"saturated\":%d,\"sat_level\":%u,",
              S.sensor_ok, opt_sim, S.dev.id, S.err, S.seq, S.last_t, s->atime_ms, s->gain, S.atime_req,
              S.gain_req, S.autogain, s->c, s->r, s->g, s->b, s->cn, s->rn, s->gn, s->bn, s->ir, s->lux,
              s->cct, s->saturated, s->atime_ms > 0 ? tcs_saturation(s->atime_ms) : 0);
    if (S.rec)
        sb_printf(&b, "\"rec\":{\"active\":1,\"label\":\"%s\",\"note\":\"%s\",\"name\":\"%s\",\"n\":%ld,"
                      "\"saturated\":%ld,\"elapsed\":%.1f,\"duration\":%g},",
                  S.rec_label, S.rec_note, S.rec_name, S.rec_n, S.rec_sat, mono_now() - S.rec_t0, S.rec_duration);
    else
        sb_printf(&b, "\"rec\":{\"active\":0,\"last\":\"%s\"},", S.last_name);
    sb_printf(&b, "\"board_time\":%.3f}", real_now());
    pthread_mutex_unlock(&S.mu);
    respond_json(fd, &b);
    free(b.p);
}

static void api_hist(int fd)
{
    sbuf b = {0};
    pthread_mutex_lock(&S.mu);
    sb_printf(&b, "{\"log_min\":%d,\"per_decade\":%d,\"bins\":%d,\"live\":", HIST_LOG_MIN, HIST_PER_DECADE, HIST_BINS);
    json_counts(&b, &S.live);
    sb_printf(&b, ",\"labels\":[");
    int first = 1;
    for (int i = 0; i < MAX_LABELS; i++) {
        label_hist *l = &S.labels[i];
        if (!l->label[0]) continue;
        double n = l->h.n ? (double)l->h.n : 1;
        sb_printf(&b, "%s{\"label\":\"%s\",\"recording\":%d,\"used\":%ld,\"mean\":{\"c\":%.5f,\"r\":%.5f,\"g\":%.5f,\"b\":%.5f},\"hist\":",
                  first ? "" : ",", l->label, S.rec && strcmp(S.rec_label, l->label) == 0, l->used,
                  l->cn_sum / n, l->rn_sum / n, l->gn_sum / n, l->bn_sum / n);
        json_counts(&b, &l->h);
        sb_printf(&b, "}");
        first = 0;
    }
    sb_printf(&b, "]}");
    pthread_mutex_unlock(&S.mu);
    respond_json(fd, &b);
    free(b.p);
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)b, *(char *const *)a);   /* newest first */
}

static void api_files(int fd)
{
    sbuf b = {0};
    char *names[1024];
    int n = 0;
    DIR *d = opendir(opt_logdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 1024) {
            size_t l = strlen(e->d_name);
            if (l > 4 && strcmp(e->d_name + l - 4, ".csv") == 0) names[n++] = strdup(e->d_name);
        }
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof *names, name_cmp);
    sb_printf(&b, "{\"dir\":\"%s\",\"files\":[", opt_logdir);
    for (int i = 0; i < n; i++) {
        char p[600];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", opt_logdir, names[i]);
        long sz = stat(p, &st) == 0 ? (long)st.st_size : -1;
        sb_printf(&b, "%s{\"name\":\"%s\",\"size\":%ld}", i ? "," : "", names[i], sz);
        free(names[i]);
    }
    sb_printf(&b, "]}");
    respond_json(fd, &b);
    free(b.p);
}

static void api_start(int fd, const char *q)
{
    char label[64] = "A", note[200] = "", dur[32] = "0", err[700];
    qparam(q, "label", label, sizeof label);
    qparam(q, "note", note, sizeof note);
    qparam(q, "seconds", dur, sizeof dur);
    pthread_mutex_lock(&S.mu);
    int rc = rec_start_locked(label, note, atof(dur), err, sizeof err);
    pthread_mutex_unlock(&S.mu);
    if (rc < 0) { respond_err(fd, 500, err); return; }
    api_live(fd);
}

static void api_settings(int fd, const char *q)
{
    char v[32];
    pthread_mutex_lock(&S.mu);
    if (qparam(q, "gain", v, sizeof v)) {
        int g = atoi(v);
        if (tcs_gain_index(g) < 0) { pthread_mutex_unlock(&S.mu); respond_err(fd, 400, "gain must be 1, 4, 16 or 60"); return; }
        S.gain_req = g;
        S.reconfig = 1;
    }
    if (qparam(q, "atime_ms", v, sizeof v)) {
        double a = atof(v);
        if (a < 2.4 || a > 614.4) { pthread_mutex_unlock(&S.mu); respond_err(fd, 400, "atime_ms must be 2.4..614.4"); return; }
        S.atime_req = a;
        S.reconfig = 1;
    }
    if (qparam(q, "autogain", v, sizeof v)) S.autogain = atoi(v) != 0;
    pthread_mutex_unlock(&S.mu);
    api_live(fd);
}

/* The board has no RTC battery: the page sends the browser clock. Only
 * applied when the board is off by > 2 s and nothing is being recorded. */
static void api_time(int fd, const char *q)
{
    char v[32];
    if (qparam(q, "epoch_ms", v, sizeof v) || qparam(q, "ms", v, sizeof v)) {
        double t = atof(v) / 1000.0;
        pthread_mutex_lock(&S.mu);
        int recording = S.rec != NULL;
        pthread_mutex_unlock(&S.mu);
        if (t > 1.6e9 && fabs(t - real_now()) > 2 && !recording) {
            struct timeval tv = {(time_t)t, (suseconds_t)((t - floor(t)) * 1e6)};
            if (settimeofday(&tv, NULL) == 0) fprintf(stderr, "tcs_logger: clock set from browser\n");
        }
    }
    api_live(fd);
}

static void send_file(int fd, const char *path, const char *ctype, const char *dispo_name)
{
    int f = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (f < 0 || fstat(f, &st) < 0) {
        if (f >= 0) close(f);
        respond_err(fd, 404, "not found");
        return;
    }
    char h[700];
    int k = snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                                  "Cache-Control: no-store\r\nConnection: close\r\n",
                     ctype, (long long)st.st_size);
    if (dispo_name)
        k += snprintf(h + k, sizeof h - (size_t)k, "Content-Disposition: attachment; filename=\"%s\"\r\n", dispo_name);
    k += snprintf(h + k, sizeof h - (size_t)k, "\r\n");
    write_all(fd, h, (size_t)k);
    char buf[16384];
    ssize_t r;
    while ((r = read(f, buf, sizeof buf)) > 0)
        if (write_all(fd, buf, (size_t)r) < 0) break;
    close(f);
}

static int safe_name(const char *n)
{
    if (!n[0] || n[0] == '.') return 0;
    for (const char *p = n; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '_' || *p == '.')) return 0;
    return 1;
}

static void *http_conn(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    char req[4096];
    size_t n = 0;
    while (n < sizeof req - 1) {
        ssize_t k = read(fd, req + n, sizeof req - 1 - n);
        if (k <= 0) break;
        n += (size_t)k;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[n] = 0;

    char method[8] = "", target[2048] = "";
    if (sscanf(req, "%7s %2047s", method, target) != 2 || strcmp(method, "GET") != 0) {
        respond_err(fd, 400, "GET only");
        close(fd);
        return NULL;
    }
    char *q = strchr(target, '?');
    if (q) *q++ = 0;
    const char *path = target;

    if (!strcmp(path, "/api/live")) api_live(fd);
    else if (!strcmp(path, "/api/hist")) api_hist(fd);
    else if (!strcmp(path, "/api/files")) api_files(fd);
    else if (!strcmp(path, "/api/start")) api_start(fd, q);
    else if (!strcmp(path, "/api/stop")) {
        pthread_mutex_lock(&S.mu);
        rec_stop_locked();
        pthread_mutex_unlock(&S.mu);
        api_live(fd);
    } else if (!strcmp(path, "/api/settings")) api_settings(fd, q);
    else if (!strcmp(path, "/api/hist/reset")) {
        pthread_mutex_lock(&S.mu);
        hist_reset(&S.live);
        pthread_mutex_unlock(&S.mu);
        api_hist(fd);
    } else if (!strcmp(path, "/api/time")) api_time(fd, q);
    else if (!strncmp(path, "/files/", 7) && safe_name(path + 7)) {
        char p[600];
        snprintf(p, sizeof p, "%s/%s", opt_logdir, path + 7);
        send_file(fd, p, "text/csv", path + 7);
    } else {
        const char *name = !strcmp(path, "/") ? "index.html" : path + 1;
        if (!safe_name(name)) {
            respond_err(fd, 404, "not found");
        } else {
            const char *ext = strrchr(name, '.');
            const char *ct = !ext ? "application/octet-stream"
                           : !strcmp(ext, ".html") ? "text/html; charset=utf-8"
                           : !strcmp(ext, ".js")   ? "text/javascript"
                           : !strcmp(ext, ".css")  ? "text/css"
                           : !strcmp(ext, ".svg")  ? "image/svg+xml"
                           : !strcmp(ext, ".png")  ? "image/png" : "application/octet-stream";
            char p[600];
            snprintf(p, sizeof p, "%s/%s", opt_www, name);
            send_file(fd, p, ct, NULL);
        }
    }
    close(fd);
    return NULL;
}

static void *http_thread(void *arg)
{
    (void)arg;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)opt_port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 16) < 0) {
        fprintf(stderr, "tcs_logger: cannot listen on :%d: %s\n", opt_port, strerror(errno));
        quit = 1;
        return NULL;
    }
    fprintf(stderr, "tcs_logger: http on :%d, www %s, logs %s\n", opt_port, opt_www, opt_logdir);
    while (!quit) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 128 * 1024);   /* 256 MB board: keep threads small */
        if (pthread_create(&t, &at, http_conn, (void *)(intptr_t)c) != 0) close(c);
        pthread_attr_destroy(&at);
    }
    return NULL;
}

/* ---- main --------------------------------------------------------------- */

static void on_signal(int sig)
{
    (void)sig;
    quit = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --i2c DEV       I2C bus (default /dev/i2c-2: header pins 32 SCL / 33 SDA)\n"
            "  --addr N        sensor address (default 0x29)\n"
            "  --port N        HTTP port (default 8081)\n"
            "  --www DIR       web page directory (default /root/tcs_logger/www)\n"
            "  --logdir DIR    recordings (default /userdata/tcs_logs)\n"
            "  --atime MS      integration time, 2.4..614.4 ms (default 100.8)\n"
            "  --gain N        1, 4, 16 or 60 (default 4)\n"
            "  --autogain      step the gain to stay in range\n"
            "  --sim           simulated sensor (no hardware; runs on a Mac)\n", p);
}

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        {"i2c", 1, 0, 'i'}, {"addr", 1, 0, 'a'}, {"port", 1, 0, 'p'}, {"www", 1, 0, 'w'},
        {"logdir", 1, 0, 'l'}, {"atime", 1, 0, 't'}, {"gain", 1, 0, 'g'}, {"autogain", 0, 0, 'A'},
        {"sim", 0, 0, 's'}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
        switch (c) {
        case 'i': opt_i2c = optarg; break;
        case 'a': opt_addr = (int)strtol(optarg, NULL, 0); break;
        case 'p': opt_port = atoi(optarg); break;
        case 'w': opt_www = optarg; break;
        case 'l': opt_logdir = optarg; break;
        case 't': S.atime_req = atof(optarg); break;
        case 'g': S.gain_req = atoi(optarg); break;
        case 'A': S.autogain = 1; break;
        case 's': opt_sim = 1; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 2;
        }
    }
    if (tcs_gain_index(S.gain_req) < 0 || S.atime_req < 2.4 || S.atime_req > 614.4) {
        usage(argv[0]);
        return 2;
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;   /* no SA_RESTART: let sleeps return */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    S.dev.fd = -1;
    hist_reset(&S.live);
    mkdir_p(opt_logdir);

    pthread_t ht;
    pthread_create(&ht, NULL, http_thread, NULL);
    sample_loop();

    pthread_mutex_lock(&S.mu);
    rec_stop_locked();
    tcs_close(&S.dev);
    pthread_mutex_unlock(&S.mu);
    fprintf(stderr, "tcs_logger: exit\n");
    return 0;
}
