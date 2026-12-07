/*
 * Universal Linux Speaker Tune LADSPA v1.1 Plugin
 *
 * Device-independent 48 kHz multi-stage psychoacoustic DSP engine parameterized at
 * instantiate() time from an external XML calibration file:
 *   1. Volume Leveler + 20-band ISO-226 Dynamic Equal-Loudness Contour
 *   2. Intelligent EQ (20-band smoothed adaptive spectral tilt)
 *   3. Dialog Enhancer (speech-ratio & mid-coherence gated midrange lift)
 *   4. Speaker Surround Virtualizer (10-deg complex XTC + 4-ch orthonormal FDN)
 *   5. Software Audio Optimizer + XML Multi-Band Compressor + VolMax (when Hardware Offload == 0)
 *   6. 20-Band Multiband Regulator (C1 soft-knee + XML timbre preservation)
 *   7. Instant-attack / 30 ms-release safety limiter (-0.20 dBFS)
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "speaker_tune_tables.h"
#include "speaker_tune_xml.h"

/* ---------- Minimal LADSPA v1.1 ABI (self-contained, no extra header dependency) ---------- */

typedef float LADSPA_Data;
typedef int LADSPA_Properties;
typedef int LADSPA_PortDescriptor;
typedef int LADSPA_PortRangeHintDescriptor;
typedef void *LADSPA_Handle;

#define LADSPA_PROPERTY_REALTIME        0x1
#define LADSPA_PROPERTY_INPLACE_BROKEN  0x2
#define LADSPA_PROPERTY_HARD_RT_CAPABLE 0x4

#define LADSPA_PORT_INPUT   0x1
#define LADSPA_PORT_OUTPUT  0x2
#define LADSPA_PORT_CONTROL 0x4
#define LADSPA_PORT_AUDIO   0x8

#define LADSPA_HINT_BOUNDED_BELOW   0x1
#define LADSPA_HINT_BOUNDED_ABOVE   0x2
#define LADSPA_HINT_TOGGLED         0x4
#define LADSPA_HINT_SAMPLE_RATE     0x8
#define LADSPA_HINT_LOGARITHMIC     0x10
#define LADSPA_HINT_INTEGER         0x20
#define LADSPA_HINT_DEFAULT_MINIMUM 0x40
#define LADSPA_HINT_DEFAULT_LOW     0x80
#define LADSPA_HINT_DEFAULT_MIDDLE  0xC0
#define LADSPA_HINT_DEFAULT_HIGH    0x100
#define LADSPA_HINT_DEFAULT_MAXIMUM 0x140
#define LADSPA_HINT_DEFAULT_0       0x200
#define LADSPA_HINT_DEFAULT_1       0x240

typedef struct {
    LADSPA_PortRangeHintDescriptor HintDescriptor;
    LADSPA_Data LowerBound;
    LADSPA_Data UpperBound;
} LADSPA_PortRangeHint;

typedef struct _LADSPA_Descriptor {
    unsigned long UniqueID;
    const char *Label;
    LADSPA_Properties Properties;
    const char *Name;
    const char *Maker;
    const char *Copyright;
    unsigned long PortCount;
    const LADSPA_PortDescriptor *PortDescriptors;
    const char *const *PortNames;
    const LADSPA_PortRangeHint *PortRangeHints;
    void *ImplementationData;
    LADSPA_Handle (*instantiate)(const struct _LADSPA_Descriptor *Descriptor,
                                 unsigned long SampleRate);
    void (*connect_port)(LADSPA_Handle Instance, unsigned long Port, LADSPA_Data *DataLocation);
    void (*activate)(LADSPA_Handle Instance);
    void (*run)(LADSPA_Handle Instance, unsigned long SampleCount);
    void (*run_adding)(LADSPA_Handle Instance, unsigned long SampleCount);
    void (*set_run_adding_gain)(LADSPA_Handle Instance, LADSPA_Data Gain);
    void (*deactivate)(LADSPA_Handle Instance);
    void (*cleanup)(LADSPA_Handle Instance);
} LADSPA_Descriptor;

/* ---------- DSP constants & complex radix-2 FFT ---------- */

#define PORT_IN_L      0
#define PORT_IN_R      1
#define PORT_OUT_L     2
#define PORT_OUT_R     3
#define PORT_PROFILE   4
#define PORT_VL_OVR    5
#define PORT_VIRT_OVR  6
#define PORT_REG_OVR   7
#define PORT_HW_OFFLD  8
#define NUM_PORTS      9

#define NUM_DESCRIPTORS 3

#define RING_CAP       4096
#define RING_MASK      (RING_CAP - 1)
#define EPS_PWR        1e-12f
#define DB_TO_LN       0.11512925465f /* ln(10) / 20 */
#define LN_TO_DB10     4.34294481903f /* 10 / ln(10) */
#define NOISE_GATE_DB  (-55.0f)
#define LIMITER_CEIL   0.9772372f /* -0.20 dBFS */
#define HARD_CEIL      0.982f     /* -0.158 dBFS guard */
#define M_PI_F         3.14159265358979323846f

#define DEFAULT_XML_PATH "/etc/speaker-tune/calibration.xml"

typedef struct {
    float re;
    float im;
} Cplx;

typedef struct {
    Cplx l;
    Cplx r;
} StereoSpec;

static int g_tables_init = 0;
static uint16_t g_bitrev[ST_FFT_SIZE];
static float g_window[ST_FFT_SIZE];
static float g_tw_re[ST_FFT_SIZE / 2];
static float g_tw_im[ST_FFT_SIZE / 2];
static float g_band_inv_bins[ST_NUM_BAND20];
static float g_f20_log[ST_NUM_BAND20];

static void init_shared_dsp_tables(void) {
    if (g_tables_init) {
        return;
    }
    int bits = 10; /* log2(1024) */
    for (int i = 0; i < ST_FFT_SIZE; ++i) {
        int rev = 0;
        for (int b = 0; b < bits; ++b) {
            rev = (rev << 1) | ((i >> b) & 1);
        }
        g_bitrev[i] = (uint16_t)rev;
        float hann = 0.5f * (1.0f - cosf(2.0f * M_PI_F * (float)i / (float)ST_FFT_SIZE));
        g_window[i] = sqrtf(hann);
    }
    for (int k = 0; k < ST_FFT_SIZE / 2; ++k) {
        float ang = -2.0f * M_PI_F * (float)k / (float)ST_FFT_SIZE;
        g_tw_re[k] = cosf(ang);
        g_tw_im[k] = sinf(ang);
    }
    int counts[ST_NUM_BAND20];
    memset(counts, 0, sizeof(counts));
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        counts[ST_BIN_TO_BAND20[k]]++;
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        g_band_inv_bins[b] = (counts[b] > 0) ? (1.0f / (float)counts[b]) : 1.0f;
        g_f20_log[b] = logf(ST_F20_HZ[b]);
    }
    g_tables_init = 1;
}

