/* Log-binned light histogram: equal-width bins in log10(value), so a few
 * lux and tens of thousands of lux get the same relative resolution. */
#ifndef HIST_H
#define HIST_H

#define HIST_LOG_MIN   -2      /* 0.01 lux */
#define HIST_LOG_MAX    6      /* 1e6 lux */
#define HIST_PER_DECADE 10
#define HIST_BINS ((HIST_LOG_MAX - HIST_LOG_MIN) * HIST_PER_DECADE)

typedef struct {
    long bin[HIST_BINS];
    long under;   /* <= 10^HIST_LOG_MIN, including 0 */
    long over;    /* >= 10^HIST_LOG_MAX */
    long n;
} hist_t;

void hist_reset(hist_t *h);
int  hist_add(hist_t *h, double v);       /* returns the bin, -1 under, HIST_BINS over */
double hist_edge(int i);                  /* lower edge of bin i; hist_edge(HIST_BINS) is the top */

#endif
