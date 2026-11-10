/* AS7343 spectral sensor: see as7343.h. */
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

int as_gain_valid(int gain)
{
    return gain == 1 || gain == 4 || gain == 16 || gain == 64 || gain == 256;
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
    if (wr8(d, AS_REG_ENABLE, AS_ENABLE_PON) < 0) goto fail;   /* registers need PON */
    usleep(2000);
    if (wr8(d, AS_REG_CFG0, 0x10) < 0) goto fail;               /* bank 1 for ID */
    if (rd(d, AS_REG_ID, &id, 1) < 0) goto fail;
    if (wr8(d, AS_REG_CFG0, 0x00) < 0) goto fail;
    d->id = id;
    if (id != AS_ID_7343) { errno = ENODEV; goto fail; }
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

int as_open_sim(as_dev *d)
{
    memset(d, 0, sizeof *d);
    d->fd = -1;
    d->sim = 1;
    d->id = AS_ID_7343;
    srand((unsigned)time(NULL));
    return 0;
}

void as_close(as_dev *d)
{
    if (d->fd >= 0) {
        wr8(d, AS_REG_LED, 0);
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
    for (int i = 0; i < AS_NB; i++) {
        double nm = as_band_nm[i];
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
        return dt >= 3 * as_atime_ms(d);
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