static inline float clampf(float x, float lo, float hi) {
    if (!isfinite(x)) {
        return lo;
    }
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static void fft_radix2(Cplx *buf, int inverse) {
    for (int i = 0; i < ST_FFT_SIZE; ++i) {
        int j = g_bitrev[i];
        if (i < j) {
            Cplx tmp = buf[i];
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
                float wr = g_tw_re[tw];
                float wi = dir * g_tw_im[tw];
                int i0 = blk + m;
                int i1 = i0 + half;
                Cplx a = buf[i0];
                Cplx b = buf[i1];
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

typedef struct {
    const char *endpoint;
    const char *primary_env;
} DescriptorRole;

typedef struct {
    float sample_rate;
    const LADSPA_Data *in_l;
    const LADSPA_Data *in_r;
    LADSPA_Data *out_l;
    LADSPA_Data *out_r;
    const LADSPA_Data *port_profile;
    const LADSPA_Data *port_vl_ovr;
    const LADSPA_Data *port_virt_ovr;
    const LADSPA_Data *port_reg_ovr;
    const LADSPA_Data *port_hw_offload;

    /* Loaded runtime XML calibration + precomputed AO bin curves */
    SpeakerTuneCalibration cal;
    float ao_bin_lin_l[ST_NUM_PROFILES][ST_FFT_BINS];
    float ao_bin_lin_r[ST_NUM_PROFILES][ST_FFT_BINS];
    float mbc_a_att[ST_NUM_PROFILES][ST_MAX_MBC_GROUPS];
    float mbc_a_rel[ST_NUM_PROFILES][ST_MAX_MBC_GROUPS];

    /* STFT FIFOs & overlap-add (+16 float pad avoids 4096-byte L/R cache aliasing on E-cores) */
    float in_fifo_l[ST_FFT_SIZE + 16];
    float in_fifo_r[ST_FFT_SIZE + 16];
    int in_pos;

    float ola_l[ST_FFT_HOP + 16];
    float ola_r[ST_FFT_HOP + 16];

    float out_ring_l[RING_CAP + 16];
    float out_ring_r[RING_CAP + 16];
    int out_head;
    int out_tail;
    int out_count;

    Cplx fft_buf[ST_FFT_SIZE];
    StereoSpec spec[ST_FFT_BINS];

    /* Adaptive state per hop (dt = HOP / fs) */
    float vl_env_db;
    float vl_gain_db;
    float vl_contour_db[ST_NUM_BAND20];
    float ieq_env_db[ST_NUM_BAND20];
    float ieq_gain_db[ST_NUM_BAND20];
    float ieq_rel_est[ST_NUM_BAND20];
    int ieq_init;
    float de_prob;
    float mbc_gain_db[ST_MAX_MBC_GROUPS];
    float reg_gr_db[ST_NUM_BAND20];

    /* Per-sample safety limiter state */
    float lim_gain;
    int was_bypass;

    /* Exponential smoothing coefficients computed for sample_rate */
    float a_vl_att;
    float a_vl_rel;
    float a_vl_gate_rel;
    float a_ieq_env;
    float a_ieq_gain;
    float a_de_att;
    float a_de_rel;
    float a_reg_att;
    float a_reg_rel;
    float a_lim_rel;

    /* 4-ch orthonormal FDN ring buffer (AoS [8][520][4] keeps all 4 channels contiguous) */
    int fdn_pos;
    int fdn_active;
    Cplx fdn_buf[8][520][4];
} SpeakerTuneInstance;

static inline float time_coeff(float dt_sec, float tau_sec) {
    if (tau_sec <= 1e-6f) {
        return 1.0f;
    }
    return 1.0f - expf(-dt_sec / tau_sec);
}

static float interp_log_20band(float freq_hz, const float *band_db) {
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
    float denom = g_f20_log[hi] - g_f20_log[lo];
    float t = (denom > 1e-6f) ? ((lf - g_f20_log[lo]) / denom) : 0.0f;
    return band_db[lo] + clampf(t, 0.0f, 1.0f) * (band_db[hi] - band_db[lo]);
}

static void precompute_calibration_tables(SpeakerTuneInstance *st) {
    const float df = st->sample_rate / (float)ST_FFT_SIZE;
    const float dt_hop = (float)ST_FFT_HOP / st->sample_rate;

    for (int p = 0; p < ST_NUM_PROFILES; ++p) {
        const SpeakerTuneProfile *pt = &st->cal.profiles[p];
        if (pt->ao_enable) {
            for (int k = 0; k < ST_FFT_BINS; ++k) {
                float f = (float)k * df;
                float dbl = interp_log_20band(f, pt->ao_db_l);
                float dbr = interp_log_20band(f, pt->ao_db_r);
                st->ao_bin_lin_l[p][k] = expf(dbl * DB_TO_LN);
                st->ao_bin_lin_r[p][k] = expf(dbr * DB_TO_LN);
            }
        } else {
            for (int k = 0; k < ST_FFT_BINS; ++k) {
                st->ao_bin_lin_l[p][k] = 1.0f;
                st->ao_bin_lin_r[p][k] = 1.0f;
            }
        }
        for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
            st->mbc_a_att[p][g] = time_coeff(dt_hop, pt->mbc_groups[g].attack_s);
            st->mbc_a_rel[p][g] = time_coeff(dt_hop, pt->mbc_groups[g].release_s);
        }
    }
}

static void reset_dsp_state(SpeakerTuneInstance *st) {
    memset(st->in_fifo_l, 0, sizeof(st->in_fifo_l));
    memset(st->in_fifo_r, 0, sizeof(st->in_fifo_r));
    st->in_pos = ST_FFT_HOP;

    memset(st->ola_l, 0, sizeof(st->ola_l));
    memset(st->ola_r, 0, sizeof(st->ola_r));

    /* Pre-fill 512 zeros so causal I/O stays aligned across 1024-sample WOLA delay */
    memset(st->out_ring_l, 0, sizeof(st->out_ring_l));
    memset(st->out_ring_r, 0, sizeof(st->out_ring_r));
    st->out_head = 0;
    st->out_tail = ST_FFT_HOP;
    st->out_count = ST_FFT_HOP;

    st->vl_env_db = -30.0f;
    st->vl_gain_db = 0.0f;
    memset(st->vl_contour_db, 0, sizeof(st->vl_contour_db));
    memset(st->ieq_env_db, 0, sizeof(st->ieq_env_db));
    memset(st->ieq_gain_db, 0, sizeof(st->ieq_gain_db));
    memset(st->ieq_rel_est, 0, sizeof(st->ieq_rel_est));
    st->ieq_init = 0;
    st->de_prob = 0.0f;
    memset(st->mbc_gain_db, 0, sizeof(st->mbc_gain_db));
    memset(st->reg_gr_db, 0, sizeof(st->reg_gr_db));
    st->lim_gain = 1.0f;
    st->fdn_pos = 0;
    st->fdn_active = 0;
    memset(st->fdn_buf, 0, sizeof(st->fdn_buf));
}

typedef struct {
    int p_idx;
    int vl_en;
    float vl_amount;
    float vl_target_db;
    int ieq_en;
    float ieq_amount;
    int ieq_curve_idx;
    int de_en;
    float de_amount;
    int surr_en;
    float surr_boost_db;
    int reg_en;
    int hw_offload;
    int ao_en;
    int mbc_en;
    float volmax_boost_db;
} EffectiveConfig;

static EffectiveConfig resolve_config(const SpeakerTuneInstance *st) {
    int p_idx = 1; /* default: movie */
    if (st->port_profile) {
        float raw = *st->port_profile;
        if (isfinite(raw)) {
            int iv = (int)lrintf(raw);
            if (iv < 0) {
                iv = 0;
            } else if (iv >= ST_NUM_PROFILES) {
                iv = ST_NUM_PROFILES - 1;
            }
            p_idx = iv;
        }
    }
    const SpeakerTuneProfile *p = &st->cal.profiles[p_idx];
    int hw_offload = 0;
    if (st->port_hw_offload && isfinite(*st->port_hw_offload)) {
        hw_offload = ((int)lrintf(*st->port_hw_offload) > 0) ? 1 : 0;
    }

    int ieq_idx = p->ieq_curve_idx;
    if (ieq_idx < 0 || ieq_idx >= st->cal.ieq_count) {
        ieq_idx = 0;
    }

    EffectiveConfig cfg = {
        .p_idx = p_idx,
        .vl_en = p->vl_enable,
        .vl_amount = p->vl_amount,
        .vl_target_db = p->vl_target_db,
        .ieq_en = (p->ieq_enable && st->cal.ieq_count > 0),
        .ieq_amount = p->ieq_amount,
        .ieq_curve_idx = ieq_idx,
        .de_en = p->de_enable,
        .de_amount = p->de_amount,
        .surr_en = p->surr_enable,
        .surr_boost_db = p->surr_boost_db,
        .reg_en = (!hw_offload && p->reg_enable),
        .hw_offload = hw_offload,
        .ao_en = (!hw_offload && p->ao_enable),
        .mbc_en = (!hw_offload && p->mbc_enable && p->mbc_group_count > 0),
        .volmax_boost_db = p->volmax_boost_db,
    };

    if (st->port_vl_ovr && isfinite(*st->port_vl_ovr)) {
        int ov = (int)lrintf(*st->port_vl_ovr);
        if (ov == 0) {
            cfg.vl_en = 0;
        } else if (ov > 0) {
            cfg.vl_en = 1;
            if (cfg.vl_amount <= 0.0f) {
                cfg.vl_amount = 5.0f;
            }
        }
    }
    if (st->port_virt_ovr && isfinite(*st->port_virt_ovr)) {
        int ov = (int)lrintf(*st->port_virt_ovr);
        if (ov == 0) {
            cfg.surr_en = 0;
        } else if (ov > 0) {
            cfg.surr_en = 1;
        }
    }
    if (st->port_reg_ovr && isfinite(*st->port_reg_ovr)) {
        int ov = (int)lrintf(*st->port_reg_ovr);
        if (ov == 0) {
            cfg.reg_en = 0;
        } else if (ov > 0) {
            cfg.reg_en = 1;
        }
    }
    return cfg;
}

static void process_stft_hop(SpeakerTuneInstance *st, const EffectiveConfig *cfg) {
    const SpeakerTuneProfile *prof = &st->cal.profiles[cfg->p_idx];

    /* 1. Pack windowed stereo frame into one 1024-pt complex FFT */
    for (int n = 0; n < ST_FFT_SIZE; ++n) {
        st->fft_buf[n].re = g_window[n] * st->in_fifo_l[n];
        st->fft_buf[n].im = g_window[n] * st->in_fifo_r[n];
    }
    fft_radix2(st->fft_buf, 0);

    /* Unpack symmetric L/R spectra into interleaved StereoSpec (zero 4K aliasing) */
    for (int k = 0; k < ST_FFT_BINS; ++k) {
        int km = (k == 0) ? 0 : (ST_FFT_SIZE - k);
        Cplx xk = st->fft_buf[k];
        Cplx xm = st->fft_buf[km];
        st->spec[k].l.re = 0.5f * (xk.re + xm.re);
        st->spec[k].l.im = 0.5f * (xk.im - xm.im);
        st->spec[k].r.re = 0.5f * (xk.im + xm.im);
        st->spec[k].r.im = 0.5f * (xm.re - xk.re);
    }

    /* 2. Accumulate Parseval outer-ear RMS power + 20-band Mid/Side/Total energy */
    const float inv_n2 = 1.0f / ((float)ST_FFT_SIZE * (float)ST_FFT_SIZE);
    double p_ear_sum = 0.0;
    float e_mid[ST_NUM_BAND20];
    float e_side[ST_NUM_BAND20];
    float e_tot[ST_NUM_BAND20];
    memset(e_mid, 0, sizeof(e_mid));
    memset(e_side, 0, sizeof(e_side));
    memset(e_tot, 0, sizeof(e_tot));

    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
        Cplx lk = st->spec[k].l;
        Cplx rk = st->spec[k].r;
        float pl = lk.re * lk.re + lk.im * lk.im;
        float pr = rk.re * rk.re + rk.im * rk.im;
        p_ear_sum += (double)ST_BIN_EAR_WT2[k] * (double)(w_bin * (pl + pr));

        float mr = 0.5f * (lk.re + rk.re);
        float mi = 0.5f * (lk.im + rk.im);
        float sr = 0.5f * (lk.re - rk.re);
        float si = 0.5f * (lk.im - rk.im);
        int b = ST_BIN_TO_BAND20[k];
        e_mid[b] += w_bin * (mr * mr + mi * mi);
        e_side[b] += w_bin * (sr * sr + si * si);
        e_tot[b] += w_bin * (pl + pr);
    }

    float p_ear = (float)(p_ear_sum * (double)inv_n2);
    float l_in_db = LN_TO_DB10 * logf(p_ear + EPS_PWR);
    int gate_open = (l_in_db >= NOISE_GATE_DB);

    /* 3a. Stage 1: Volume Leveler + 20-band ISO-226 Dynamic Equal-Loudness Contour */
    float vl_dc_lin = 1.0f;
    float vl_band_lin[ST_NUM_BAND20];
    if (cfg->vl_en && cfg->vl_amount > 0.0f) {
        if (gate_open) {
            float alpha = (l_in_db > st->vl_env_db) ? st->a_vl_att : st->a_vl_rel;
            st->vl_env_db += alpha * (l_in_db - st->vl_env_db);
            float tgt_gain = (cfg->vl_amount / 10.0f) * (cfg->vl_target_db - st->vl_env_db);
            tgt_gain = clampf(tgt_gain, -6.0f, 10.0f);
            st->vl_gain_db += alpha * (tgt_gain - st->vl_gain_db);

            float rem_delta = clampf((st->vl_env_db + st->vl_gain_db) - cfg->vl_target_db,
                                     -25.0f, 12.0f);
            float raw_eq[ST_NUM_BAND20];
            float sum_eq = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                raw_eq[b] = clampf(rem_delta * ST_VOL_EQ_SLOPE_20[b], -4.5f, 4.5f);
                sum_eq += raw_eq[b];
            }
            float mean_eq = sum_eq / (float)ST_NUM_BAND20;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float tgt_eq = raw_eq[b] - mean_eq;
                float eq_alpha = (fabsf(tgt_eq) > fabsf(st->vl_contour_db[b]))
                                     ? ST_VOL_ALPHA_FAST_20[b]
                                     : ST_VOL_ALPHA_SLOW_20[b];
                st->vl_contour_db[b] += eq_alpha * (tgt_eq - st->vl_contour_db[b]);
            }
        } else {
            st->vl_gain_db += st->a_vl_gate_rel * (0.0f - st->vl_gain_db);
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                st->vl_contour_db[b] += ST_VOL_ALPHA_SLOW_20[b] * (0.0f - st->vl_contour_db[b]);
            }
        }
        vl_dc_lin = expf(st->vl_gain_db * DB_TO_LN);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            vl_band_lin[b] = expf((st->vl_gain_db + st->vl_contour_db[b]) * DB_TO_LN);
        }
    } else {
        st->vl_gain_db += st->a_vl_gate_rel * (0.0f - st->vl_gain_db);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            st->vl_contour_db[b] += ST_VOL_ALPHA_SLOW_20[b] * (0.0f - st->vl_contour_db[b]);
            vl_band_lin[b] = 1.0f;
        }
    }

    /* 3b. Stage 2: Intelligent EQ 20-band gain */
    float ieq_lin[ST_NUM_BAND20];
    if (cfg->ieq_en && cfg->ieq_amount > 0.0f) {
        if (gate_open) {
            float cur_db[ST_NUM_BAND20];
            float max_env = -120.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float psd = e_tot[b] * g_band_inv_bins[b] * inv_n2;
                cur_db[b] = LN_TO_DB10 * logf(psd + EPS_PWR);
                if (!st->ieq_init) {
                    st->ieq_env_db[b] = cur_db[b];
                } else {
                    st->ieq_env_db[b] += st->a_ieq_env * (cur_db[b] - st->ieq_env_db[b]);
                }
                if (st->ieq_env_db[b] > max_env) {
                    max_env = st->ieq_env_db[b];
                }
            }
            st->ieq_init = 1;

            const float active_floor = fmaxf(max_env - 36.0f, NOISE_GATE_DB - 15.0f);
            int active[ST_NUM_BAND20];
            int active_count = 0;
            float sum_cur = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                active[b] = (st->ieq_env_db[b] >= active_floor);
                if (active[b]) {
                    sum_cur += st->ieq_env_db[b];
                    active_count++;
                }
            }

            if (active_count > 0) {
                float mean_env = sum_cur / (float)active_count;
                float raw_corr[ST_NUM_BAND20];
                float sum_corr = 0.0f;
                const float amt_scale = cfg->ieq_amount / 16.0f;
                const float *target = st->cal.ieq_curves[cfg->ieq_curve_idx];
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    if (active[b]) {
                        float rel = st->ieq_env_db[b] - mean_env;
                        st->ieq_rel_est[b] = rel;
                        float g_db = clampf(amt_scale * (target[b] - rel), -6.0f, 6.0f);
                        raw_corr[b] = g_db;
                        sum_corr += g_db;
                    } else {
                        st->ieq_rel_est[b] = 0.0f;
                        raw_corr[b] = 0.0f;
                    }
                }
                float mean_corr = sum_corr / (float)active_count;
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    float tgt = active[b] ? clampf(raw_corr[b] - mean_corr, -6.0f, 6.0f) : 0.0f;
                    st->ieq_gain_db[b] += st->a_ieq_gain * (tgt - st->ieq_gain_db[b]);
                }
            } else {
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    st->ieq_gain_db[b] += st->a_ieq_gain * (0.0f - st->ieq_gain_db[b]);
                }
            }
        } else {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                st->ieq_gain_db[b] += st->a_ieq_gain * (0.0f - st->ieq_gain_db[b]);
            }
        }
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            ieq_lin[b] = expf(st->ieq_gain_db[b] * DB_TO_LN);
        }
    } else {
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            st->ieq_gain_db[b] = 0.0f;
            ieq_lin[b] = 1.0f;
        }
    }

    /* 3c. Stage 3: Speech-gated Dialog Enhancer */
    float de_lin[ST_NUM_BAND20];
    if (cfg->de_en && cfg->de_amount > 0.0f) {
        if (gate_open) {
            float e_mid_sp = 0.0f;
            float e_side_sp = 0.0f;
            float e_mid_tot = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                e_mid_sp += ST_DE_WT_20[b] * e_mid[b];
                e_side_sp += ST_DE_WT_20[b] * e_side[b];
                e_mid_tot += e_mid[b];
            }
            float ratio = e_mid_sp / (e_mid_tot + EPS_PWR);
            float coh = e_mid_sp / (e_mid_sp + e_side_sp + EPS_PWR);
            float p_raw = clampf((ratio - 0.14f) / 0.22f, 0.0f, 1.0f) *
                          clampf((coh - 0.40f) / 0.40f, 0.0f, 1.0f);
            float a_de = (p_raw > st->de_prob) ? st->a_de_att : st->a_de_rel;
            st->de_prob += a_de * (p_raw - st->de_prob);
        } else {
            st->de_prob += st->a_de_rel * (0.0f - st->de_prob);
        }
        const float peak_db = st->de_prob * (cfg->de_amount / 16.0f) * 6.4f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float boost_db = peak_db * (ST_DE_WT_20[b] / ST_DE_WT_MAX);
            de_lin[b] = expf(boost_db * DB_TO_LN);
        }
    } else {
        st->de_prob += st->a_de_rel * (0.0f - st->de_prob);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            de_lin[b] = 1.0f;
        }
    }

    /* 3d. Apply VL + IEQ + DE(mid-only) + Stage 4 Surround Virtualizer + 4-Ch FDN (+ SW AO) */
    const float surr_lin = (cfg->surr_boost_db > 0.1f)
                               ? expf(cfg->surr_boost_db * DB_TO_LN)
                               : 1.25f;
    const float wet = (cfg->surr_boost_db > 0.1f) ? 0.22f : 0.12f;

    if (!cfg->surr_en && st->fdn_active) {
        memset(st->fdn_buf, 0, sizeof(st->fdn_buf));
        st->fdn_pos = 0;
        st->fdn_active = 0;
    }

    const Cplx (*restrict r0)[4] = NULL;
    const Cplx (*restrict r1)[4] = NULL;
    const Cplx (*restrict r2)[4] = NULL;
    const Cplx (*restrict r3)[4] = NULL;
    Cplx (*restrict w_slot)[4] = NULL;
    if (cfg->surr_en) {
        st->fdn_active = 1;
        int wp = st->fdn_pos;
        r0 = st->fdn_buf[(wp - ST_FDN_DELAY_HOPS[0]) & 7];
        r1 = st->fdn_buf[(wp - ST_FDN_DELAY_HOPS[1]) & 7];
        r2 = st->fdn_buf[(wp - ST_FDN_DELAY_HOPS[2]) & 7];
        r3 = st->fdn_buf[(wp - ST_FDN_DELAY_HOPS[3]) & 7];
        w_slot = st->fdn_buf[wp];
    }

    const float *restrict ao_l = st->ao_bin_lin_l[cfg->p_idx];
    const float *restrict ao_r = st->ao_bin_lin_r[cfg->p_idx];

    /* DC bin k=0: apply only broadband Leveler gain (+ SW AO if enabled), keep purely real */
    float dc_ao_l = cfg->ao_en ? ao_l[0] : 1.0f;
    float dc_ao_r = cfg->ao_en ? ao_r[0] : 1.0f;
    st->spec[0].l.re *= vl_dc_lin * dc_ao_l;
    st->spec[0].l.im = 0.0f;
    st->spec[0].r.re *= vl_dc_lin * dc_ao_r;
    st->spec[0].r.im = 0.0f;

    for (int k = 1; k < ST_FFT_BINS; ++k) {
        int b = ST_BIN_TO_BAND20[k];
        float g_eq = vl_band_lin[b] * ieq_lin[b];
        float g_de = de_lin[b];

        Cplx lk = st->spec[k].l;
        Cplx rk = st->spec[k].r;
        float mr = 0.5f * (lk.re + rk.re) * g_eq * g_de;
        float mi = 0.5f * (lk.im + rk.im) * g_eq * g_de;
        float sr_in = 0.5f * (lk.re - rk.re) * g_eq;
        float si_in = 0.5f * (lk.im - rk.im) * g_eq;
        float sr = sr_in;
        float si = si_in;

        float amb_lr = 0.0f;
        float amb_li = 0.0f;
        float amb_rr = 0.0f;
        float amb_ri = 0.0f;
        if (cfg->surr_en) {
            int q = ST_BIN_TO_QMF77[k];
            float g_side = 1.0f + (surr_lin - 1.0f) * ST_VIRT_XTC_WT[q];
            if (k < ST_FFT_BINS - 1) {
                float pr = ST_VIRT_PHASE_RE[q];
                float pi = ST_VIRT_PHASE_IM[q];
                float nsr = g_side * (sr * pr - si * pi);
                float nsi = g_side * (sr * pi + si * pr);
                sr = nsr;
                si = nsi;

                Cplx d0 = r0[k][0];
                Cplx d1 = r1[k][1];
                Cplx d2 = r2[k][2];
                Cplx d3 = r3[k][3];
                float z0r = d0.re * ST_FDN_G_RE[0][q] - d0.im * ST_FDN_G_IM[0][q];
                float z0i = d0.re * ST_FDN_G_IM[0][q] + d0.im * ST_FDN_G_RE[0][q];
                float z1r = d1.re * ST_FDN_G_RE[1][q] - d1.im * ST_FDN_G_IM[1][q];
                float z1i = d1.re * ST_FDN_G_IM[1][q] + d1.im * ST_FDN_G_RE[1][q];
                float z2r = d2.re * ST_FDN_G_RE[2][q] - d2.im * ST_FDN_G_IM[2][q];
                float z2i = d2.re * ST_FDN_G_IM[2][q] + d2.im * ST_FDN_G_RE[2][q];
                float z3r = d3.re * ST_FDN_G_RE[3][q] - d3.im * ST_FDN_G_IM[3][q];
                float z3i = d3.re * ST_FDN_G_IM[3][q] + d3.im * ST_FDN_G_RE[3][q];

                float ew = 0.5f * ST_VIRT_EARLY_WT[q];
                float inj_r = sr_in * ew;
                float inj_i = si_in * ew;

                w_slot[k][0].re = ST_FDN_MAT[0][0] * z0r + ST_FDN_MAT[0][1] * z1r +
                                  ST_FDN_MAT[0][2] * z2r + ST_FDN_MAT[0][3] * z3r + inj_r;
                w_slot[k][0].im = ST_FDN_MAT[0][0] * z0i + ST_FDN_MAT[0][1] * z1i +
                                  ST_FDN_MAT[0][2] * z2i + ST_FDN_MAT[0][3] * z3i + inj_i;
                w_slot[k][1].re = ST_FDN_MAT[1][0] * z0r + ST_FDN_MAT[1][1] * z1r +
                                  ST_FDN_MAT[1][2] * z2r + ST_FDN_MAT[1][3] * z3r - inj_r;
                w_slot[k][1].im = ST_FDN_MAT[1][0] * z0i + ST_FDN_MAT[1][1] * z1i +
                                  ST_FDN_MAT[1][2] * z2i + ST_FDN_MAT[1][3] * z3i - inj_i;
                w_slot[k][2].re = ST_FDN_MAT[2][0] * z0r + ST_FDN_MAT[2][1] * z1r +
                                  ST_FDN_MAT[2][2] * z2r + ST_FDN_MAT[2][3] * z3r - inj_i;
                w_slot[k][2].im = ST_FDN_MAT[2][0] * z0i + ST_FDN_MAT[2][1] * z1i +
                                  ST_FDN_MAT[2][2] * z2i + ST_FDN_MAT[2][3] * z3i + inj_r;
                w_slot[k][3].re = ST_FDN_MAT[3][0] * z0r + ST_FDN_MAT[3][1] * z1r +
                                  ST_FDN_MAT[3][2] * z2r + ST_FDN_MAT[3][3] * z3r + inj_i;
                w_slot[k][3].im = ST_FDN_MAT[3][0] * z0i + ST_FDN_MAT[3][1] * z1i +
                                  ST_FDN_MAT[3][2] * z2i + ST_FDN_MAT[3][3] * z3i - inj_r;

                float hw = 0.5f * wet;
                amb_lr = hw * (z0r + z1r);
                amb_li = hw * (z0i + z1i);
                amb_rr = hw * (z2r + z3r);
                amb_ri = hw * (z2i + z3i);
            } else {
                sr *= g_side;
                si = 0.0f;
            }
        }

        float gl = cfg->ao_en ? ao_l[k] : 1.0f;
        float gr = cfg->ao_en ? ao_r[k] : 1.0f;
        st->spec[k].l.re = (mr + sr + amb_lr) * gl;
        st->spec[k].l.im = (mi + si + amb_li) * gl;
        st->spec[k].r.re = (mr - sr + amb_rr) * gr;
        st->spec[k].r.im = (mi - si + amb_ri) * gr;
    }
    if (cfg->surr_en) {
        st->fdn_pos = (st->fdn_pos + 1) & 7;
    }

    /* Ensure Nyquist bin stays purely real */
    st->spec[ST_FFT_BINS - 1].l.im = 0.0f;
    st->spec[ST_FFT_BINS - 1].r.im = 0.0f;

    /* 3e. Full Software Stage (when Hardware Offload == 0): XML MBC + VolMax Boost */
    if (!cfg->hw_offload) {
        if (cfg->mbc_en) {
            int gc = prof->mbc_group_count;
            int band_to_grp[ST_NUM_BAND20];
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                int chosen = gc - 1;
                for (int g = 0; g < gc; ++g) {
                    if (b < prof->mbc_groups[g].xover_band_idx) {
                        chosen = g;
                        break;
                    }
                }
                band_to_grp[b] = chosen;
            }

            float grp_el[ST_MAX_MBC_GROUPS];
            float grp_er[ST_MAX_MBC_GROUPS];
            memset(grp_el, 0, sizeof(grp_el));
            memset(grp_er, 0, sizeof(grp_er));
            for (int k = 1; k < ST_FFT_BINS; ++k) {
                float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
                Cplx lk = st->spec[k].l;
                Cplx rk = st->spec[k].r;
                int g = band_to_grp[ST_BIN_TO_BAND20[k]];
                grp_el[g] += w_bin * (lk.re * lk.re + lk.im * lk.im);
                grp_er[g] += w_bin * (rk.re * rk.re + rk.im * rk.im);
            }

            float mbc_lin[ST_MAX_MBC_GROUPS];
            const float volmax_lin = expf(cfg->volmax_boost_db * DB_TO_LN);
            for (int g = 0; g < gc; ++g) {
                const SpeakerTuneMbcGroup *mg = &prof->mbc_groups[g];
                float p_pk = fmaxf(grp_el[g], grp_er[g]) * (2.0f * inv_n2);
                float lvl_db = LN_TO_DB10 * logf(p_pk + EPS_PWR);
                float ratio = fmaxf(1.0f, mg->ratio);
                float slope = 1.0f - (1.0f / ratio);
                float knee = 6.0f;
                float half_k = 0.5f * knee;
                float gr_tgt = 0.0f;
                if (lvl_db <= mg->threshold_db - half_k) {
                    gr_tgt = 0.0f;
                } else if (lvl_db >= mg->threshold_db + half_k) {
                    gr_tgt = slope * (mg->threshold_db - lvl_db);
                } else {
                    float d = lvl_db - (mg->threshold_db - half_k);
                    gr_tgt = -slope * (d * d) / (2.0f * knee);
                }
                float alpha = (gr_tgt < st->mbc_gain_db[g])
                                  ? st->mbc_a_att[cfg->p_idx][g]
                                  : st->mbc_a_rel[cfg->p_idx][g];
                st->mbc_gain_db[g] += alpha * (gr_tgt - st->mbc_gain_db[g]);
                mbc_lin[g] = expf((st->mbc_gain_db[g] + mg->makeup_db) * DB_TO_LN) * volmax_lin;
            }

            st->spec[0].l.re *= mbc_lin[band_to_grp[0]];
            st->spec[0].r.re *= mbc_lin[band_to_grp[0]];
            for (int k = 1; k < ST_FFT_BINS; ++k) {
                float gm = mbc_lin[band_to_grp[ST_BIN_TO_BAND20[k]]];
                st->spec[k].l.re *= gm;
                st->spec[k].l.im *= gm;
                st->spec[k].r.re *= gm;
                st->spec[k].r.im *= gm;
            }
        } else {
            for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
                st->mbc_gain_db[g] = 0.0f;
            }
            if (fabsf(cfg->volmax_boost_db) > 1e-3f) {
                float volmax_lin = expf(cfg->volmax_boost_db * DB_TO_LN);
                st->spec[0].l.re *= volmax_lin;
                st->spec[0].r.re *= volmax_lin;
                for (int k = 1; k < ST_FFT_BINS; ++k) {
                    st->spec[k].l.re *= volmax_lin;
                    st->spec[k].l.im *= volmax_lin;
                    st->spec[k].r.re *= volmax_lin;
                    st->spec[k].r.im *= volmax_lin;
                }
            }
        }
    } else {
        for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
            st->mbc_gain_db[g] = 0.0f;
        }
    }

    /* 3f. Stage 5: 20-Band Multiband Regulator (C1 soft-knee + XML timbre preservation) */
    if (cfg->reg_en) {
        float e_rl[ST_NUM_BAND20];
        float e_rr[ST_NUM_BAND20];
        memset(e_rl, 0, sizeof(e_rl));
        memset(e_rr, 0, sizeof(e_rr));
        for (int k = 1; k < ST_FFT_BINS; ++k) {
            float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
            Cplx lk = st->spec[k].l;
            Cplx rk = st->spec[k].r;
            int b = ST_BIN_TO_BAND20[k];
            e_rl[b] += w_bin * (lk.re * lk.re + lk.im * lk.im);
            e_rr[b] += w_bin * (rk.re * rk.re + rk.im * rk.im);
        }

        const float slope = clampf(prof->reg_slope, 0.0f, 1.0f);
        const float timbre = clampf(prof->reg_timbre_pres, 0.0f, 1.0f);
        float gr_raw[ST_NUM_BAND20];
        float gr_min_coupled = 0.0f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float l_db_l = LN_TO_DB10 * logf(e_rl[b] * (2.0f * inv_n2) + EPS_PWR);
            float l_db_r = LN_TO_DB10 * logf(e_rr[b] * (2.0f * inv_n2) + EPS_PWR);
            if (cfg->hw_offload) {
                /* Predict speaker excitation downstream of hardware EQIIR(AO) + VolMax */
                float ao_l_off = prof->ao_enable ? prof->ao_db_l[b] : 0.0f;
                float ao_r_off = prof->ao_enable ? prof->ao_db_r[b] : 0.0f;
                l_db_l += ao_l_off + cfg->volmax_boost_db;
                l_db_r += ao_r_off + cfg->volmax_boost_db;
            }
            float l_spk = fmaxf(l_db_l, l_db_r);
            float th_hi = prof->reg_th_high_db[b];
            float th_lo = fminf(th_hi, prof->reg_th_low_db[b] + prof->reg_relaxation_db);
            float knee = th_hi - th_lo;
            float gr = 0.0f;
            if (knee < 1e-3f) {
                gr = (l_spk > th_hi) ? (slope * (th_hi - l_spk)) : 0.0f;
            } else if (l_spk <= th_lo) {
                gr = 0.0f;
            } else if (l_spk >= th_hi + knee) {
                gr = slope * (th_hi - l_spk);
            } else {
                float d = l_spk - th_lo;
                gr = -slope * (d * d) / (4.0f * knee);
            }
            gr_raw[b] = gr;
            if (!prof->reg_isolated[b] && gr < gr_min_coupled) {
                gr_min_coupled = gr;
            }
        }

        float reg_lin[ST_NUM_BAND20];
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float gr_tgt = prof->reg_isolated[b]
                               ? gr_raw[b]
                               : fminf(gr_raw[b], timbre * gr_min_coupled);
            float alpha = (gr_tgt < st->reg_gr_db[b]) ? st->a_reg_att : st->a_reg_rel;
            st->reg_gr_db[b] = clampf(st->reg_gr_db[b] + alpha * (gr_tgt - st->reg_gr_db[b]),
                                      -48.0f, 0.0f);
            reg_lin[b] = expf(st->reg_gr_db[b] * DB_TO_LN);
        }

        st->spec[0].l.re *= reg_lin[0];
        st->spec[0].r.re *= reg_lin[0];
        for (int k = 1; k < ST_FFT_BINS; ++k) {
            float g = reg_lin[ST_BIN_TO_BAND20[k]];
            st->spec[k].l.re *= g;
            st->spec[k].l.im *= g;
            st->spec[k].r.re *= g;
            st->spec[k].r.im *= g;
        }
    } else {
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            st->reg_gr_db[b] += st->a_reg_rel * (0.0f - st->reg_gr_db[b]);
        }
    }

    /* 4. Inverse pack & IFFT */
    st->fft_buf[0].re = st->spec[0].l.re;
    st->fft_buf[0].im = st->spec[0].r.re;
    st->fft_buf[ST_FFT_HOP].re = st->spec[ST_FFT_HOP].l.re;
    st->fft_buf[ST_FFT_HOP].im = st->spec[ST_FFT_HOP].r.re;
    for (int k = 1; k < ST_FFT_HOP; ++k) {
        Cplx yl = st->spec[k].l;
        Cplx yr = st->spec[k].r;
        st->fft_buf[k].re = yl.re - yr.im;
        st->fft_buf[k].im = yl.im + yr.re;
        st->fft_buf[ST_FFT_SIZE - k].re = yl.re + yr.im;
        st->fft_buf[ST_FFT_SIZE - k].im = -yl.im + yr.re;
    }
    fft_radix2(st->fft_buf, 1);

    /* 5. Synthesis window + OLA emit first half (512 samples) & save second half */
    for (int n = 0; n < ST_FFT_HOP; ++n) {
        float y0l = st->ola_l[n] + g_window[n] * st->fft_buf[n].re;
        float y0r = st->ola_r[n] + g_window[n] * st->fft_buf[n].im;

        st->out_ring_l[st->out_tail] = y0l;
        st->out_ring_r[st->out_tail] = y0r;
        st->out_tail = (st->out_tail + 1) & RING_MASK;
        st->out_count++;

        st->ola_l[n] = g_window[n + ST_FFT_HOP] * st->fft_buf[n + ST_FFT_HOP].re;
        st->ola_r[n] = g_window[n + ST_FFT_HOP] * st->fft_buf[n + ST_FFT_HOP].im;
    }

    /* Slide second half of input FIFO to first half */
    memmove(st->in_fifo_l, st->in_fifo_l + ST_FFT_HOP, ST_FFT_HOP * sizeof(float));
    memmove(st->in_fifo_r, st->in_fifo_r + ST_FFT_HOP, ST_FFT_HOP * sizeof(float));
    st->in_pos = ST_FFT_HOP;
}

