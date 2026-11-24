/* AS7343 14-channel / AS7341 11-channel spectral sensors (ams OSRAM), I2C
 * address 0x39. as_open() reads the chip ID and picks the model; the two
 * share this interface (d->model, d->nb bands, d->nm wavelengths).
 *
 * AS7341 (DS000504): ID register 0x92 (bits 7:2 = 0x24). 6 ADCs, so a full
 * reading is two integrations with the switch matrix (SMUX) rewritten in
 * between: F1-F4 + clear + NIR, then F5-F8 + clear + NIR. Bands:
 *   F1 415, F2 445, F3 480, F4 515, F5 555, F6 590, F7 630, F8 680, NIR 910
 * SMUX tables as in Adafruit's AS7341 library. Tested on hardware: ID and
 * register defaults read on a module sold as "AS7343".
 *
 * AS7343
 *
 * Register map from the ams OSRAM AS7343 datasheet (DS001255). The chip
 * reads 6 channels per integration through a switch matrix (SMUX); in
 * "auto-SMUX 18" mode it runs three integrations back to back and returns
 * 18 values: the 12 bands below, plus the clear (VIS) and flicker (FD)
 * channels once per integration.
 *
 * Bands in wavelength order (peak nm, datasheet names):
 *   F1 405, F2 425, FZ 450, F3 475, F4 515, F5 550, FY 555, FXL 600,
 *   F6 640, F7 690, F8 745, NIR 855
 *
 * Not yet tested on hardware: written from the datasheet register map
 * (cross-checked against SparkFun's AS7343 Arduino library). */
#ifndef AS7343_H
#define AS7343_H

#include <stdint.h>

#define AS_ADDR        0x39
#define AS_NB          12     /* most bands of any model (AS7343) */

#define AS_REG_ID      0x5A   /* bank 1 (CFG0.REG_BANK = 1) */
#define AS_ID_7343     0x81
#define AS_ID_7341     0x24   /* AS7341 register 0x92, bits 7:2 */

/* AS7341 registers (DS000504) */
#define A1_REG_ID      0x92
#define A1_REG_ASTATUS 0x94   /* ASAT bit 7; reading it latches CH0..CH5 */
#define A1_REG_STATUS2 0xA3   /* AVALID bit 6 */
#define A1_REG_CFG0    0xA9   /* REG_BANK bit 4 */
#define A1_REG_CFG1    0xAA   /* AGAIN bits 4:0 */
#define A1_REG_CFG6    0xAF   /* SMUX_CMD bits 4:3: 2 = write */
#define A1_REG_ASTEP_L 0xCA
#define A1_REG_ASTEP_H 0xCB
#define A1_REG_CONFIG  0x70   /* bank 1: LED_SEL bit 3 */
#define A1_REG_LED     0x74   /* bank 1: LED_ACT bit 7, LED_DRIVE bits 6:0 */
#define A1_ENABLE_SMUXEN 0x10
#define A1_STATUS2_AVALID 0x40
#define AS_REG_ENABLE  0x80   /* PON bit 0, SP_EN bit 1 */
#define AS_REG_ATIME   0x81
#define AS_REG_STATUS2 0x90   /* AVALID bit 6 */
#define AS_REG_STATUS  0x93   /* AINT bit 3; write 1 to clear */
#define AS_REG_ASTATUS 0x94   /* ASAT bit 7; reading it latches DATA_0..17 */
#define AS_REG_DATA0   0x95   /* 18 x 16-bit little-endian */
#define AS_REG_CFG0    0xBF   /* REG_BANK bit 4 */
#define AS_REG_CFG1    0xC6   /* AGAIN bits 4:0 (0 = 0.5x, n = 2^(n-1)x) */
#define AS_REG_LED     0xCD   /* LED_ACT bit 7, LED_DRIVE bits 6:0 (4 mA + 2 mA * n) */
#define AS_REG_PERS    0xCF
#define AS_REG_ASTEP_L 0xD4
#define AS_REG_ASTEP_H 0xD5
#define AS_REG_CFG20   0xD6   /* auto_smux bits 6:5: 3 = 18 channels */
#define AS_REG_INTENAB 0xF9   /* SP_IEN bit 3 */

#define AS_ENABLE_PON   0x01
#define AS_ENABLE_SP_EN 0x02
#define AS_STATUS_AINT  0x08
#define AS_ASTATUS_ASAT 0x80

/* ASTEP 999: one ATIME step is 1000 x 2.78 us = 2.78 ms. */
#define AS_ASTEP        999
#define AS_STEP_MS      2.78

extern const int as_band_nm[AS_NB];               /* AS7343 */
extern const char *const as_band_name[AS_NB];

typedef struct {
    int fd;            /* /dev/i2c-N, or -1 in simulation */
    int sim;
    int id;
    int model;         /* 7343 or 7341 */
    int nb;            /* bands: 12 (AS7343) or 9 (AS7341) */
    const int *nm;     /* peak wavelength of each band, ascending; the last is NIR */
    const char *const *name;
    int ir, r, g, b;   /* band indices nearest the TCS34725's IR / R / G / B */
    int phase;         /* AS7341: 0 = F1-F4 integrating, 1 = F5-F8 integrating */
    uint8_t ph0[13];   /* AS7341: ASTATUS + CH0..5 from the first integration */
    int atime;         /* ATIME register, 0..255 */
    int gain;          /* 1, 4, 16, 64 or 256 */
} as_dev;

typedef struct {
    uint16_t band[AS_NB];  /* raw counts, wavelength order (d->nb used) */
    uint16_t vis;          /* clear channel, mean over the integrations */
    int asat;              /* the chip flagged saturation */
} as_raw;

int  as_open(as_dev *d, const char *i2c_dev, int addr);   /* 0 ok, -1 error (errno; ENODEV: wrong ID) */
int  as_open_sim(as_dev *d, int model);           /* model 7343 or 7341 */
const char *as_model_name(const as_dev *d);      /* "as7343" / "as7341" */
int  as_integrations(const as_dev *d);           /* per full reading: 3 (AS7343) or 2 (AS7341) */
void as_close(as_dev *d);
int  as_configure(as_dev *d, double atime_ms, int gain);
double as_atime_ms(const as_dev *d);          /* one integration; see as_integrations() */
int  as_data_ready(as_dev *d);                /* 1 ready, 0 not yet, -1 error */
int  as_read(as_dev *d, as_raw *r);
int  as_led(as_dev *d, int on);               /* chip's LED driver (LDR pin), 10 mA */
unsigned as_full_scale(const as_dev *d);
int  as_gain_valid(int gain);
void as_sim_set_filter(double tr, double tg, double tb);

#endif
