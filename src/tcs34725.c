/* TCS34725 driver over Linux i2c-dev, plus a simulated sensor for testing
 * off the board. See tcs34725.h. */
#include "tcs34725.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <linux/i2c-dev.h>
#endif

static const int gains[4] = {1, 4, 16, 60};

int tcs_gain_index(int gain)
{
    for (int i = 0; i < 4; i++)
        if (gains[i] == gain) return i;
    return -1;
}

static int wr8(tcs_dev *d, uint8_t reg, uint8_t val)
{
    uint8_t b[2] = {(uint8_t)(TCS_CMD | reg), val};
    return write(d->fd, b, 2) == 2 ? 0 : -1;
}

static int rd(tcs_dev *d, uint8_t reg, uint8_t *buf, int n)
{
    uint8_t cmd = (uint8_t)((n > 1 ? TCS_CMD_AUTOINC : TCS_CMD) | reg);
    if (write(d->fd, &cmd, 1) != 1) return -1;
    return read(d->fd, buf, n) == n ? 0 : -1;
}

static int clear_int(tcs_dev *d)
{
    uint8_t cmd = TCS_CMD_CLEAR_INT;
    return write(d->fd, &cmd, 1) == 1 ? 0 : -1;
}

int tcs_open(tcs_dev *d, const char *i2c_dev, int addr)
{
    memset(d, 0, sizeof *d);
    d->fd = -1;
#ifdef __linux__
    d->fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) return -1;
    /* Plain I2C_SLAVE, not _FORCE: 0x29 is not claimed by a kernel driver
     * (the MPU-6050 on the same bus is at 0x68). */
    if (ioctl(d->fd, I2C_SLAVE, addr) < 0) goto fail;
    uint8_t id;
    if (rd(d, TCS_REG_ID, &id, 1) < 0) goto fail;
    d->id = id;
    if (id != TCS_ID_34725 && id != TCS_ID_34727) { errno = ENODEV; goto fail; }
    return 0;
fail:;
    int e = errno;
    close(d->fd);
    d->fd = -1;
    errno = e;
    return -1;
#else
    (void)i2c_dev; (void)addr;
    errno = ENOSYS;   /* no i2c-dev off Linux: use --sim */
    return -1;
#endif
}

int tcs_open_sim(tcs_dev *d)
{
    memset(d, 0, sizeof *d);
    d->fd = -1;
    d->sim = 1;
    d->id = TCS_ID_34725;
    srand((unsigned)time(NULL));
    return 0;
}

void tcs_close(tcs_dev *d)
{
    if (d->fd >= 0) {
        wr8(d, TCS_REG_ENABLE, 0);   /* power down */
        close(d->fd);
    }
    d->fd = -1;
}

int tcs_configure(tcs_dev *d, double atime_ms, int gain)
{
    int gi = tcs_gain_index(gain);
    if (gi < 0) { errno = EINVAL; return -1; }
    int cycles = (int)lround(atime_ms / TCS_CYCLE_MS);
    if (cycles < 1) cycles = 1;
    if (cycles > 256) cycles = 256;
    d->cycles = cycles;
    d->gain = gain;
    if (d->sim) return 0;
    if (wr8(d, TCS_REG_ENABLE, TCS_ENABLE_PON) < 0) return -1;
    usleep(3000);   /* datasheet: 2.4 ms warm-up after PON before AEN */
    if (wr8(d, TCS_REG_ATIME, (uint8_t)((256 - cycles) & 0xFF)) < 0) return -1;
    if (wr8(d, TCS_REG_CONTROL, (uint8_t)gi) < 0) return -1;
    if (wr8(d, TCS_REG_CONFIG, 0) < 0) return -1;   /* WLONG off; no wait used anyway */
    /* AVALID stays set after the first cycle, so it can't mark new data.
     * Persistence 0 raises AINT at the end of EVERY integration instead; it
     * is cleared after each read. (The INT pin follows it; it isn't wired.) */
    if (wr8(d, TCS_REG_PERS, 0) < 0) return -1;
    if (clear_int(d) < 0) return -1;
    return wr8(d, TCS_REG_ENABLE, TCS_ENABLE_PON | TCS_ENABLE_AEN | TCS_ENABLE_AIEN);
}

double tcs_atime_ms(const tcs_dev *d)
{
    return d->cycles * TCS_CYCLE_MS;
}

/* ---- simulation ---------------------------------------------------------
 * A slowly drifting ~300 lux warm-white source with shot-like noise. The app
 * may set a per-channel transmission to imitate a filter. */
static double sim_tr = 1, sim_tg = 1, sim_tb = 1;
static struct timespec sim_last;