/* ---------- LADSPA callbacks ---------- */

static const DescriptorRole g_roles[NUM_DESCRIPTORS] = {
    { "internal_speaker", "SPEAKER_TUNE_SPEAKER_XML" },
    { "headphone", "SPEAKER_TUNE_HEADPHONE_XML" },
    { NULL, "SPEAKER_TUNE_XML" },
};

static LADSPA_Handle st_instantiate(const LADSPA_Descriptor *descriptor,
                                       unsigned long sample_rate) {
    init_shared_dsp_tables();

    SpeakerTuneInstance *st = (SpeakerTuneInstance *)calloc(1, sizeof(SpeakerTuneInstance));
    if (!st) {
        return NULL;
    }
    float fs = (sample_rate > 0) ? (float)sample_rate : ST_FS_HZ;
    st->sample_rate = fs;
    float dt_hop = (float)ST_FFT_HOP / fs;
    float dt_smp = 1.0f / fs;

    st->a_vl_att = time_coeff(dt_hop, 0.250f);
    st->a_vl_rel = time_coeff(dt_hop, 0.800f);
    st->a_vl_gate_rel = time_coeff(dt_hop, 0.250f);
    st->a_ieq_env = time_coeff(dt_hop, 0.400f);
    st->a_ieq_gain = time_coeff(dt_hop, 0.200f);
    st->a_de_att = time_coeff(dt_hop, 0.080f);
    st->a_de_rel = time_coeff(dt_hop, 0.250f);
    st->a_reg_att = time_coeff(dt_hop, 0.005f);
    st->a_reg_rel = time_coeff(dt_hop, 0.120f);
    st->a_lim_rel = time_coeff(dt_smp, 0.030f);

    const DescriptorRole *role = descriptor ? (const DescriptorRole *)descriptor->ImplementationData : NULL;
    const char *endpoint = (role && role->endpoint) ? role->endpoint : getenv("SPEAKER_TUNE_ENDPOINT");
    if (!endpoint || !*endpoint) {
        endpoint = "internal_speaker";
    }
    const char *mode = getenv("SPEAKER_TUNE_MODE");
    if (!mode || !*mode) {
        mode = "normal";
    }

    const char *xml_path = (role && role->primary_env) ? getenv(role->primary_env) : NULL;
    if (!xml_path || !*xml_path) {
        xml_path = getenv("SPEAKER_TUNE_XML");
    }
    if (!xml_path || !*xml_path) {
        xml_path = DEFAULT_XML_PATH;
    }

    speaker_tune_xml_load(xml_path, endpoint, mode, &st->cal);
    precompute_calibration_tables(st);
    reset_dsp_state(st);
    st->was_bypass = 0;

    return (LADSPA_Handle)st;
}

