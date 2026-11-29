/* tcs_logger: TCS34725 / AS7343 / AS7341 light logger for the Luckfox Pico Ultra.
 *
 * Sensor: whichever is fitted (auto-detect: AS7343 at 0x39, then TCS34725
 * at 0x29), or the one named by --sensor. The AS7343 adds 12 spectral bands,
 * the AS7341 (same address, told apart by its ID) 9.
 *
 * One process, two threads:
 *   main thread  : owns the sensor (all I2C traffic), takes a sample at the
 *                  end of every integration, updates the log-binned lux
 *                  histograms and appends to the open recording (CSV).
 *   http threads : web page and JSON API on :8081 (and :80 on the board,
 *                  from S99tcs_logger), one short-lived thread per request.
 *
 * Data is organised as sessions of datasets. A session is a folder
 *   <logdir>/session-NNN_<YYYYmmdd-HHMMSS>/
 * and every press of Record on the page starts a new dataset in it, labelled
 * with free text ("glasses lens, not blue filter"):
 *   NN_<label-slug>.csv        one row per sample
 *   NN_<label-slug>_hist.csv   log lux histogram, written when it stops
 *   datasets.tsv               index: number, file, label, samples, means
 * New session starts the next folder; nothing is ever deleted or overwritten.
 * At start-up the newest session is resumed (its datasets reloaded from
 * datasets.tsv and the _hist.csv files), so a reboot loses nothing.
 * tools/pull_logs.sh copies everything to the Mac; analysis/compare_ab.py
 * compares the datasets of a session.
 *
 * Build: tools/build.sh (board, static, uclibc) or `make` (host, --sim only).
 */
#define _GNU_SOURCE
#include "hist.h"
#include "tcs34725.h"
#include "as7343.h"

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

#define VERSION "2"
#ifndef EREMOTEIO          /* Linux only; lets the --sim build compile on macOS */
#define EREMOTEIO EIO
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#define MAX_DATASETS 99    /* per session; New session for more */
#define LABEL_MAX 80       /* bytes of free text */
#define SLUG_MAX 40
#define SNAP_SAMPLES 10    /* readings per Record press (a snapshot) */

/* ---- options ----------------------------------------------------------- */
static const char *opt_i2c = "/dev/i2c-2";
static int opt_addr = -1;           /* -1: the chip's default (0x29 / 0x39) */
enum { SEN_AUTO, SEN_TCS, SEN_AS };
static int opt_sensor = SEN_AUTO;
static int opt_as_model = 7343;     /* --sim --sensor as7341|as7343 */
#define MAX_PORTS 4
static int opt_ports[MAX_PORTS] = {8081};
static int n_ports = 0;              /* --port given n times; 0: just 8081 */
static const char *opt_www = "/root/tcs_logger/www";
static const char *opt_logdir = "/userdata/tcs_logs";
static int opt_sim = 0;
static int opt_led_gpio = -1;        /* Linux GPIO number wired to the breakout's LED pin; -1: none */
static int opt_led_on = 0;           /* state at start (--led on|off) */

/* ---- shared state (S.mu guards everything below it) -------------------- */
typedef struct {
    int idx;                         /* 1-based number within the session */
    char label[LABEL_MAX + 1];       /* free text, control characters removed */
    char file[96];                   /* NN_<slug>.csv */
    char started[24];                /* UTC, ISO 8601 */
    hist_t h;
    double cn_sum, rn_sum, gn_sum, bn_sum, lux_sum;
    int nb;                          /* bands: 12 AS7343, 9 AS7341, 0 TCS34725 */
    int band_nm[AS_NB];
    double band_sum[AS_NB];
    long sat;
    int gain, gain_mixed;            /* gain of its readings (mixed: changed mid-snapshot) */
    double atime_ms;
    char mode[24];                   /* light level chosen on the page: auto, low, custom... */
} dataset;

static struct {
    pthread_mutex_t mu;
    tcs_dev dev;
    as_dev adev;
    int kind;           /* SEN_TCS or SEN_AS once found (SEN_AUTO: not yet) */
    int led_pending;    /* AS7343 LED: -1 nothing to do, else 0/1 to apply (main thread) */
    int sensor_ok;
    char err[160];

    double atime_req;   /* requested settings; applied by the main thread */
    int gain_req;
    int autogain;
    int reconfig;
    char light_mode[24];   /* the page's light level (auto, bright, indoor, low, very-low, custom) */

    tcs_sample last;
    double last_t;      /* unix time of the last sample */
    long seq;

    hist_t live;        /* since start / last reset */

    char session[64];   /* folder name, session-NNN_... */
    char session_dir[512];
    dataset ds[MAX_DATASETS];
    int nds;

    FILE *rec;          /* open recording, or NULL */
    int rec_ds;         /* index into ds[] while recording */
    double rec_t0;      /* monotonic seconds at start */
    double rec_duration;/* seconds, 0 = no time limit */
    long rec_samples;   /* stop after this many readings, 0 = no count limit */
    double rec_last_sync;

    int led;            /* -1: not controlled (no --led-gpio), else 0/1 */
} S = {.mu = PTHREAD_MUTEX_INITIALIZER, .atime_req = 100.8, .gain_req = 4, .rec_ds = -1, .led = -1, .led_pending = -1};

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

/* ---- sensor layer: TCS34725 or AS7343 ------------------------------------ */
static const char *sensor_name(int k) { return k == SEN_AS ? as_model_name(&S.adev) : k == SEN_TCS ? "tcs34725" : "none"; }
static const char *band_col(int nm) { return nm >= 800 ? "nir" : "f"; }   /* CSV column prefix */
static const int tcs_gains[] = {1, 4, 16, 60}, as_gains[] = {1, 4, 16, 64, 256, 512};
static int gain_ok(int k, int g) { return k == SEN_AS ? as_gain_valid(g) : tcs_gain_index(g) >= 0; }
static int gain_fit(int k, int g)   /* nearest gain the chip has */
{
    const int *gs = k == SEN_AS ? as_gains : tcs_gains;
    int n = k == SEN_AS ? 6 : 4, best = gs[0];
    for (int i = 0; i < n; i++)
        if (fabs(log((double)gs[i] / g)) < fabs(log((double)best / g))) best = gs[i];
    return best;
}
static double sen_atime(void) { return S.kind == SEN_AS ? as_atime_ms(&S.adev) : tcs_atime_ms(&S.dev); }
static unsigned sen_full_scale(void)
{
    return S.kind == SEN_AS ? as_full_scale(&S.adev) : tcs_saturation(tcs_atime_ms(&S.dev));
}
static int sen_id(void) { return S.kind == SEN_AS ? S.adev.id : S.dev.id; }
static int sen_sim(void) { return S.kind == SEN_AS ? S.adev.sim : S.dev.sim; }
static void sen_close(void) { if (S.kind == SEN_AS) as_close(&S.adev); else tcs_close(&S.dev); }
static void sim_set_filter(double tr, double tg, double tb)
{
    tcs_sim_set_filter(tr, tg, tb);
    as_sim_set_filter(tr, tg, tb);
}

/* AS7343 / AS7341 reading -> sample. c/r/g/b carry the clear channel and
 * the bands nearest the TCS34725's (AS7343: FXL 600, F4 515, F3 475 nm;
 * AS7341: F7 630, F4 515, F3 480 nm) so the page, the histogram and
 * analysis/ work unchanged; lux is a photopic-weighted sum of the bands,
 * uncalibrated (relative). */
#define AS_LUX_K 100.0
static double photopic(double nm)   /* CIE V(lambda), Gaussian approximation */
{
    double um = nm / 1000 - 0.559;
    return nm >= 780 ? 0 : 1.019 * exp(-285.4 * um * um);
}
/* ---- calibration (AS7341 / AS7343) --------------------------------------
 * Three optional steps, each from the average of the next CAL_N readings,
 * kept in <logdir>/calibration.txt so they survive restarts and redeploys:
 *   dark  sensor covered: per-band offset (counts per ms*gain), subtracted
 *   lamp  a halogen / incandescent lamp of known colour temperature (a near
 *         blackbody): per-band factors that make the measured shape match
 *         Planck's law, scaled so the band nearest 555 nm keeps its value
 *   lux   a lux meter reading beside the sensor: scales the photopic sum to lux
 * Raw counts in the CSVs stay raw; the *_n band columns and lux are calibrated. */
#define CAL_N 10
static struct {
    pthread_mutex_t mu;
    int model, nb, nm[12];
    int have_dark, have_lamp, have_lux;
    double dark[12], corr[12], lamp_cct, lux_k, lux_ref;
    char dark_at[24], lamp_at[24], lux_at[24];
    double sum[12]; int n, want;          /* capture of the next CAL_N uncalibrated readings */
} CAL = {.mu = PTHREAD_MUTEX_INITIALIZER};

static double planck(double nm, double T)   /* relative spectral radiance */
{
    double l = nm * 1e-9;
    return 1.0 / (pow(l, 5) * (exp(1.4388e-2 / (l * T)) - 1.0));
}

static void cal_path(char *p, size_t n) { snprintf(p, n, "%s/calibration.txt", opt_logdir); }

