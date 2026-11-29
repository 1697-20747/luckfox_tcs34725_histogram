/* AS7343 / AS7341 spectral sensors: see as7343.h. */
#define _GNU_SOURCE
#include "as7343.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>
#endif

const int as_band_nm[AS_NB] = {405, 425, 450, 475, 515, 550, 555, 600, 640, 690, 745, 855};
const char *const as_band_name[AS_NB] = {"F1", "F2", "FZ", "F3", "F4", "F5", "FY", "FXL", "F6", "F7", "F8", "NIR"};

/* auto-SMUX 18 output order: FZ FY FXL NIR VIS FD | F2 F3 F4 F6 VIS FD | F1 F7 F8 F5 VIS FD
 * -> index into DATA_0..17 for each band in wavelength order */
static const int data_of_band[AS_NB] = {12, 6, 0, 7, 8, 15, 1, 2, 9, 13, 14, 3};
static const int data_vis[3] = {4, 10, 16};

static const int a1_nm[9] = {415, 445, 480, 515, 555, 590, 630, 680, 910};
static const char *const a1_name[9] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "NIR"};

/* AS7341 SMUX tables for registers 0x00..0x13 (Adafruit_AS7341): ADC0..5 =
 * F1 F2 F3 F4 clear NIR, then F5 F6 F7 F8 clear NIR */
static const uint8_t a1_smux[2][20] = {
    {0x30, 0x01, 0x00, 0x00, 0x00, 0x42, 0x00, 0x00, 0x50, 0x00,
     0x00, 0x00, 0x20, 0x04, 0x00, 0x30, 0x01, 0x50, 0x00, 0x06},
    {0x00, 0x00, 0x00, 0x40, 0x02, 0x00, 0x10, 0x03, 0x50, 0x10,
     0x03, 0x00, 0x00, 0x00, 0x24, 0x00, 0x00, 0x50, 0x00, 0x06},
};

static void set_model(as_dev *d, int model)
{
    d->model = model;
    if (model == 7341) {
        d->nb = 9; d->nm = a1_nm; d->name = a1_name;
        d->ir = 8; d->r = 6; d->g = 3; d->b = 2;      /* NIR 910, F7 630, F4 515, F3 480 */
    } else {
        d->nb = AS_NB; d->nm = as_band_nm; d->name = as_band_name;
        d->ir = 11; d->r = 7; d->g = 4; d->b = 3;     /* NIR 855, FXL 600, F4 515, F3 475 */
    }
}

const char *as_model_name(const as_dev *d) { return d->model == 7341 ? "as7341" : "as7343"; }
int as_integrations(const as_dev *d) { return d->model == 7341 ? 2 : 3; }

int as_gain_valid(int gain)
{
    return gain == 1 || gain == 4 || gain == 16 || gain == 64 || gain == 256 || gain == 512;
}

static int again_of(int gain)   /* AGAIN code: 1x = 1, 2x = 2, 4x = 3, ... */
{
    int code = 1;
    while (gain > 1) { gain >>= 1; code++; }
    return code;
}

static int wr8(as_dev *d, uint8_t reg, uint8_t val)
{
    uint8_t b[2] = {reg, val};
    return write(d->fd, b, 2) == 2 ? 0 : -1;
}

static int rd(as_dev *d, uint8_t reg, uint8_t *buf, int n)
{
    if (write(d->fd, &reg, 1) != 1) return -1;
    return read(d->fd, buf, n) == n ? 0 : -1;
}