static void st_connect_port(LADSPA_Handle instance,
                               unsigned long port,
                               LADSPA_Data *data_location) {
    SpeakerTuneInstance *st = (SpeakerTuneInstance *)instance;
    if (!st) {
        return;
    }
    switch (port) {
    case PORT_IN_L:
        st->in_l = data_location;
        break;
    case PORT_IN_R:
        st->in_r = data_location;
        break;
    case PORT_OUT_L:
        st->out_l = data_location;
        break;
    case PORT_OUT_R:
        st->out_r = data_location;
        break;
    case PORT_PROFILE:
        st->port_profile = data_location;
        break;
    case PORT_VL_OVR:
        st->port_vl_ovr = data_location;
        break;
    case PORT_VIRT_OVR:
        st->port_virt_ovr = data_location;
        break;
    case PORT_REG_OVR:
        st->port_reg_ovr = data_location;
        break;
    case PORT_HW_OFFLD:
        st->port_hw_offload = data_location;
        break;
    default:
        break;
    }
}

static void st_activate(LADSPA_Handle instance) {
    SpeakerTuneInstance *st = (SpeakerTuneInstance *)instance;
    if (!st) {
        return;
    }
    reset_dsp_state(st);
    st->was_bypass = 0;
}

static void st_run(LADSPA_Handle instance, unsigned long sample_count) {
    SpeakerTuneInstance *st = (SpeakerTuneInstance *)instance;
    if (!st || !st->in_l || !st->in_r || !st->out_l || !st->out_r || sample_count == 0) {
        return;
    }

    EffectiveConfig cfg = resolve_config(st);
    int all_off = (!cfg.vl_en && !cfg.ieq_en && !cfg.de_en && !cfg.surr_en && !cfg.reg_en &&
                   (cfg.hw_offload || (!cfg.ao_en && !cfg.mbc_en && fabsf(cfg.volmax_boost_db) < 1e-3f)));
    if (all_off) {
        if (st->out_l != st->in_l) {
            memcpy(st->out_l, st->in_l, sample_count * sizeof(LADSPA_Data));
        }
        if (st->out_r != st->in_r) {
            memcpy(st->out_r, st->in_r, sample_count * sizeof(LADSPA_Data));
        }
        st->was_bypass = 1;
        return;
    }

    if (st->was_bypass) {
        reset_dsp_state(st);
        st->was_bypass = 0;
    }

    for (unsigned long i = 0; i < sample_count; ++i) {
        float xl = isfinite(st->in_l[i]) ? st->in_l[i] : 0.0f;
        float xr = isfinite(st->in_r[i]) ? st->in_r[i] : 0.0f;

        st->in_fifo_l[st->in_pos] = xl;
        st->in_fifo_r[st->in_pos] = xr;
        st->in_pos++;

        if (st->in_pos == ST_FFT_SIZE) {
            process_stft_hop(st, &cfg);
        }

        float yl = 0.0f;
        float yr = 0.0f;
        if (st->out_count > 0) {
            yl = st->out_ring_l[st->out_head];
            yr = st->out_ring_r[st->out_head];
            st->out_head = (st->out_head + 1) & RING_MASK;
            st->out_count--;
        }

        /* Per-sample instant-attack / 30 ms release safety limiter + hard guard */
        float peak = fmaxf(fabsf(yl), fabsf(yr));
        float tgt_gain = (peak > LIMITER_CEIL) ? (LIMITER_CEIL / peak) : 1.0f;
        if (tgt_gain < st->lim_gain) {
            st->lim_gain = tgt_gain;
        } else {
            st->lim_gain += st->a_lim_rel * (tgt_gain - st->lim_gain);
        }

        yl = clampf(yl * st->lim_gain, -HARD_CEIL, HARD_CEIL);
        yr = clampf(yr * st->lim_gain, -HARD_CEIL, HARD_CEIL);
        st->out_l[i] = yl;
        st->out_r[i] = yr;
    }
}