static void cal_save_locked(void)
{
    char p[600], tmp[620];
    cal_path(p, sizeof p);
    snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "tcs_logger: cannot write %s\n", tmp); return; }
    fprintf(f, "# tcs_logger calibration (see README: Calibration)\nmodel=%d\nnb=%d\n", CAL.model, CAL.nb);
    if (CAL.have_dark) { fprintf(f, "dark_at=%s\ndark=", CAL.dark_at); for (int i = 0; i < CAL.nb; i++) fprintf(f, "%s%.6g", i ? "," : "", CAL.dark[i]); fprintf(f, "\n"); }
    if (CAL.have_lamp) { fprintf(f, "lamp_at=%s\nlamp_cct=%.0f\ncorr=", CAL.lamp_at, CAL.lamp_cct); for (int i = 0; i < CAL.nb; i++) fprintf(f, "%s%.6g", i ? "," : "", CAL.corr[i]); fprintf(f, "\n"); }
    if (CAL.have_lux) fprintf(f, "lux_at=%s\nlux_ref=%.6g\nlux_k=%.6g\n", CAL.lux_at, CAL.lux_ref, CAL.lux_k);
    fflush(f); fsync(fileno(f)); fclose(f);
    rename(tmp, p);
}

static void cal_list(const char *v, double *out, int nb)
{
    for (int i = 0; i < nb && v && *v; i++) { out[i] = atof(v); v = strchr(v, ','); if (v) v++; }
}

static void cal_load(void)
{
    char p[600], line[512];
    cal_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    pthread_mutex_lock(&CAL.mu);
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (line[0] == '#' || !v) continue;
        *v++ = 0;
        if (!strcmp(line, "model")) CAL.model = atoi(v);
        else if (!strcmp(line, "nb")) CAL.nb = atoi(v) > 12 ? 12 : atoi(v);
        else if (!strcmp(line, "dark")) { cal_list(v, CAL.dark, CAL.nb); CAL.have_dark = 1; }
        else if (!strcmp(line, "dark_at")) snprintf(CAL.dark_at, sizeof CAL.dark_at, "%s", v);
        else if (!strcmp(line, "corr")) { cal_list(v, CAL.corr, CAL.nb); CAL.have_lamp = 1; }
        else if (!strcmp(line, "lamp_cct")) CAL.lamp_cct = atof(v);
        else if (!strcmp(line, "lamp_at")) snprintf(CAL.lamp_at, sizeof CAL.lamp_at, "%s", v);
        else if (!strcmp(line, "lux_k")) { CAL.lux_k = atof(v); CAL.have_lux = CAL.lux_k > 0; }
        else if (!strcmp(line, "lux_ref")) CAL.lux_ref = atof(v);
        else if (!strcmp(line, "lux_at")) snprintf(CAL.lux_at, sizeof CAL.lux_at, "%s", v);
    }
    fclose(f);
    fprintf(stderr, "tcs_logger: calibration for AS%d loaded:%s%s%s\n", CAL.model,
            CAL.have_dark ? " dark" : "", CAL.have_lamp ? " lamp" : "", CAL.have_lux ? " lux" : "");
    pthread_mutex_unlock(&CAL.mu);
}

static void as_fill(tcs_sample *s, const as_dev *d, const as_raw *r, double atime, int gain, unsigned fs)
{
    double k = atime * gain, lux = 0;
    int sat = r->asat || r->vis >= fs;
    s->nb = d->nb;
    pthread_mutex_lock(&CAL.mu);
    if (CAL.want && CAL.n < CAL_N) {            /* a calibration step is collecting readings */
        if (CAL.n == 0) { CAL.model = d->model; CAL.nb = d->nb; for (int i = 0; i < d->nb; i++) CAL.nm[i] = d->nm[i]; }
        for (int i = 0; i < d->nb; i++) CAL.sum[i] += r->band[i] / k;
        CAL.n++;
    }
    const int on = CAL.model == d->model && CAL.nb == d->nb;
    for (int i = 0; i < d->nb; i++) {
        s->band[i] = r->band[i];
        double v = r->band[i] / k;
        if (on && CAL.have_dark) { v -= CAL.dark[i]; if (v < 0) v = 0; }
        if (on && CAL.have_lamp) v *= CAL.corr[i];
        s->bandn[i] = v;
        lux += photopic(d->nm[i]) * s->bandn[i];
        if (r->band[i] >= fs) sat = 1;
    }
    if (on && CAL.have_lux) lux = lux * CAL.lux_k / AS_LUX_K;
    pthread_mutex_unlock(&CAL.mu);
    s->atime_ms = atime;
    s->gain = gain;
    s->c = r->vis; s->r = r->band[d->r]; s->g = r->band[d->g]; s->b = r->band[d->b];
    s->cn = s->c / k; s->rn = s->bandn[d->r]; s->gn = s->bandn[d->g]; s->bn = s->bandn[d->b];
    s->ir = r->band[d->ir];
    s->lux = AS_LUX_K * lux;
    s->cct = 0;
    s->saturated = sat;
}


static void mkdir_p(const char *dir)
{
    char p[512];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}

/* ---- text helpers ------------------------------------------------------- */

/* Free-text label: printable characters (UTF-8 kept), tabs/newlines and other
 * control characters dropped, trimmed, at most `max` bytes without cutting a
 * UTF-8 character in half. */
static void clean_label(char *dst, const char *src, size_t max)
{
    size_t j = 0;
    while (*src == ' ') src++;
    for (; *src && j < max; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch >= 0x20 && ch != 0x7f) dst[j++] = (char)ch;
    }
    while (j > 0 && ((unsigned char)dst[j - 1] & 0xC0) == 0x80 && *src) j--;   /* partial UTF-8 tail */
    if (j > 0 && ((unsigned char)dst[j - 1] & 0xC0) == 0xC0 && *src) j--;
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = 0;
}

/* File-name form of a label: "Glasses lens, not blue!" -> "glasses-lens-not-blue" */
static void slugify(char *dst, const char *src, size_t max)
{
    size_t j = 0;
    int dash = 0;
    for (; *src && j < max; src++) {
        unsigned char ch = (unsigned char)*src;
        if (isalnum(ch)) {
            if (dash && j) dst[j++] = '-';
            if (j < max) dst[j++] = (char)tolower(ch);
            dash = 0;
        } else {
            dash = 1;
        }
    }
    dst[j] = 0;
    if (!j) snprintf(dst, max + 1, "data");
}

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

/* JSON string literal, quotes included */
static void sb_json(sbuf *b, const char *s)
{
    sb_printf(b, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') sb_printf(b, "\\%c", ch);
        else if (ch < 0x20) sb_printf(b, "\\u%04x", ch);
        else sb_printf(b, "%c", ch);
    }
    sb_printf(b, "\"");
}

/* CSV field: quoted (with doubled quotes) when it holds , " or a space at an end */
static void csv_field(FILE *f, const char *s)
{
    if (!strpbrk(s, ",\"") && s[0] != ' ') { fputs(s, f); return; }
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"') fputc('"', f);
        fputc(*s, f);
    }
    fputc('"', f);
}

/* ---- sessions and datasets (call with S.mu held) ------------------------ */

static int session_number(const char *name)
{
    int n;
    return sscanf(name, "session-%d_", &n) == 1 ? n : -1;
}

/* Highest-numbered session folder in logdir, or 0 if none. */
static int latest_session(char *name, size_t len)
{
    int best = 0;
    DIR *d = opendir(opt_logdir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        int n = session_number(e->d_name);
        if (n > best) { best = n; snprintf(name, len, "%s", e->d_name); }
    }
    closedir(d);
    return best;
}

static void hist_path(char *out, size_t len, const dataset *d)
{
    size_t n = strlen(d->file);
    snprintf(out, len, "%s/%.*s_hist.csv", S.session_dir, (int)(n > 4 ? n - 4 : n), d->file);
}

