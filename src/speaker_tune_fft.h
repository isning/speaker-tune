/* Shared FFT, perceptual curve, and scalar DSP math helpers. */
#ifndef SPEAKER_TUNE_FFT_H
#define SPEAKER_TUNE_FFT_H

#include <math.h>
#include <stdint.h>

#include "speaker_tune_tables.h"

#define ST_EPS_PWR         1e-12f
#define ST_DB_TO_LN        0.11512925465f /* ln(10) / 20 */
#define ST_LN_TO_DB10      4.34294481903f /* 10 / ln(10) */
#define ST_PI_F            3.14159265358979323846f
#define ST_ISO226_REF_PHON 78.0f

typedef struct {
    float re;
    float im;
} StCplx;

typedef struct {
    StCplx l;
    StCplx r;
} StStereoSpec;

typedef struct {
    uint16_t bitrev[ST_FFT_SIZE];
    float window[ST_FFT_SIZE];
    float tw_re[ST_FFT_SIZE / 2];
    float tw_im[ST_FFT_SIZE / 2];
    float band_inv_oct[ST_NUM_BAND20];
    float f20_log[ST_NUM_BAND20];
    float bin_kwt2[ST_FFT_BINS];
    float iso_af[ST_NUM_BAND20];
    float iso_lu[ST_NUM_BAND20];
    float iso_bf[ST_NUM_BAND20];
    float iso_ref_spl[ST_NUM_BAND20];
} StSharedTables;

static inline float st_clampf(float x, float lo, float hi) {
    if (!isfinite(x)) {
        return lo;
    }
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float st_time_coeff(float dt_sec, float tau_sec) {
    if (tau_sec <= 1e-6f) {
        return 1.0f;
    }
    return 1.0f - expf(-dt_sec / tau_sec);
}

static inline float st_iso226_spl(float ln_phon, float af, float lu, float bf) {
    float a_f = fmaxf(1e-12f, 4.47e-3f * (powf(10.0f, 0.025f * ln_phon) - 1.15f) + bf);
    return (10.0f / af) * log10f(a_f) - lu + 94.0f;
}

/* Thread-safe one-time initialization and read-only accessor for shared DSP tables. */
void st_tables_init(void);
const StSharedTables *st_tables_get(void);

/* Interpolate a 20-band curve linearly in log-frequency space. */
float st_interp_log_20band(float freq_hz, const float *band_db);

/* In-place 1024-pt complex radix-2 FFT (inverse != 0 computes scaled IFFT). */
void st_fft_radix2(StCplx *buf, int inverse);

#endif /* SPEAKER_TUNE_FFT_H */
