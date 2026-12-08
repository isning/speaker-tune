#include "speaker_tune_fft.h"

#include <pthread.h>
#include <string.h>

static pthread_once_t g_tables_once = PTHREAD_ONCE_INIT;
static StSharedTables g_tables;

static float eval_biquad_mag2(float w,
                              float b0, float b1, float b2,
                              float a0, float a1, float a2) {
    float c1 = cosf(w);
    float s1 = sinf(w);
    float c2 = cosf(2.0f * w);
    float s2 = sinf(2.0f * w);
    float nr = b0 + b1 * c1 + b2 * c2;
    float ni = -b1 * s1 - b2 * s2;
    float dr = a0 + a1 * c1 + a2 * c2;
    float di = -a1 * s1 - a2 * s2;
    return (nr * nr + ni * ni) / (dr * dr + di * di + 1e-24f);
}

static float iso226_interp_table(float freq_hz, const float *table) {
    if (freq_hz <= ST_ISO226_FREQ[0]) {
        return table[0];
    }
    if (freq_hz >= ST_ISO226_FREQ[ST_ISO226_N - 1]) {
        return table[ST_ISO226_N - 1];
    }
    int hi = 1;
    while (hi < ST_ISO226_N - 1 && freq_hz > ST_ISO226_FREQ[hi]) {
        ++hi;
    }
    int lo = hi - 1;
    float denom = logf(ST_ISO226_FREQ[hi] / ST_ISO226_FREQ[lo]);
    float t = (denom > 1e-6f) ? (logf(freq_hz / ST_ISO226_FREQ[lo]) / denom) : 0.0f;
    return table[lo] + st_clampf(t, 0.0f, 1.0f) * (table[hi] - table[lo]);
}

static void build_shared_tables(void) {
    const int bits = 10; /* log2(1024) */
    for (int i = 0; i < ST_FFT_SIZE; ++i) {
        int rev = 0;
        for (int b = 0; b < bits; ++b) {
            rev = (rev << 1) | ((i >> b) & 1);
        }
        g_tables.bitrev[i] = (uint16_t)rev;
        float hann = 0.5f * (1.0f - cosf(2.0f * ST_PI_F * (float)i / (float)ST_FFT_SIZE));
        g_tables.window[i] = sqrtf(hann);
    }
    for (int k = 0; k < ST_FFT_SIZE / 2; ++k) {
        float ang = -2.0f * ST_PI_F * (float)k / (float)ST_FFT_SIZE;
        g_tables.tw_re[k] = cosf(ang);
        g_tables.tw_im[k] = sinf(ang);
    }

    /* ITU-R BS.1770-4 48 kHz K-weighting pre-filter + RLB high-pass squared magnitude */
    g_tables.bin_kwt2[0] = 0.0f;
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float w = 2.0f * ST_PI_F * (float)k / (float)ST_FFT_SIZE;
        float h1 = eval_biquad_mag2(w,
                                    1.53512485958697f, -2.69169618940638f, 1.19839281085285f,
                                    1.0f, -1.69065929318241f, 0.73248077421585f);
        float h2 = eval_biquad_mag2(w,
                                    1.0f, -2.0f, 1.0f,
                                    1.0f, -1.99004745483398f, 0.99007225036621f);
        g_tables.bin_kwt2[k] = h1 * h2;
    }

    float oct_bw[ST_NUM_BAND20];
    memset(oct_bw, 0, sizeof(oct_bw));
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float wk = (k == ST_FFT_BINS - 1) ? 0.5f : 1.0f;
        oct_bw[ST_BIN_TO_BAND20[k]] += wk / (float)k;
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        g_tables.band_inv_oct[b] = (oct_bw[b] > 1e-6f) ? (1.0f / oct_bw[b]) : 1.0f;
        g_tables.f20_log[b] = logf(ST_F20_HZ[b]);
        float af = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_AF);
        float lu = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_LU);
        float tf = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_TF);
        float bf = powf(0.4f * powf(10.0f, (tf + lu) * 0.1f - 9.0f), af);
        g_tables.iso_af[b] = af;
        g_tables.iso_lu[b] = lu;
        g_tables.iso_bf[b] = bf;
        g_tables.iso_ref_spl[b] = st_iso226_spl(ST_ISO226_REF_PHON, af, lu, bf);
    }
}

__attribute__((constructor)) static void st_tables_ctor(void) {
    st_tables_init();
}

void st_tables_init(void) {
    pthread_once(&g_tables_once, build_shared_tables);
}

const StSharedTables *st_tables_get(void) {
    st_tables_init();
    return &g_tables;
}

float st_interp_log_20band(float freq_hz, const float *band_db) {
    st_tables_init();
    if (freq_hz <= ST_F20_HZ[0]) {
        return band_db[0];
    }
    if (freq_hz >= ST_F20_HZ[ST_NUM_BAND20 - 1]) {
        return band_db[ST_NUM_BAND20 - 1];
    }
    float lf = logf(freq_hz);
    int hi = 1;
    while (hi < ST_NUM_BAND20 - 1 && freq_hz > ST_F20_HZ[hi]) {
        ++hi;
    }
    int lo = hi - 1;
    float denom = g_tables.f20_log[hi] - g_tables.f20_log[lo];
    float t = (denom > 1e-6f) ? ((lf - g_tables.f20_log[lo]) / denom) : 0.0f;
    return band_db[lo] + st_clampf(t, 0.0f, 1.0f) * (band_db[hi] - band_db[lo]);
}

void st_fft_radix2(StCplx *buf, int inverse) {
    st_tables_init();
    for (int i = 0; i < ST_FFT_SIZE; ++i) {
        int j = g_tables.bitrev[i];
        if (i < j) {
            StCplx tmp = buf[i];
            buf[i] = buf[j];
            buf[j] = tmp;
        }
    }
    const float dir = inverse ? -1.0f : 1.0f;
    for (int half = 1; half < ST_FFT_SIZE; half <<= 1) {
        int step = half << 1;
        int tw_stride = ST_FFT_SIZE / step;
        for (int blk = 0; blk < ST_FFT_SIZE; blk += step) {
            for (int m = 0; m < half; ++m) {
                int tw = m * tw_stride;
                float wr = g_tables.tw_re[tw];
                float wi = dir * g_tables.tw_im[tw];
                int i0 = blk + m;
                int i1 = i0 + half;
                StCplx a = buf[i0];
                StCplx b = buf[i1];
                float tr = wr * b.re - wi * b.im;
                float ti = wr * b.im + wi * b.re;
                buf[i0].re = a.re + tr;
                buf[i0].im = a.im + ti;
                buf[i1].re = a.re - tr;
                buf[i1].im = a.im - ti;
            }
        }
    }
    if (inverse) {
        const float inv_n = 1.0f / (float)ST_FFT_SIZE;
        for (int i = 0; i < ST_FFT_SIZE; ++i) {
            buf[i].re *= inv_n;
            buf[i].im *= inv_n;
        }
    }
}