int as_open(as_dev *d, const char *i2c_dev, int addr)
{
    memset(d, 0, sizeof *d);
    d->fd = -1;
#ifdef __linux__
    d->fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) return -1;
    if (ioctl(d->fd, I2C_SLAVE, addr) < 0) goto fail;
    uint8_t id;
    if (wr8(d, AS_REG_ENABLE, AS_ENABLE_PON) < 0) goto fail;   /* registers need PON (same on both) */
    usleep(2000);
    /* AS7341 first: its ID is in the normal bank, so the probe writes nothing
     * else (0xBF, the AS7343's bank switch, is undocumented on the AS7341) */
    if (rd(d, A1_REG_ID, &id, 1) < 0) goto fail;
    if ((id & 0xFC) == AS_ID_7341) {
        d->id = id & 0xFC;
        set_model(d, 7341);
        return 0;
    }
    if (wr8(d, AS_REG_CFG0, 0x10) < 0) goto fail;               /* AS7343: bank 1 for ID */
    if (rd(d, AS_REG_ID, &id, 1) < 0) goto fail;
    if (wr8(d, AS_REG_CFG0, 0x00) < 0) goto fail;
    d->id = id;
    if (id != AS_ID_7343) { errno = ENODEV; goto fail; }
    set_model(d, 7343);
    return 0;
fail:;
    int e = errno;
    close(d->fd);
    d->fd = -1;
    errno = e;
    return -1;
#else
    (void)i2c_dev; (void)addr;
    errno = ENOSYS;
    return -1;
#endif
}

int as_open_sim(as_dev *d, int model)
{
    memset(d, 0, sizeof *d);
    d->fd = -1;
    d->sim = 1;
    set_model(d, model == 7341 ? 7341 : 7343);
    d->id = d->model == 7341 ? AS_ID_7341 : AS_ID_7343;
    srand((unsigned)time(NULL));
    return 0;
}

static int a1_bank(as_dev *d, int bank1)   /* CFG0.REG_BANK, other bits kept */
{
    uint8_t v;
    if (rd(d, A1_REG_CFG0, &v, 1) < 0) return -1;
    return wr8(d, A1_REG_CFG0, (uint8_t)(bank1 ? v | 0x10 : v & ~0x10));
}

/* AS7341: stop, load SMUX table `ph`, start one integration */
static int a1_start(as_dev *d, int ph)
{
    if (wr8(d, AS_REG_ENABLE, AS_ENABLE_PON) < 0) return -1;
    if (wr8(d, A1_REG_CFG6, 0x10) < 0) return -1;              /* SMUX command: write */
    uint8_t b[21];
    b[0] = 0x00;
    memcpy(b + 1, a1_smux[ph], 20);
    if (write(d->fd, b, 21) != 21) return -1;                  /* auto-increment 0x00..0x13 */
    if (wr8(d, AS_REG_ENABLE, AS_ENABLE_PON | A1_ENABLE_SMUXEN) < 0) return -1;
    for (int i = 0; i < 100; i++) {                            /* SMUXEN clears when done */
        uint8_t en;
        if (rd(d, AS_REG_ENABLE, &en, 1) < 0) return -1;
        if (!(en & A1_ENABLE_SMUXEN)) break;
        if (i == 99) { errno = ETIMEDOUT; return -1; }
        usleep(1000);
    }
    d->phase = ph;
    return wr8(d, AS_REG_ENABLE, AS_ENABLE_PON | AS_ENABLE_SP_EN);
}

static int a1_led(as_dev *d, int on)
{
    uint8_t cfg;
    if (a1_bank(d, 1) < 0) return -1;
    if (rd(d, A1_REG_CONFIG, &cfg, 1) < 0) return -1;
    if (wr8(d, A1_REG_CONFIG, (uint8_t)(on ? cfg | 0x08 : cfg & ~0x08)) < 0) return -1;   /* LED_SEL */
    if (wr8(d, A1_REG_LED, on ? (uint8_t)(0x80 | 3) : 0) < 0) return -1;                  /* 10 mA */
    return a1_bank(d, 0);
}

void as_close(as_dev *d)
{
    if (d->fd >= 0) {
        if (d->model == 7341) a1_led(d, 0);
        else wr8(d, AS_REG_LED, 0);
        wr8(d, AS_REG_ENABLE, 0);
        close(d->fd);
    }
    d->fd = -1;
}