static void st_cleanup(LADSPA_Handle instance) {
    free(instance);
}

/* ---------- Descriptor table ---------- */

static const LADSPA_PortDescriptor g_port_descriptors[NUM_PORTS] = {
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
    LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
};

static const char *const g_port_names[NUM_PORTS] = {
    "in_l",
    "in_r",
    "out_l",
    "out_r",
    "Profile",
    "Leveler Enable",
    "Virtualizer Enable",
    "Regulator Enable",
    "Hardware Offload",
};

static const LADSPA_PortRangeHint g_port_hints[NUM_PORTS] = {
    { 0, 0.0f, 0.0f },
    { 0, 0.0f, 0.0f },
    { 0, 0.0f, 0.0f },
    { 0, 0.0f, 0.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_1, 0.0f, 5.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_MINIMUM, -1.0f, 1.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_MINIMUM, -1.0f, 1.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_MINIMUM, -1.0f, 1.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_0, 0.0f, 1.0f },
};

#define DEFINE_ST_DESCRIPTOR(uid, lbl, nm, role_idx) \
    { \
        .UniqueID = (uid), \
        .Label = (lbl), \
        .Properties = LADSPA_PROPERTY_HARD_RT_CAPABLE, \
        .Name = (nm), \
        .Maker = "speaker-tune", \
        .Copyright = "MIT", \
        .PortCount = NUM_PORTS, \
        .PortDescriptors = g_port_descriptors, \
        .PortNames = g_port_names, \
        .PortRangeHints = g_port_hints, \
        .ImplementationData = (void *)&g_roles[(role_idx)], \
        .instantiate = st_instantiate, \
        .connect_port = st_connect_port, \
        .activate = st_activate, \
        .run = st_run, \
        .run_adding = NULL, \
        .set_run_adding_gain = NULL, \
        .deactivate = NULL, \
        .cleanup = st_cleanup, \
    }

static const LADSPA_Descriptor g_descriptors[NUM_DESCRIPTORS] = {
    DEFINE_ST_DESCRIPTOR(0x53505401UL, "speaker_tune_speaker", "Speaker Tune (Internal Speaker)", 0),
    DEFINE_ST_DESCRIPTOR(0x53505402UL, "speaker_tune_headphone", "Speaker Tune (Headphone)", 1),
    DEFINE_ST_DESCRIPTOR(0x53505403UL, "speaker_tune", "Speaker Tune (Generic)", 2),
};

const LADSPA_Descriptor *ladspa_descriptor(unsigned long index) {
    return (index < NUM_DESCRIPTORS) ? &g_descriptors[index] : NULL;
}