void tcs_sim_set_filter(double tr, double tg, double tb)
{
    sim_tr = tr; sim_tg = tg; sim_tb = tb;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static uint16_t clamp16(double x, unsigned max)
{
    if (x < 0) return 0;
    if (x > max) return (uint16_t)max;
    return (uint16_t)x;
}

static void sim_read(tcs_dev *d, uint16_t *c, uint16_t *r, uint16_t *g, uint16_t *b)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    double level = 1.0 + 0.15 * sin(t / 20.0) + 0.03 * gauss();   /* relative brightness */
    double k = tcs_atime_ms(d) * d->gain * level;                  /* counts per basic count */
    /* basic counts (per ms per gain) of a ~3000 K white LED at ~300 lux */
    double rb = 0.95 * sim_tr, gb = 0.80 * sim_tg, bb = 0.55 * sim_tb, irb = 0.10;
    double cb = rb + gb + bb + irb;
    unsigned max = d->cycles > 63 ? 65535 : 1024u * d->cycles;
    *r = clamp16(k * (rb + irb / 3) * (1 + 0.004 * gauss()), max);
    *g = clamp16(k * (gb + irb / 3) * (1 + 0.004 * gauss()), max);
    *b = clamp16(k * (bb + irb / 3) * (1 + 0.004 * gauss()), max);
    *c = clamp16(k * cb * (1 + 0.003 * gauss()), max);
}

int tcs_data_ready(tcs_dev *d)
{
    if (d->sim) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double dt = (now.tv_sec - sim_last.tv_sec) * 1e3 + (now.tv_nsec - sim_last.tv_nsec) * 1e-6;
        return dt >= tcs_atime_ms(d);
    }
    uint8_t st;
    if (rd(d, TCS_REG_STATUS, &st, 1) < 0) return -1;
    return (st & TCS_STATUS_AINT) != 0;
}

int tcs_read_raw(tcs_dev *d, uint16_t *c, uint16_t *r, uint16_t *g, uint16_t *b)
{
    if (d->sim) {
        clock_gettime(CLOCK_MONOTONIC, &sim_last);
        sim_read(d, c, r, g, b);
        return 0;
    }
    /* One auto-increment read of all eight bytes: the device latches the
     * upper bytes when CDATAL is read, so the four channels are coherent. */
    uint8_t v[8];
    if (rd(d, TCS_REG_CDATAL, v, 8) < 0) return -1;
    *c = (uint16_t)(v[0] | v[1] << 8);
    *r = (uint16_t)(v[2] | v[3] << 8);
    *g = (uint16_t)(v[4] | v[5] << 8);
    *b = (uint16_t)(v[6] | v[7] << 8);
    return clear_int(d);
}

/* ---- derived values ----------------------------------------------------- */

unsigned tcs_saturation(double atime_ms)
{
    int cycles = (int)lround(atime_ms / TCS_CYCLE_MS);
    /* Digital saturation: 1024 counts per cycle, capped at 16 bits. */
    unsigned sat = cycles > 63 ? 65535u : 1024u * (unsigned)cycles;
    /* Below 150 ms the ripple of the ADC saturates it earlier (ams app note,
     * same rule as Adafruit's driver): treat 75% as full scale. */
    if (atime_ms < 150) sat -= sat / 4;
    return sat;
}

/* DN40 coefficients for the TCS34725 with no glass over it (open air).
 * With a cover glass or a filter in the light path these change; for an A vs
 * B filter comparison the normalised channel counts are the measurement,
 * and lux/CCT are a convenience. */
#define DN40_GA      1.0
#define DN40_DF      310.0
#define DN40_R_COEF  0.136
#define DN40_G_COEF  1.000
#define DN40_B_COEF  -0.444
#define DN40_CT_COEF 3810.0
#define DN40_CT_OFF  1391.0

void tcs_compute(tcs_sample *s)
{
    double k = s->atime_ms * s->gain;
    s->cn = s->c / k;
    s->rn = s->r / k;
    s->gn = s->g / k;
    s->bn = s->b / k;
    s->saturated = s->c >= tcs_saturation(s->atime_ms);

    double ir = ((double)s->r + s->g + s->b - s->c) / 2;
    if (ir < 0) ir = 0;
    s->ir = ir;
    double r2 = s->r - ir, g2 = s->g - ir, b2 = s->b - ir;
    double g_dd = DN40_R_COEF * r2 + DN40_G_COEF * g2 + DN40_B_COEF * b2;
    double cpl = k / (DN40_GA * DN40_DF);
    s->lux = g_dd / cpl;
    if (s->lux < 0) s->lux = 0;
    s->cct = r2 > 0 ? DN40_CT_COEF * b2 / r2 + DN40_CT_OFF : 0;
}