int as_configure(as_dev *d, double atime_ms, int gain)
{
    if (!as_gain_valid(gain)) { errno = EINVAL; return -1; }
    int at = (int)lround(atime_ms / AS_STEP_MS) - 1;
    if (at < 0) at = 0;
    if (at > 255) at = 255;
    d->atime = at;
    d->gain = gain;
    if (d->sim) return 0;
    if (wr8(d, AS_REG_ENABLE, AS_ENABLE_PON) < 0) return -1;     /* stop any measurement */
    usleep(2000);
    if (d->model == 7341) {
        if (a1_bank(d, 0) < 0) return -1;
        if (wr8(d, AS_REG_ATIME, (uint8_t)at) < 0) return -1;
        if (wr8(d, A1_REG_ASTEP_L, AS_ASTEP & 0xFF) < 0) return -1;
        if (wr8(d, A1_REG_ASTEP_H, AS_ASTEP >> 8) < 0) return -1;
        if (wr8(d, A1_REG_CFG1, (uint8_t)again_of(gain)) < 0) return -1;
        return a1_start(d, 0);
    }
    if (wr8(d, AS_REG_ATIME, (uint8_t)at) < 0) return -1;
    if (wr8(d, AS_REG_ASTEP_L, AS_ASTEP & 0xFF) < 0) return -1;
    if (wr8(d, AS_REG_ASTEP_H, AS_ASTEP >> 8) < 0) return -1;
    if (wr8(d, AS_REG_CFG1, (uint8_t)again_of(gain)) < 0) return -1;
    if (wr8(d, AS_REG_CFG20, 3 << 5) < 0) return -1;              /* auto-SMUX, 18 channels */
    /* AINT at the end of every complete measurement (persistence 0), cleared
     * after each read, marks new data (same scheme as the TCS34725 driver) */
    if (wr8(d, AS_REG_PERS, 0) < 0) return -1;
    if (wr8(d, AS_REG_INTENAB, 0x08) < 0) return -1;
    if (wr8(d, AS_REG_STATUS, 0xFF) < 0) return -1;
    return wr8(d, AS_REG_ENABLE, AS_ENABLE_PON | AS_ENABLE_SP_EN);
}

double as_atime_ms(const as_dev *d)
{
    return (d->atime + 1) * AS_STEP_MS;
}

unsigned as_full_scale(const as_dev *d)
{
    unsigned fs = (unsigned)(d->atime + 1) * (AS_ASTEP + 1);
    return fs > 65535 ? 65535 : fs;
}

int as_led(as_dev *d, int on)
{
    if (d->sim) return 0;
    if (d->model == 7341) return a1_led(d, on);
    return wr8(d, AS_REG_LED, on ? (uint8_t)(0x80 | 3) : 0);   /* 4 + 2*3 = 10 mA */
}

/* ---- simulation ---------------------------------------------------------
 * A warm-white LED (blue die at 450 nm plus a broad phosphor hump) with a
 * slow drift and noise; the filter is a transmission interpolated between
 * blue (450), green (530) and red (620 nm). */
static double sim_tr = 1, sim_tg = 1, sim_tb = 1;
static struct timespec sim_last;