/* datasets.tsv: rewritten (temp file + rename) on every start and stop. */
static void index_write_locked(void)
{
    char p[600], tmp[620];
    snprintf(p, sizeof p, "%s/datasets.tsv", S.session_dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    /* band columns: those of the first dataset that has bands; a dataset from
     * another chip (swapped mid-session) gets its matching bands, 0 elsewhere */
    const dataset *ref = NULL;
    for (int i = 0; i < S.nds && !ref; i++) if (S.ds[i].nb) ref = &S.ds[i];
    int nb = ref ? ref->nb : 0;
    fprintf(f, "dataset\tfile\tlabel\tstarted_utc\tsamples\tsaturated\tc_n\tr_n\tg_n\tb_n\tlux");
    for (int j = 0; j < nb; j++) fprintf(f, "\t%s%d_n", band_col(ref->band_nm[j]), ref->band_nm[j]);
    fprintf(f, "\tgain\tatime_ms\tlight_level\n");
    for (int i = 0; i < S.nds; i++) {
        dataset *d = &S.ds[i];
        double n = d->h.n ? (double)d->h.n : 1;
        fprintf(f, "%d\t%s\t%s\t%s\t%ld\t%ld\t%.6g\t%.6g\t%.6g\t%.6g\t%.6g", d->idx, d->file, d->label,
                d->started, d->h.n, d->sat, d->cn_sum / n, d->rn_sum / n, d->gn_sum / n, d->bn_sum / n, d->lux_sum / n);
        for (int j = 0; j < nb; j++) {
            double v = 0;
            for (int q = 0; q < d->nb; q++) if (d->band_nm[q] == ref->band_nm[j]) v = d->band_sum[q] / n;
            fprintf(f, "\t%.6g", v);
        }
        if (d->gain_mixed) fprintf(f, "\tmixed\tmixed\t%s\n", d->mode[0] ? d->mode : "-");
        else fprintf(f, "\t%d\t%.1f\t%s\n", d->gain, d->atime_ms, d->mode[0] ? d->mode : "-");
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, p);
}

static void load_hist(dataset *d)
{
    char p[700], line[160];
    hist_path(p, sizeof p, d);
    FILE *f = fopen(p, "r");
    if (!f) return;
    int bin = -1;   /* first data row is the under-range row */
    while (fgets(line, sizeof line, f)) {
        double lo, hi;
        long c;
        if (line[0] == '#' || !isdigit((unsigned char)line[0])) continue;
        if (sscanf(line, "%lf,%lf,%ld", &lo, &hi, &c) != 3) continue;
        if (isinf(hi)) d->h.over = c;   /* last row: lo,inf,count */
        else if (bin < 0) d->h.under = c;
        else if (bin < HIST_BINS) d->h.bin[bin] = c;
        bin++;
    }
    fclose(f);
}

static void session_load_locked(const char *name)
{
    snprintf(S.session, sizeof S.session, "%s", name);
    snprintf(S.session_dir, sizeof S.session_dir, "%s/%s", opt_logdir, name);
    S.nds = 0;
    char p[600], line[1024];
    snprintf(p, sizeof p, "%s/datasets.tsv", S.session_dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    int hnm[AS_NB], hnb = 0;   /* band wavelengths from the header (f405_n ... nir855_n) */
    if (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        int col = 0;
        for (char *t = strtok(line, "\t"); t; t = strtok(NULL, "\t"), col++)
            if (col >= 11 && hnb < AS_NB && strlen(t) > 2 && !strcmp(t + strlen(t) - 2, "_n"))
                hnm[hnb++] = atoi(t + strcspn(t, "0123456789"));
    }
    while (S.nds < MAX_DATASETS && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *fld[14 + AS_NB] = {0};
        int k = 0;
        for (char *s = line; k < 14 + AS_NB; k++) {
            fld[k] = s;
            char *t = strchr(s, '\t');
            if (!t) { k++; break; }
            *t = 0;
            s = t + 1;
        }
        if (k < 11) continue;
        int has_bands = hnb > 0 && k >= 11 + hnb;
        dataset *d = &S.ds[S.nds];
        memset(d, 0, sizeof *d);
        d->idx = atoi(fld[0]);
        snprintf(d->file, sizeof d->file, "%s", fld[1]);
        snprintf(d->label, sizeof d->label, "%s", fld[2]);
        snprintf(d->started, sizeof d->started, "%s", fld[3]);
        d->sat = atol(fld[5]);
        load_hist(d);
        double n = (double)d->h.n;
        /* the histogram file has the sample count only via its bins */
        if (!d->h.n) {
            for (int i = 0; i < HIST_BINS; i++) d->h.n += d->h.bin[i];
            d->h.n += d->h.under + d->h.over;
            n = (double)d->h.n;
        }
        d->cn_sum = atof(fld[6]) * n; d->rn_sum = atof(fld[7]) * n;
        d->gn_sum = atof(fld[8]) * n; d->bn_sum = atof(fld[9]) * n; d->lux_sum = atof(fld[10]) * n;
        if (has_bands) {
            d->nb = hnb;
            for (int j = 0; j < hnb; j++) { d->band_nm[j] = hnm[j]; d->band_sum[j] = atof(fld[11 + j]) * n; }
        }
        if (k >= 14 + hnb) {                       /* gain, atime_ms, light_level (newer files) */
            if (!strcmp(fld[11 + hnb], "mixed")) d->gain_mixed = 1;
            else { d->gain = atoi(fld[11 + hnb]); d->atime_ms = atof(fld[12 + hnb]); }
            snprintf(d->mode, sizeof d->mode, "%s", fld[13 + hnb]);
        }
        S.nds++;
    }
    fclose(f);
    fprintf(stderr, "tcs_logger: session %s (%d datasets)\n", S.session, S.nds);
}

static void rec_stop_locked(void);

static int session_new_locked(char *err, size_t errlen)
{
    rec_stop_locked();
    mkdir_p(opt_logdir);
    char last[256] = "";
    int n = latest_session(last, sizeof last) + 1;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char stamp[32], name[64];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    snprintf(name, sizeof name, "session-%03d_%s", n, stamp);
    char dir[512];
    snprintf(dir, sizeof dir, "%s/%s", opt_logdir, name);
    if (mkdir(dir, 0755) < 0) {
        snprintf(err, errlen, "cannot create %s: %s", dir, strerror(errno));
        return -1;
    }
    session_load_locked(name);   /* empty */
    index_write_locked();
    fprintf(stderr, "tcs_logger: new session %s\n", name);
    return 0;
}

static void rec_stop_locked(void)
{
    if (!S.rec) return;
    fflush(S.rec);
    fsync(fileno(S.rec));
    fclose(S.rec);
    S.rec = NULL;

    dataset *d = &S.ds[S.rec_ds];
    char hp[700];
    hist_path(hp, sizeof hp, d);
    FILE *f = fopen(hp, "w");
    if (f) {
        fprintf(f, "# tcs_logger %s histogram of lux, %d bins per decade\n", VERSION, HIST_PER_DECADE);
        fprintf(f, "# session=%s\n# dataset=%d\n# label=%s\n# samples=%ld\n", S.session, d->idx, d->label, d->h.n);
        fprintf(f, "lo_lux,hi_lux,count\n");
        fprintf(f, "0,%g,%ld\n", hist_edge(0), d->h.under);
        for (int i = 0; i < HIST_BINS; i++)
            fprintf(f, "%g,%g,%ld\n", hist_edge(i), hist_edge(i + 1), d->h.bin[i]);
        fprintf(f, "%g,inf,%ld\n", hist_edge(HIST_BINS), d->h.over);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    index_write_locked();
    fprintf(stderr, "tcs_logger: stopped %s/%s (%ld samples, %ld saturated)\n", S.session, d->file, d->h.n, d->sat);
    S.rec_ds = -1;
    if (sen_sim()) sim_set_filter(1, 1, 1);
}

/* Simulation only: a repeatable "filter" per label, so datasets differ.
 * Labels that say there is no filter get none. */
static void sim_filter_for(const char *label)
{
    char low[LABEL_MAX + 1];
    size_t i;
    for (i = 0; label[i] && i < LABEL_MAX; i++) low[i] = (char)tolower((unsigned char)label[i]);
    low[i] = 0;
    if (!low[0] || strstr(low, "no filter") || strstr(low, "none") || strstr(low, "open") || strstr(low, "bare")) {
        sim_set_filter(1, 1, 1);
        return;
    }
    unsigned h = 2166136261u;
    for (const char *s = low; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    double base = 0.5 + 0.4 * ((h & 0xff) / 255.0);
    double tilt = 0.6 * (((h >> 8) & 0xff) / 255.0);   /* how much more blue than red it cuts */
    if (strstr(low, "blue")) tilt = 0.75;
    sim_set_filter(base, base * (1 - tilt / 2), base * (1 - tilt));
}

/* A dataset ends after `samples` readings (a snapshot; the page's Record
 * button) or `duration` seconds, whichever comes first; 0 = no limit. */
static int rec_start_locked(const char *label_in, double duration, long samples, char *err, size_t errlen)
{
    char label[LABEL_MAX + 1], slug[SLUG_MAX + 1];
    clean_label(label, label_in, LABEL_MAX);
    if (!label[0]) snprintf(label, sizeof label, "unlabelled");
    slugify(slug, label, SLUG_MAX);

    rec_stop_locked();
    if (S.nds >= MAX_DATASETS) {
        snprintf(err, errlen, "session full (%d datasets): start a new session", MAX_DATASETS);
        return -1;
    }
    mkdir_p(S.session_dir);

    dataset *d = &S.ds[S.nds];
    memset(d, 0, sizeof *d);
    d->idx = S.nds ? S.ds[S.nds - 1].idx + 1 : 1;
    snprintf(d->label, sizeof d->label, "%s", label);
    snprintf(d->file, sizeof d->file, "%02d_%s.csv", d->idx, slug);
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(d->started, sizeof d->started, "%Y-%m-%dT%H:%M:%SZ", &tm);

    char path[700];
    snprintf(path, sizeof path, "%s/%s", S.session_dir, d->file);
    S.rec = fopen(path, "wx");   /* never overwrite an earlier file */
    if (!S.rec) {
        snprintf(err, errlen, "cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    S.rec_ds = S.nds++;
    S.rec_t0 = mono_now();
    S.rec_last_sync = S.rec_t0;
    S.rec_duration = duration > 0 ? duration : 0;
    S.rec_samples = samples > 0 ? samples : 0;

    d->nb = S.kind == SEN_AS ? S.adev.nb : 0;
    for (int j = 0; j < d->nb; j++) d->band_nm[j] = S.adev.nm[j];
    snprintf(d->mode, sizeof d->mode, "%s", S.light_mode[0] ? S.light_mode : S.autogain ? "auto" : "manual");
    fprintf(S.rec, "# tcs_logger %s\n# session=%s\n# dataset=%d\n# label=%s\n# sensor=%s\n# sensor_id=0x%02X%s\n"
                   "# started_utc=%s\n# duration_s=%g\n# snapshot_samples=%ld\n# led=%s\n# c_n..b_n are counts/(ms*gain); lux/cct by ams DN40 (open air)\n",
            VERSION, S.session, d->idx, label, sensor_name(S.kind), sen_id(), sen_sim() ? " (simulated)" : "", d->started, S.rec_duration,
            S.rec_samples, S.led < 0 ? "not controlled" : S.led ? "on" : "off");
    fprintf(S.rec, "# light_level=%s gain=%dx atime_ms=%.1f auto_gain=%s (the gain and atime_ms columns give each reading's)\n",
            d->mode, S.last.gain ? S.last.gain : S.gain_req, S.last.atime_ms > 0 ? S.last.atime_ms : S.atime_req,
            S.autogain ? "on, held during the snapshot" : "off");
    if (d->nb) fprintf(S.rec, "# %s: c = clear (VIS), r/g/b = bands %d / %d / %d nm, ir = NIR %d nm counts;\n"
                              "# lux is a photopic-weighted sum of the bands; cct not computed\n",
                       S.adev.model == 7341 ? "AS7341" : "AS7343", S.adev.nm[S.adev.r], S.adev.nm[S.adev.g],
                       S.adev.nm[S.adev.b], S.adev.nm[S.adev.ir]);
    if (d->nb) {
        pthread_mutex_lock(&CAL.mu);
        int on = CAL.model == S.adev.model && CAL.nb == S.adev.nb;
        fprintf(S.rec, "# calibration: dark=%s lamp=%s", on && CAL.have_dark ? CAL.dark_at : "none",
                on && CAL.have_lamp ? CAL.lamp_at : "none");
        if (on && CAL.have_lamp) fprintf(S.rec, " (%.0f K)", CAL.lamp_cct);
        fprintf(S.rec, " lux=%s", on && CAL.have_lux ? CAL.lux_at : "none (relative units)");
        if (on && CAL.have_lux) fprintf(S.rec, " (meter %.6g lux)", CAL.lux_ref);
        fprintf(S.rec, "\n# raw band counts are uncalibrated; *_n bands, r_n/g_n/b_n and lux have the calibration applied\n");
        pthread_mutex_unlock(&CAL.mu);
    }
    fprintf(S.rec, "t_unix,t_rel_s,seq,dataset,label,atime_ms,gain,c,r,g,b,c_n,r_n,g_n,b_n,ir,lux,cct_k,saturated");
    for (int j = 0; j < d->nb; j++) fprintf(S.rec, ",%s%d", band_col(d->band_nm[j]), d->band_nm[j]);
    for (int j = 0; j < d->nb; j++) fprintf(S.rec, ",%s%d_n", band_col(d->band_nm[j]), d->band_nm[j]);
    fprintf(S.rec, "\n");
    fflush(S.rec);
    index_write_locked();   /* listed even if the board loses power mid-recording */

    if (sen_sim()) sim_filter_for(label);
    fprintf(stderr, "tcs_logger: recording %s\n", path);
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
        dataset *d = &S.ds[S.rec_ds];
        hist_add(&d->h, s->lux);
        d->cn_sum += s->cn; d->rn_sum += s->rn; d->gn_sum += s->gn; d->bn_sum += s->bn; d->lux_sum += s->lux;
        d->sat += s->saturated;
        if (!d->gain) { d->gain = s->gain; d->atime_ms = s->atime_ms; }
        else if (d->gain != s->gain || fabs(d->atime_ms - s->atime_ms) > 0.05) d->gain_mixed = 1;
        for (int j = 0; j < d->nb && j < s->nb; j++) d->band_sum[j] += s->bandn[j];
        fprintf(S.rec, "%.3f,%.3f,%ld,%d,", t, trel, S.seq, d->idx);
        csv_field(S.rec, d->label);
        fprintf(S.rec, ",%.1f,%d,%u,%u,%u,%u,%.5f,%.5f,%.5f,%.5f,%.1f,%.3f,%.0f,%d",
                s->atime_ms, s->gain, s->c, s->r, s->g, s->b,
                s->cn, s->rn, s->gn, s->bn, s->ir, s->lux, s->cct, s->saturated);
        for (int j = 0; j < d->nb; j++) fprintf(S.rec, ",%u", j < s->nb ? s->band[j] : 0);
        for (int j = 0; j < d->nb; j++) fprintf(S.rec, ",%.5f", j < s->nb ? s->bandn[j] : 0.0);
        fprintf(S.rec, "\n");
        fflush(S.rec);
        if (mono_now() - S.rec_last_sync > 5) {   /* bound loss on power cut */
            fsync(fileno(S.rec));
            S.rec_last_sync = mono_now();
        }
        if ((S.rec_duration > 0 && trel >= S.rec_duration) || (S.rec_samples > 0 && d->h.n >= S.rec_samples))
            rec_stop_locked();
    }

    /* auto-gain ("Auto" light level): keep the brightest channel (TCS34725:
     * clear) between ~15% and 85% of full scale. In dim light the gain goes up
     * first (fast), then the integration time (slower readings); in bright
     * light the integration comes back to 100 ms first, then the gain drops.
     * Held while a snapshot records, so a snapshot is one setting throughout. */
    if (S.autogain && !S.reconfig && !S.rec) {
        static const double at[] = {2.4, 24, 50.4, 100.8, 153.6, 300, 614.4};
        const int nat = 7, a_norm = 3;
        const int *g = S.kind == SEN_AS ? as_gains : tcs_gains;
        int ng = S.kind == SEN_AS ? 6 : 4, gi = 0, ai = 0;
        while (gi < ng - 1 && g[gi] != s->gain) gi++;
        for (int i = 1; i < nat; i++) if (fabs(at[i] - S.atime_req) < fabs(at[ai] - S.atime_req)) ai = i;
        unsigned sat = sen_full_scale();
        double peak = s->c;
        for (int j = 0; j < s->nb; j++) if (s->band[j] > peak) peak = s->band[j];
        if (peak > 0.85 * sat) {                                   /* too bright */
            if (ai > a_norm) { S.atime_req = at[ai - 1]; S.reconfig = 1; }
            else if (gi > 0) { S.gain_req = g[gi - 1]; S.reconfig = 1; }
            else if (ai > 0) { S.atime_req = at[ai - 1]; S.reconfig = 1; }
        } else if (gi < ng - 1 && peak * g[gi + 1] / g[gi] < 0.6 * sat) {   /* dim: more gain */
            S.gain_req = g[gi + 1]; S.reconfig = 1;
        } else if (gi == ng - 1 && ai < nat - 1) {                 /* gain at max: longer integration */
            double r = at[ai + 1] / at[ai];
            double sat_next = sat * r > 65535 ? 65535 : sat * r;
            if (peak * r < 0.6 * sat_next) { S.atime_req = at[ai + 1]; S.reconfig = 1; }
        } else if (ai < a_norm && peak * at[ai + 1] / at[ai] < 0.6 * sat) {  /* short integration: back up */
            S.atime_req = at[ai + 1]; S.reconfig = 1;
        }
    }
    pthread_mutex_unlock(&S.mu);
}

/* Opens the chip. Auto-detect tries the AS7343 (0x39) first, then the
 * TCS34725 (0x29); once one is found this process sticks to it. */
static int try_open(int kind, int *bad_id)
{
    int addr = opt_addr >= 0 && opt_sensor != SEN_AUTO ? opt_addr : kind == SEN_AS ? AS_ADDR : TCS_ADDR;
    pthread_mutex_lock(&S.mu);
    double at = S.atime_req;
    int g = gain_fit(kind, S.gain_req);
    S.gain_req = g;
    S.reconfig = 0;
    pthread_mutex_unlock(&S.mu);
    if (kind == SEN_AS) {
        as_dev d;
        int rc = opt_sim ? as_open_sim(&d, opt_as_model) : as_open(&d, opt_i2c, addr);
        if (rc == 0 && as_configure(&d, at, g) == 0) {
            pthread_mutex_lock(&S.mu);
            S.adev = d;
            S.kind = SEN_AS;
            if (S.led < 0) S.led = opt_led_on;   /* the chip's LED driver: always switchable */
            S.led_pending = S.led;              /* (re)apply after every bring-up */
            pthread_mutex_unlock(&S.mu);
            return 0;
        }
        int e = errno;
        *bad_id = d.id;
        if (rc == 0) as_close(&d);
        errno = e;
        return -1;
    }
    tcs_dev d;
    int rc = opt_sim ? tcs_open_sim(&d) : tcs_open(&d, opt_i2c, addr);
    if (rc == 0 && tcs_configure(&d, at, g) == 0) {
        pthread_mutex_lock(&S.mu);
        S.dev = d;
        S.kind = SEN_TCS;
        pthread_mutex_unlock(&S.mu);
        return 0;
    }
    int e = errno;
    *bad_id = d.id;
    if (rc == 0) tcs_close(&d);
    errno = e;
    return -1;
}

static int sensor_bringup(void)
{
    int kind = S.kind != SEN_AUTO ? S.kind : opt_sensor, bad_id = 0, rc;
    if (kind != SEN_AUTO) rc = try_open(kind, &bad_id);
    else if (opt_sim) rc = try_open(kind = SEN_TCS, &bad_id);     /* --sim alone: TCS34725 */
    else {
        rc = try_open(kind = SEN_AS, &bad_id);
        if (rc < 0) rc = try_open(kind = SEN_TCS, &bad_id);
    }
    if (rc == 0) {
        pthread_mutex_lock(&S.mu);
        S.sensor_ok = 1;
        S.err[0] = 0;
        pthread_mutex_unlock(&S.mu);
        fprintf(stderr, "tcs_logger: %s id 0x%02X on %s, %.1f ms, %dx\n", sensor_name(S.kind), sen_id(),
                opt_sim ? "simulation" : opt_i2c, sen_atime(), S.kind == SEN_AS ? S.adev.gain : S.dev.gain);
        return 0;
    }
    int e = errno;
    pthread_mutex_lock(&S.mu);
    char hint[80] = "";
    if (e == ENODEV) snprintf(hint, sizeof hint, " (chip ID 0x%02X, expected %s)", bad_id,
                              kind == SEN_AS ? "0x81 (AS7343) or 0x24 (AS7341)" : "0x44/0x4D (TCS34725)");
    else if (e == EREMOTEIO || e == ENXIO || e == EIO || e == ETIMEDOUT)
        snprintf(hint, sizeof hint, S.kind == SEN_AUTO && opt_sensor == SEN_AUTO
                 ? " (no sensor at 0x39 or 0x29: check wiring)" : " (no answer: check wiring)");
    else if (e == ENOENT) snprintf(hint, sizeof hint, " (I2C2 not enabled yet: reboot)");
    snprintf(S.err, sizeof S.err, "%s: %s%s", opt_i2c, strerror(e), hint);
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
    sen_close();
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
        int g = gain_fit(S.kind, S.gain_req);
        S.reconfig = 0;
        int led = S.led_pending;
        S.led_pending = -1;
        pthread_mutex_unlock(&S.mu);
        int as = S.kind == SEN_AS;
        if (recfg) {
            if ((as ? as_configure(&S.adev, at, g) : tcs_configure(&S.dev, at, g)) < 0) { sensor_fault("configure"); continue; }
            skip = 1;
        }
        if (as && led >= 0 && as_led(&S.adev, led) < 0) { sensor_fault("LED"); continue; }

        double atime = sen_atime();
        double cycle = as ? as_integrations(&S.adev) * atime + 10 : atime;   /* AS734x: 3 or 2 integrations per reading */
        /* sleep through most of the measurement, then poll AINT */
        if (cycle > 8) usleep((useconds_t)((cycle - 6) * 1000));
        double deadline = mono_now() + (2 * cycle + 200) / 1000.0;
        int ready;
        while ((ready = as ? as_data_ready(&S.adev) : tcs_data_ready(&S.dev)) == 0 && mono_now() < deadline && !quit)
            usleep(2000);
        if (quit) break;
        if (ready < 0) { sensor_fault("status read"); continue; }
        if (ready == 0) { errno = ETIMEDOUT; sensor_fault("no new sample"); continue; }

        tcs_sample s = {0};
        if (as) {
            as_raw r;
            if (as_read(&S.adev, &r) < 0) { sensor_fault("data read"); continue; }
            double t = real_now();
            if (skip) { skip--; continue; }
            as_fill(&s, &S.adev, &r, atime, S.adev.gain, as_full_scale(&S.adev));
            take_sample(&s, t);
            continue;
        }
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
    sbuf b = {0};
    sb_printf(&b, "{\"ok\":0,\"error\":");
    sb_json(&b, msg);
    sb_printf(&b, "}");
    respond(fd, code, "application/json", b.p, b.n, NULL);
    free(b.p);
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

/* ---- breakout LED on a GPIO (optional) ----------------------------------
 * The breakout's LED pin is pulled up on the breakout (LED on). Wired to a
 * header GPIO instead of GND, low turns the LED off and high turns it on.
 * Uses the sysfs GPIO interface; with --sim the state is only remembered. */
static int write_str(const char *path, const char *v)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    int ok = fputs(v, f) >= 0;
    return (fclose(f) == 0 && ok) ? 0 : -1;
}

static int led_init(void)
{
    if (opt_led_gpio < 0) return 0;
    S.led = opt_led_on;
    if (opt_sim) return 0;
    char p[64], n[16];
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", opt_led_gpio);
    if (access(p, F_OK) != 0) {
        snprintf(n, sizeof n, "%d", opt_led_gpio);
        write_str("/sys/class/gpio/export", n);
    }
    snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/direction", opt_led_gpio);
    /* "high"/"low": output, set in one step without a glitch */
    if (write_str(p, opt_led_on ? "high" : "low") < 0) {
        fprintf(stderr, "tcs_logger: LED on GPIO %d: cannot set %s: %s\n", opt_led_gpio, p, strerror(errno));
        S.led = -1;
        return -1;
    }
    fprintf(stderr, "tcs_logger: LED on GPIO %d, %s\n", opt_led_gpio, opt_led_on ? "on" : "off");
    return 0;
}

static int led_set_locked(int on)   /* caller holds S.mu */
{
    if (S.led < 0) return -1;
    if (S.kind == SEN_AS) {   /* the chip's own LED driver: applied by the main thread */
        S.led = on;
        S.led_pending = on;
        return 0;
    }
    if (!opt_sim) {
        char p[64];
        snprintf(p, sizeof p, "/sys/class/gpio/gpio%d/value", opt_led_gpio);
        if (write_str(p, on ? "1" : "0") < 0) return -1;
    }
    S.led = on;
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
    sb_printf(&b, "{\"ok\":%d,\"sim\":%d,\"sensor\":\"%s\",\"sensor_id\":\"0x%02X\",\"gains\":[%s],\"error\":",
              S.sensor_ok, opt_sim, sensor_name(S.kind), sen_id(), S.kind == SEN_AS ? "1,4,16,64,256,512" : "1,4,16,60");
    sb_json(&b, S.err);
    sb_printf(&b, ",\"light_mode\":");
    sb_json(&b, S.light_mode);
    sb_printf(&b, ",\"seq\":%ld,\"t\":%.3f,"
                  "\"atime_ms\":%.1f,\"gain\":%d,\"atime_req\":%.1f,\"gain_req\":%d,\"autogain\":%d,"
                  "\"c\":%u,\"r\":%u,\"g\":%u,\"b\":%u,\"c_n\":%.5f,\"r_n\":%.5f,\"g_n\":%.5f,\"b_n\":%.5f,"
                  "\"ir\":%.1f,\"lux\":%.3f,\"cct\":%.0f,\"saturated\":%d,\"sat_level\":%u,",
              S.seq, S.last_t, s->atime_ms, s->gain, S.atime_req,
              S.gain_req, S.autogain, s->c, s->r, s->g, s->b, s->cn, s->rn, s->gn, s->bn, s->ir, s->lux,
              s->cct, s->saturated, S.sensor_ok ? sen_full_scale() : 0);
    if (s->nb) {
        sb_printf(&b, "\"bands_nm\":[");
        for (int j = 0; j < s->nb && S.kind == SEN_AS; j++) sb_printf(&b, "%s%d", j ? "," : "", S.adev.nm[j]);
        sb_printf(&b, "],\"bands\":[");
        for (int j = 0; j < s->nb; j++) sb_printf(&b, "%s%u", j ? "," : "", s->band[j]);
        sb_printf(&b, "],\"bands_n\":[");
        for (int j = 0; j < s->nb; j++) sb_printf(&b, "%s%.5f", j ? "," : "", s->bandn[j]);
        sb_printf(&b, "],");
    }
    sb_printf(&b, "\"session\":");
    sb_json(&b, S.session);
    sb_printf(&b, ",\"datasets\":%d,\"max_datasets\":%d,", S.nds, MAX_DATASETS);
    if (S.rec) {
        dataset *d = &S.ds[S.rec_ds];
        sb_printf(&b, "\"rec\":{\"active\":1,\"dataset\":%d,\"label\":", d->idx);
        sb_json(&b, d->label);
        sb_printf(&b, ",\"file\":");
        sb_json(&b, d->file);
        sb_printf(&b, ",\"n\":%ld,\"saturated\":%ld,\"elapsed\":%.1f,\"duration\":%g,\"samples\":%ld},",
                  d->h.n, d->sat, mono_now() - S.rec_t0, S.rec_duration, S.rec_samples);
    } else {
        sb_printf(&b, "\"rec\":{\"active\":0},");
    }
    sb_printf(&b, "\"led\":%d,\"board_time\":%.3f}", S.led, real_now());
    pthread_mutex_unlock(&S.mu);
    respond_json(fd, &b);
    free(b.p);
}

/* Live histogram and every dataset of the current session. */
static void api_hist(int fd)
{
    sbuf b = {0};
    pthread_mutex_lock(&S.mu);
    sb_printf(&b, "{\"log_min\":%d,\"per_decade\":%d,\"bins\":%d,\"session\":", HIST_LOG_MIN, HIST_PER_DECADE, HIST_BINS);
    sb_json(&b, S.session);
    sb_printf(&b, ",\"live\":");
    json_counts(&b, &S.live);
    sb_printf(&b, ",\"datasets\":[");
    for (int i = 0; i < S.nds; i++) {
        dataset *d = &S.ds[i];
        double n = d->h.n ? (double)d->h.n : 1;
        sb_printf(&b, "%s{\"dataset\":%d,\"label\":", i ? "," : "", d->idx);
        sb_json(&b, d->label);
        sb_printf(&b, ",\"file\":");
        sb_json(&b, d->file);
        sb_printf(&b, ",\"gain\":%d,\"atime_ms\":%.1f,\"gain_mixed\":%d,\"light_level\":", d->gain, d->atime_ms, d->gain_mixed);
        sb_json(&b, d->mode);
        sb_printf(&b, ",\"started\":\"%s\",\"recording\":%d,\"saturated\":%ld,"
                      "\"mean\":{\"c\":%.5f,\"r\":%.5f,\"g\":%.5f,\"b\":%.5f,\"lux\":%.3f",
                  d->started, S.rec && S.rec_ds == i, d->sat,
                  d->cn_sum / n, d->rn_sum / n, d->gn_sum / n, d->bn_sum / n, d->lux_sum / n);
        if (d->nb) {
            sb_printf(&b, ",\"bands\":[");
            for (int j = 0; j < d->nb; j++) sb_printf(&b, "%s%.5f", j ? "," : "", d->band_sum[j] / n);
            sb_printf(&b, "],\"nm\":[");
            for (int j = 0; j < d->nb; j++) sb_printf(&b, "%s%d", j ? "," : "", d->band_nm[j]);
            sb_printf(&b, "]");
        }
        sb_printf(&b, "},\"hist\":");
        json_counts(&b, &d->h);
        sb_printf(&b, "}");
    }
    sb_printf(&b, "]}");
    pthread_mutex_unlock(&S.mu);
    respond_json(fd, &b);
    free(b.p);
}

static int name_desc(const void *a, const void *b)
{
    int na = session_number(*(char *const *)a), nb = session_number(*(char *const *)b);
    return nb - na;   /* newest session first */
}

/* Every session on the board with its datasets, read from datasets.tsv. */
static void api_sessions(int fd)
{
    sbuf b = {0};
    char *names[512];
    int n = 0;
    DIR *d = opendir(opt_logdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 512)
            if (session_number(e->d_name) > 0) names[n++] = strdup(e->d_name);
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof *names, name_desc);
    pthread_mutex_lock(&S.mu);
    char current[64];
    snprintf(current, sizeof current, "%s", S.session);
    pthread_mutex_unlock(&S.mu);

    sb_printf(&b, "{\"dir\":");
    sb_json(&b, opt_logdir);
    sb_printf(&b, ",\"current\":");
    sb_json(&b, current);
    sb_printf(&b, ",\"sessions\":[");
    for (int i = 0; i < n; i++) {
        sb_printf(&b, "%s{\"name\":", i ? "," : "");
        sb_json(&b, names[i]);
        sb_printf(&b, ",\"datasets\":[");
        char p[700], line[1024];
        snprintf(p, sizeof p, "%s/%s/datasets.tsv", opt_logdir, names[i]);
        FILE *f = fopen(p, "r");
        int k = 0;
        if (f) {
            fgets(line, sizeof line, f);
            while (fgets(line, sizeof line, f)) {
                line[strcspn(line, "\r\n")] = 0;
                char *idx = line, *file = strchr(idx, '\t'), *label, *rest;
                if (!file) continue;
                *file++ = 0;
                if (!(label = strchr(file, '\t'))) continue;
                *label++ = 0;
                if (!(rest = strchr(label, '\t'))) continue;
                *rest++ = 0;
                char *samples = strchr(rest, '\t');
                struct stat st;
                char fp[800];
                snprintf(fp, sizeof fp, "%s/%s/%s", opt_logdir, names[i], file);
                long sz = stat(fp, &st) == 0 ? (long)st.st_size : -1;
                sb_printf(&b, "%s{\"dataset\":%d,\"file\":", k++ ? "," : "", atoi(idx));
                sb_json(&b, file);
                sb_printf(&b, ",\"label\":");
                sb_json(&b, label);
                sb_printf(&b, ",\"samples\":%ld,\"size\":%ld}", samples ? atol(samples + 1) : 0, sz);
            }
            fclose(f);
        }
        sb_printf(&b, "]}");
        free(names[i]);
    }
    sb_printf(&b, "]}");
    respond_json(fd, &b);
    free(b.p);
}

static void api_start(int fd, const char *q)
{
    /* default: a snapshot of SNAP_SAMPLES readings; samples=0 with seconds=N
     * (or 0: until stopped) gives a timed recording instead */
    char label[256] = "", dur[32] = "0", ns[32] = "", err[800];
    qparam(q, "label", label, sizeof label);
    qparam(q, "seconds", dur, sizeof dur);
    qparam(q, "samples", ns, sizeof ns);
    long n = ns[0] ? atol(ns) : SNAP_SAMPLES;
    if (n < 0) n = 0;
    if (n > 100000) n = 100000;
    pthread_mutex_lock(&S.mu);
    int rc = rec_start_locked(label, atof(dur), n, err, sizeof err);
    pthread_mutex_unlock(&S.mu);
    if (rc < 0) { respond_err(fd, 500, err); return; }
    api_live(fd);
}

static void api_session_new(int fd)
{
    char err[700];
    pthread_mutex_lock(&S.mu);
    int rc = session_new_locked(err, sizeof err);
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
        if (!gain_ok(S.kind, g)) {
            pthread_mutex_unlock(&S.mu);
            respond_err(fd, 400, S.kind == SEN_AS ? "gain must be 1, 4, 16, 64, 256 or 512" : "gain must be 1, 4, 16 or 60");
            return;
        }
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
    if (qparam(q, "mode", v, sizeof v)) {          /* the page's light level name, for the CSVs */
        int j = 0;
        for (const char *c = v; *c && j < (int)sizeof S.light_mode - 1; c++)
            if (isalnum((unsigned char)*c) || *c == '-') S.light_mode[j++] = (char)tolower((unsigned char)*c);
        S.light_mode[j] = 0;
    }
    if (qparam(q, "led", v, sizeof v)) {
        if (S.led < 0) { pthread_mutex_unlock(&S.mu); respond_err(fd, 400, "no LED GPIO set (--led-gpio)"); return; }
        if (led_set_locked(atoi(v) != 0) < 0) { pthread_mutex_unlock(&S.mu); respond_err(fd, 500, "cannot set the LED GPIO"); return; }
    }
    pthread_mutex_unlock(&S.mu);
    api_live(fd);
}

/* The board has no RTC battery: the page sends the browser clock. Only
 * applied when the board is off by > 2 s and nothing is being recorded. */
/* ---- calibration API ----
 * /api/cal                       status (JSON)
 * /api/cal/dark                  sensor covered: average the next 10 readings as the dark offset
 * /api/cal/lamp?cct=2850         halogen lamp of that colour temperature: per-band factors
 * /api/cal/lux?lux=<meter>       lux meter reading at the sensor: lux scale
 * /api/cal/clear?what=dark|lamp|lux|all
 * The step calls wait for the readings (a few seconds) and then answer with the status. */
static void utc_now(char *out, size_t n)
{
    time_t t = time(NULL); struct tm tm; gmtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void cal_json_locked(sbuf *b)
{
    sb_printf(b, "{\"ok\":1,\"model\":%d,\"nb\":%d,\"applies\":%d,\"nm\":[", CAL.model, CAL.nb,
              S.kind == SEN_AS && CAL.model == S.adev.model && CAL.nb == S.adev.nb);
    for (int i = 0; i < CAL.nb; i++) sb_printf(b, "%s%d", i ? "," : "", CAL.nm[i] ? CAL.nm[i] : (i < S.adev.nb ? S.adev.nm[i] : 0));
    sb_printf(b, "],\"dark\":");
    if (CAL.have_dark) { sb_printf(b, "{\"at\":\"%s\",\"v\":[", CAL.dark_at); for (int i = 0; i < CAL.nb; i++) sb_printf(b, "%s%.5g", i ? "," : "", CAL.dark[i]); sb_printf(b, "]}"); }
    else sb_printf(b, "null");
    sb_printf(b, ",\"lamp\":");
    if (CAL.have_lamp) { sb_printf(b, "{\"at\":\"%s\",\"cct\":%.0f,\"corr\":[", CAL.lamp_at, CAL.lamp_cct); for (int i = 0; i < CAL.nb; i++) sb_printf(b, "%s%.4f", i ? "," : "", CAL.corr[i]); sb_printf(b, "]}"); }
    else sb_printf(b, "null");
    sb_printf(b, ",\"lux\":");
    if (CAL.have_lux) sb_printf(b, "{\"at\":\"%s\",\"ref\":%.6g,\"k\":%.6g}", CAL.lux_at, CAL.lux_ref, CAL.lux_k);
    else sb_printf(b, "null");
    sb_printf(b, "}");
}

static void api_cal(int fd, const char *path, const char *q)
{
    char v[32], err[160] = "";
    const char *step = path + 8;              /* after "/api/cal" */
    if (*step == '/') step++;
    if (*step && S.kind != SEN_AS) { respond_err(fd, 400, "calibration needs an AS7341 or AS7343"); return; }
    if (!strcmp(step, "clear")) {
        const char *w = qparam(q, "what", v, sizeof v) ? v : "all";
        pthread_mutex_lock(&CAL.mu);
        if (!strcmp(w, "dark") || !strcmp(w, "all")) CAL.have_dark = 0;
        if (!strcmp(w, "lamp") || !strcmp(w, "all")) CAL.have_lamp = 0;
        if (!strcmp(w, "lux") || !strcmp(w, "all")) CAL.have_lux = 0;
        cal_save_locked();
        pthread_mutex_unlock(&CAL.mu);
    } else if (!strcmp(step, "dark") || !strcmp(step, "lamp") || !strcmp(step, "lux")) {
        double cct = qparam(q, "cct", v, sizeof v) ? atof(v) : 2850;
        double luxref = qparam(q, "lux", v, sizeof v) ? atof(v) : 0;
        if (!strcmp(step, "lamp") && (cct < 1500 || cct > 7000)) { respond_err(fd, 400, "cct must be 1500-7000 K"); return; }
        if (!strcmp(step, "lux") && luxref <= 0) { respond_err(fd, 400, "give the lux meter reading: lux=<value>"); return; }
        pthread_mutex_lock(&CAL.mu);
        if (CAL.want) { pthread_mutex_unlock(&CAL.mu); respond_err(fd, 400, "another calibration step is running"); return; }
        if (CAL.model != S.adev.model || CAL.nb != S.adev.nb) {   /* different chip: start afresh */
            CAL.have_dark = CAL.have_lamp = CAL.have_lux = 0;
        }
        memset(CAL.sum, 0, sizeof CAL.sum); CAL.n = 0; CAL.want = 1;
        pthread_mutex_unlock(&CAL.mu);
        double t0 = mono_now(), wait = 3.0 + CAL_N * (as_integrations(&S.adev) * sen_atime() + 60) / 1000.0;
        int n = 0;
        while (mono_now() - t0 < wait) {
            usleep(100000);
            pthread_mutex_lock(&CAL.mu); n = CAL.n; pthread_mutex_unlock(&CAL.mu);
            if (n >= CAL_N) break;
        }
        pthread_mutex_lock(&CAL.mu);
        CAL.want = 0;
        if (CAL.n < CAL_N) snprintf(err, sizeof err, "only %d of %d readings arrived: is the sensor working?", CAL.n, CAL_N);
        else {
            double m[12];
            for (int i = 0; i < CAL.nb; i++) m[i] = CAL.sum[i] / CAL.n - (CAL.have_dark && strcmp(step, "dark") ? CAL.dark[i] : 0);
            if (!strcmp(step, "dark")) {
                for (int i = 0; i < CAL.nb; i++) CAL.dark[i] = m[i];
                CAL.have_dark = 1; utc_now(CAL.dark_at, sizeof CAL.dark_at);
            } else if (!strcmp(step, "lamp")) {
                double c[12]; int bad = 0, ref = 0;
                for (int i = 0; i < CAL.nb; i++) {
                    if (m[i] <= 0) bad = 1;
                    c[i] = m[i] > 0 ? planck(CAL.nm[i], cct) / m[i] : 0;
                    if (abs(CAL.nm[i] - 555) < abs(CAL.nm[ref] - 555)) ref = i;
                }
                if (bad) snprintf(err, sizeof err, "a band read zero: move the lamp closer or raise the gain");
                else {
                    for (int i = 0; i < CAL.nb; i++) CAL.corr[i] = c[i] / c[ref];   /* 555 nm band keeps its scale */
                    CAL.lamp_cct = cct; CAL.have_lamp = 1; utc_now(CAL.lamp_at, sizeof CAL.lamp_at);
                }
            } else {
                double sum = 0;
                for (int i = 0; i < CAL.nb; i++) sum += photopic(CAL.nm[i]) * (m[i] > 0 ? m[i] : 0) * (CAL.have_lamp ? CAL.corr[i] : 1);
                if (sum <= 0) snprintf(err, sizeof err, "no light seen: point the sensor at the light");
                else { CAL.lux_k = luxref / sum; CAL.lux_ref = luxref; CAL.have_lux = 1; utc_now(CAL.lux_at, sizeof CAL.lux_at); }
            }
            if (!*err) { cal_save_locked(); fprintf(stderr, "tcs_logger: calibration step %s done\n", step); }
        }
        pthread_mutex_unlock(&CAL.mu);
        if (*err) { respond_err(fd, 400, err); return; }
    } else if (*step) { respond_err(fd, 404, "unknown calibration step"); return; }
    sbuf b = {0};
    pthread_mutex_lock(&CAL.mu);
    if (!CAL.nb && S.kind == SEN_AS) { CAL.nb = S.adev.nb; CAL.model = S.adev.model; for (int i = 0; i < CAL.nb; i++) CAL.nm[i] = S.adev.nm[i]; }
    cal_json_locked(&b);
    pthread_mutex_unlock(&CAL.mu);
    respond_json(fd, &b);
    free(b.p);
}

/* /api/poweroff?confirm=1 and /api/reboot?confirm=1: close any recording, flush
 * the disks, then power the board off (it can be unplugged; plugging it back in
 * boots it) or restart it. The boot script starts the logger again either way.
 * --sim only pretends. */
static void *poweroff_thread(void *arg)
{
    const int reboot = arg != NULL;
    sleep(1);                     /* let the reply reach the browser */
    sync();
    if (opt_sim) { fprintf(stderr, "tcs_logger: (sim) would %s now\n", reboot ? "reboot" : "power off"); return NULL; }
    fprintf(stderr, "tcs_logger: %s (from web page)\n", reboot ? "rebooting" : "powering off");
    if (!reboot) {
        /* A halted board stays powered by USB, and its USB device would stay
         * attached, so the laptop would go on seeing a network adapter that
         * never answers. Stop the USB watcher (S99usb0config), then unplug the
         * USB gadget, so the laptop sees the board go away. */
        FILE *f = fopen("/tmp/.tcs_poweroff", "w");
        if (f) fclose(f);
        if (system("pkill -f S99usb0config; "
                   "echo none > /sys/kernel/config/usb_gadget/rockchip/UDC") != 0)
            fprintf(stderr, "tcs_logger: could not unplug the USB gadget\n");
        sleep(1);
    }
    /* "halt", not "poweroff": this board can't switch its own power off, and its
     * power-off resets the chip (it restarts about 15 s later). A halt stops it
     * and it stays off, USB already unplugged, until it is replugged. */
    if (system(reboot ? "reboot" : "halt") != 0 && system(reboot ? "/sbin/reboot -f" : "/sbin/halt -f") != 0)
        fprintf(stderr, "tcs_logger: %s failed\n", reboot ? "reboot" : "halt");
    return NULL;
}

static void api_poweroff(int fd, const char *q, int reboot)
{
    char v[8];
    if (!qparam(q, "confirm", v, sizeof v) || strcmp(v, "1")) { respond_err(fd, 400, "add confirm=1"); return; }
    pthread_mutex_lock(&S.mu);
    rec_stop_locked();
    pthread_mutex_unlock(&S.mu);
    sync();
    const char *ok = reboot ? "{\"ok\":1,\"reboot\":1}" : "{\"ok\":1,\"poweroff\":1}";
    respond(fd, 200, "application/json", ok, strlen(ok), NULL);
    pthread_t th;
    if (pthread_create(&th, NULL, poweroff_thread, reboot ? (void *)1 : NULL) == 0) pthread_detach(th);
}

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

static void send_header(int fd, const char *ctype, long long len, const char *dispo_name)
{
    char h[700];
    int k = snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n", ctype);
    if (len >= 0) k += snprintf(h + k, sizeof h - (size_t)k, "Content-Length: %lld\r\n", len);
    k += snprintf(h + k, sizeof h - (size_t)k, "Cache-Control: no-store\r\nConnection: close\r\n");
    if (dispo_name)
        k += snprintf(h + k, sizeof h - (size_t)k, "Content-Disposition: attachment; filename=\"%s\"\r\n", dispo_name);
    k += snprintf(h + k, sizeof h - (size_t)k, "\r\n");
    write_all(fd, h, (size_t)k);
}

static void send_file(int fd, const char *path, const char *ctype, const char *dispo_name)
{
    int f = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (f < 0 || fstat(f, &st) < 0 || !S_ISREG(st.st_mode)) {
        if (f >= 0) close(f);
        respond_err(fd, 404, "not found");
        return;
    }
    send_header(fd, ctype, (long long)st.st_size, dispo_name);
    char buf[16384];
    ssize_t r;
    while ((r = read(f, buf, sizeof buf)) > 0)
        if (write_all(fd, buf, (size_t)r) < 0) break;
    close(f);
}

/* /files/<session>/all.csv: every dataset of a session as one CSV (one
 * header; the dataset and label columns tell them apart). */
static void send_session_all(int fd, const char *session)
{
    char p[700], line[1024];
    snprintf(p, sizeof p, "%s/%s/datasets.tsv", opt_logdir, session);
    FILE *idx = fopen(p, "r");
    if (!idx) { respond_err(fd, 404, "no such session"); return; }
    char dispo[160];
    snprintf(dispo, sizeof dispo, "%.140s_all.csv", session);
    send_header(fd, "text/csv", -1, dispo);   /* Connection: close ends the body */
    int header_done = 0;
    fgets(line, sizeof line, idx);
    while (fgets(line, sizeof line, idx)) {
        char *tab1 = strchr(line, '\t'), *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if (!tab2) continue;
        *tab2 = 0;
        char fp[900];
        snprintf(fp, sizeof fp, "%s/%s/%s", opt_logdir, session, tab1 + 1);
        FILE *f = fopen(fp, "r");
        if (!f) continue;
        char row[1024];
        int seen_header = 0;
        while (fgets(row, sizeof row, f)) {
            if (row[0] == '#') continue;
            if (!seen_header) {
                seen_header = 1;
                if (header_done) continue;
                header_done = 1;
            }
            if (write_all(fd, row, strlen(row)) < 0) break;
        }
        fclose(f);
    }
    fclose(idx);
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
    else if (!strcmp(path, "/api/sessions")) api_sessions(fd);
    else if (!strcmp(path, "/api/start")) api_start(fd, q);
    else if (!strcmp(path, "/api/stop")) {
        pthread_mutex_lock(&S.mu);
        rec_stop_locked();
        pthread_mutex_unlock(&S.mu);
        api_live(fd);
    } else if (!strcmp(path, "/api/session/new")) api_session_new(fd);
    else if (!strcmp(path, "/api/settings")) api_settings(fd, q);
    else if (!strcmp(path, "/api/hist/reset")) {
        pthread_mutex_lock(&S.mu);
        hist_reset(&S.live);
        pthread_mutex_unlock(&S.mu);
        api_hist(fd);
    } else if (!strcmp(path, "/api/time")) api_time(fd, q);
    else if (!strcmp(path, "/api/poweroff")) api_poweroff(fd, q, 0);
    else if (!strncmp(path, "/api/cal", 8) && (path[8] == 0 || path[8] == '/')) api_cal(fd, path, q);
    else if (!strcmp(path, "/api/reboot")) api_poweroff(fd, q, 1);
    else if (!strncmp(path, "/files/", 7)) {
        /* /files/<session>/<file> or /files/<session>/all.csv */
        char sess[128] = "", file[128] = "";
        const char *slash = strchr(path + 7, '/');
        if (slash && (size_t)(slash - (path + 7)) < sizeof sess) {
            memcpy(sess, path + 7, (size_t)(slash - (path + 7)));
            snprintf(file, sizeof file, "%s", slash + 1);
        }
        if (session_number(sess) <= 0 || !safe_name(sess) || !safe_name(file)) {
            respond_err(fd, 404, "not found");
        } else if (!strcmp(file, "all.csv")) {
            send_session_all(fd, sess);
        } else {
            char p[700], dispo[300];
            snprintf(p, sizeof p, "%s/%s/%s", opt_logdir, sess, file);
            snprintf(dispo, sizeof dispo, "%s_%s", sess, file);
            send_file(fd, p, !strcmp(strrchr(file, '.') ? strrchr(file, '.') : "", ".tsv")
                                 ? "text/tab-separated-values" : "text/csv", dispo);
        }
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

/* One per port. The first port is required (the logger stops without it);
 * the others (port 80 on the board) only log an error. */
static void *http_thread(void *arg)
{
    int idx = (int)(intptr_t)arg, port = opt_ports[idx];
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 16) < 0) {
        fprintf(stderr, "tcs_logger: cannot listen on :%d: %s\n", port, strerror(errno));
        if (idx == 0) quit = 1;
        close(s);
        return NULL;
    }
    fprintf(stderr, "tcs_logger: http on :%d, www %s, logs %s\n", port, opt_www, opt_logdir);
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
            "  --i2c DEV       I2C bus (default /dev/i2c-2: header pins 3 SCL (GPIO1_A0) / 5 SDA (GPIO1_A1))\n"
            "  --addr N        sensor address, with --sensor (default 0x29 TCS34725, 0x39 AS7343/AS7341)\n"
            "  --port N        HTTP port (default 8081); repeat for more ports (up to 4)\n"

            "  --www DIR       web page directory (default /root/tcs_logger/www)\n"
            "  --logdir DIR    sessions (default /userdata/tcs_logs)\n"
            "  --atime MS      integration time, 2.4..614.4 ms (default 100.8)\n"
            "  --gain N        TCS34725: 1, 4, 16 or 60; AS734x: 1, 4, 16, 64 or 256 (default 4)\n"
            "  --autogain      step the gain to stay in range\n"
            "  --led-gpio N    TCS34725: the breakout's LED pin is wired to Linux GPIO N (header 1 pin 7\n"
            "                  = 40); the page then has an LED switch. Default: none (LED pin to GND).\n"
            "                  The AS734x drives its LED itself: the switch is always there\n"
            "  --led on|off    LED state at start (default off)\n"
            "  --sensor NAME   auto (default: AS7343 or AS7341 at 0x39, else TCS34725 at 0x29),\n"
            "                  tcs34725, as7343 or as7341 (the last two: whichever AS734x answers)\n"
            "  --sim           simulated sensor (no hardware; runs on a Mac): TCS34725, or AS7343 /\n"
            "                  AS7341 with --sensor as7343 / as7341\n", p);
}

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        {"i2c", 1, 0, 'i'}, {"addr", 1, 0, 'a'}, {"port", 1, 0, 'p'}, {"www", 1, 0, 'w'},
        {"logdir", 1, 0, 'l'}, {"atime", 1, 0, 't'}, {"gain", 1, 0, 'g'}, {"autogain", 0, 0, 'A'},
        {"led-gpio", 1, 0, 'L'}, {"led", 1, 0, 'E'},
        {"sim", 0, 0, 's'}, {"sensor", 1, 0, 'S'}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
        switch (c) {
        case 'i': opt_i2c = optarg; break;
        case 'a': opt_addr = (int)strtol(optarg, NULL, 0); break;
        case 'p':
            if (n_ports == MAX_PORTS) { usage(argv[0]); return 2; }
            opt_ports[n_ports++] = atoi(optarg);
            break;
        case 'w': opt_www = optarg; break;
        case 'l': opt_logdir = optarg; break;
        case 't': S.atime_req = atof(optarg); break;
        case 'g': S.gain_req = atoi(optarg); break;
        case 'A': S.autogain = 1; break;
        case 's': opt_sim = 1; break;
        case 'S':
            if (!strcmp(optarg, "auto")) opt_sensor = SEN_AUTO;
            else if (!strcmp(optarg, "tcs34725")) opt_sensor = SEN_TCS;
            else if (!strcmp(optarg, "as7343")) { opt_sensor = SEN_AS; opt_as_model = 7343; }
            else if (!strcmp(optarg, "as7341")) { opt_sensor = SEN_AS; opt_as_model = 7341; }
            else { usage(argv[0]); return 2; }
            break;
        case 'L': opt_led_gpio = atoi(optarg); break;
        case 'E':
            if (!strcmp(optarg, "on")) opt_led_on = 1;
            else if (!strcmp(optarg, "off")) opt_led_on = 0;
            else { usage(argv[0]); return 2; }
            break;
        default: usage(argv[0]); return c == 'h' ? 0 : 2;
        }
    }
    if ((!gain_ok(SEN_TCS, S.gain_req) && !gain_ok(SEN_AS, S.gain_req)) || S.atime_req < 2.4 || S.atime_req > 614.4) {
        usage(argv[0]);
        return 2;
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;   /* no SA_RESTART: let sleeps return */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    S.dev.fd = -1;
    S.adev.fd = -1;
    hist_reset(&S.live);
    mkdir_p(opt_logdir);
    cal_load();
    led_init();   /* early: the LED is on (pulled up) until this runs */

    /* resume the newest session, or start the first one */
    char last[256] = "", err[700];
    if (latest_session(last, sizeof last) > 0) session_load_locked(last);
    else if (session_new_locked(err, sizeof err) < 0) fprintf(stderr, "tcs_logger: %s\n", err);

    if (n_ports == 0) n_ports = 1;   /* default 8081 */
    for (int i = 0; i < n_ports; i++) {
        pthread_t ht;
        pthread_create(&ht, NULL, http_thread, (void *)(intptr_t)i);
        pthread_detach(ht);
    }
    sample_loop();

    pthread_mutex_lock(&S.mu);
    rec_stop_locked();
    sen_close();
    pthread_mutex_unlock(&S.mu);
    fprintf(stderr, "tcs_logger: exit\n");
    return 0;
}
