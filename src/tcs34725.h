/* TCS34725 RGB + clear light sensor (ams), I2C address 0x29.
 * Register map, timing and the lux/CCT method are from the ams TCS3472
 * datasheet and ams design note DN40 ("Lux and CCT calculations using ams
 * colour sensors"). */
#ifndef TCS34725_H
#define TCS34725_H

#include <stdint.h>

#define TCS_ADDR        0x29
#define TCS_CMD         0x80   /* command bit, repeated-byte protocol */
#define TCS_CMD_AUTOINC 0xA0   /* command bit + auto-increment */

#define TCS_REG_ENABLE  0x00
#define TCS_REG_ATIME   0x01
#define TCS_REG_WTIME   0x03
#define TCS_REG_PERS    0x0C
#define TCS_REG_CONFIG  0x0D
#define TCS_REG_CONTROL 0x0F
#define TCS_REG_ID      0x12
#define TCS_REG_STATUS  0x13
#define TCS_REG_CDATAL  0x14   /* C, R, G, B: 4 x 16-bit little-endian */

#define TCS_ENABLE_PON  0x01
#define TCS_ENABLE_AEN  0x02
#define TCS_ENABLE_AIEN 0x10
#define TCS_STATUS_AVALID 0x01
#define TCS_STATUS_AINT 0x10
/* special function: clear the RGBC interrupt */
#define TCS_CMD_CLEAR_INT 0xE6

#define TCS_ID_34725    0x44   /* TCS34721 / TCS34725 */
#define TCS_ID_34727    0x4D   /* TCS34723 / TCS34727 */

/* One integration cycle is 2.4 ms; ATIME = 256 - cycles (0x00 = 256 cycles). */
#define TCS_CYCLE_MS    2.4

typedef struct {
    int fd;            /* /dev/i2c-N, or -1 in simulation */
    int sim;           /* 1: synthetic data, no hardware */
    int id;            /* ID register value */
    int cycles;        /* integration cycles, 1..256 */
    int gain;          /* 1, 4, 16 or 60 */
} tcs_dev;

typedef struct {
    uint16_t c, r, g, b;   /* raw counts */
    double atime_ms;
    int gain;
    double cn, rn, gn, bn; /* counts / (ms * gain): comparable across settings */
    double ir;             /* DN40 IR estimate, counts */
    double lux;
    double cct;            /* kelvin, 0 if not computable */
    int saturated;
    /* AS7343 only (nb = 12; 0 for the TCS34725): bands in wavelength order */
    int nb;
    uint16_t band[12];
    double bandn[12];      /* counts / (ms * gain) */
} tcs_sample;

int  tcs_open(tcs_dev *d, const char *i2c_dev, int addr);  /* 0 ok, -1 error (errno) */
int  tcs_open_sim(tcs_dev *d);
void tcs_close(tcs_dev *d);
int  tcs_configure(tcs_dev *d, double atime_ms, int gain);  /* powers on, sets ATIME + gain */
int  tcs_data_ready(tcs_dev *d);                             /* 1 ready, 0 not yet, -1 error */
int  tcs_read_raw(tcs_dev *d, uint16_t *c, uint16_t *r, uint16_t *g, uint16_t *b);
double tcs_atime_ms(const tcs_dev *d);

/* Fills the derived fields of s from its raw counts, atime_ms and gain. */
void tcs_compute(tcs_sample *s);
/* Count at which the clear channel is treated as saturated. */
unsigned tcs_saturation(double atime_ms);
int  tcs_gain_index(int gain);  /* CONTROL register value, -1 if invalid */
/* Simulation only: per-channel transmission applied to the synthetic light. */
void tcs_sim_set_filter(double tr, double tg, double tb);

#endif