void as_sim_set_filter(double tr, double tg, double tb)
{
    sim_tr = tr; sim_tg = tg; sim_tb = tb;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static double sim_trans(double nm)
{
    if (nm <= 450) return sim_tb;
    if (nm <= 530) return sim_tb + (sim_tg - sim_tb) * (nm - 450) / 80;
    if (nm <= 620) return sim_tg + (sim_tr - sim_tg) * (nm - 530) / 90;
    return sim_tr;
}

static double sim_led(double nm)   /* relative spectral power */
{
    return 0.55 * exp(-0.5 * pow((nm - 450) / 11, 2)) + exp(-0.5 * pow((nm - 595) / 65, 2));
}

static void sim_read(as_dev *d, as_raw *r)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    double level = 1.0 + 0.15 * sin(t / 20.0) + 0.03 * gauss();
    double k = as_atime_ms(d) * d->gain * level * 0.6;
    unsigned fs = as_full_scale(d);
    double vis = 0;
    r->asat = 0;
    for (int i = 0; i < d->nb; i++) {
        double nm = d->nm[i];
        double v = k * (sim_led(nm) + (nm > 800 ? 0.05 : 0)) * sim_trans(nm) * (1 + 0.004 * gauss());
        if (v >= fs) { v = fs; r->asat = 1; }
        r->band[i] = (uint16_t)(v < 0 ? 0 : v);
        if (nm < 700) vis += v / 4;
    }
    r->vis = (uint16_t)(vis > fs ? fs : vis);
}

int as_data_ready(as_dev *d)
{
    if (d->sim) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double dt = (now.tv_sec - sim_last.tv_sec) * 1e3 + (now.tv_nsec - sim_last.tv_nsec) * 1e-6;
        return dt >= as_integrations(d) * as_atime_ms(d);
    }
    if (d->model == 7341) {
        uint8_t st;
        if (rd(d, A1_REG_STATUS2, &st, 1) < 0) return -1;
        if (!(st & A1_STATUS2_AVALID)) return 0;
        if (d->phase == 1) return 1;
        /* first half done: keep it (ASTATUS first latches CH0..5), start the second */
        if (rd(d, A1_REG_ASTATUS, d->ph0, 13) < 0) return -1;
        return a1_start(d, 1) < 0 ? -1 : 0;
    }
    uint8_t st;
    if (rd(d, AS_REG_STATUS, &st, 1) < 0) return -1;
    return (st & AS_STATUS_AINT) != 0;
}

int as_read(as_dev *d, as_raw *r)
{
    if (d->sim) {
        clock_gettime(CLOCK_MONOTONIC, &sim_last);
        sim_read(d, r);
        return 0;
    }
    if (d->model == 7341) {
        uint8_t v[13];
        if (d->phase != 1) { errno = EAGAIN; return -1; }
        if (rd(d, A1_REG_ASTATUS, v, 13) < 0) return -1;
        const uint8_t *p[2] = {d->ph0 + 1, v + 1};
        r->asat = ((d->ph0[0] | v[0]) & AS_ASTATUS_ASAT) != 0;
        for (int h = 0; h < 2; h++)
            for (int i = 0; i < 4; i++) r->band[4 * h + i] = (uint16_t)(p[h][2 * i] | p[h][2 * i + 1] << 8);
        unsigned nir = 0, vis = 0;
        for (int h = 0; h < 2; h++) {
            vis += (unsigned)(p[h][8] | p[h][9] << 8);
            nir += (unsigned)(p[h][10] | p[h][11] << 8);
        }
        r->band[8] = (uint16_t)(nir / 2);
        r->vis = (uint16_t)(vis / 2);
        return a1_start(d, 0);                                  /* next reading */
    }
    /* ASTATUS first: reading it latches all 18 data registers, so one
     * 37-byte auto-increment read is a coherent set */
    uint8_t v[37];
    if (rd(d, AS_REG_ASTATUS, v, 37) < 0) return -1;
    const uint8_t *data = v + 1;
    r->asat = (v[0] & AS_ASTATUS_ASAT) != 0;
    for (int i = 0; i < AS_NB; i++) {
        int k = data_of_band[i];
        r->band[i] = (uint16_t)(data[2 * k] | data[2 * k + 1] << 8);
    }
    unsigned vis = 0;
    for (int j = 0; j < 3; j++) vis += (unsigned)(data[2 * data_vis[j]] | data[2 * data_vis[j] + 1] << 8);
    r->vis = (uint16_t)(vis / 3);
    return wr8(d, AS_REG_STATUS, AS_STATUS_AINT);   /* clear AINT */
}
