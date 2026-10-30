#include "hist.h"

#include <math.h>
#include <string.h>

void hist_reset(hist_t *h)
{
    memset(h, 0, sizeof *h);
}

int hist_add(hist_t *h, double v)
{
    h->n++;
    if (!(v > 0)) { h->under++; return -1; }
    /* small epsilon so exact decade values (1, 10, 100) land in the bin they start */
    int i = (int)floor((log10(v) - HIST_LOG_MIN) * HIST_PER_DECADE + 1e-9);
    if (i < 0) { h->under++; return -1; }
    if (i >= HIST_BINS) { h->over++; return HIST_BINS; }
    h->bin[i]++;
    return i;
}

double hist_edge(int i)
{
    return pow(10.0, HIST_LOG_MIN + (double)i / HIST_PER_DECADE);
}
