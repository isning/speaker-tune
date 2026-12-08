/*
 * Universal Linux Speaker Tune LADSPA v1.1 Plugin
 *
 * Device-independent 48 kHz multi-stage psychoacoustic DSP engine parameterized at
 * instantiate() time from an external XML calibration file:
 *   1. ITU-R BS.1770-4 / EBU R128 Gated Volume Leveler + ISO 226 Volume-Linked Loudness
 *   2. Intelligent EQ (20-band smoothed adaptive spectral tilt)
 *   3. Dialog Enhancer (3-8 Hz syllabic modulation, SFM tonality & coherence gated)
 *   4. Surround Virtualizer (Tikhonov spherical-head XTC + 4-ch orthonormal FDN)
 *   5. Content-Adaptive Steering (mi-*-steering weights for dynamic content adaptation)
 *   6. Software Audio Optimizer + XML Multi-Band Compressor + VolMax (when Hardware Offload == 0)
 *   7. 20-Band Volume-Aware Multiband Regulator (C1 soft-knee + XML timbre preservation)
 *   8. Instant-attack / 30 ms-release safety limiter (-0.20 dBFS)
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

#define PORT_IN_L         0
#define PORT_IN_R         1
#define PORT_OUT_L        2
#define PORT_OUT_R        3
#define PORT_PROFILE      4
#define PORT_VL_OVR       5
#define PORT_VIRT_OVR     6
#define PORT_REG_OVR      7
#define PORT_HW_OFFLD     8
#define PORT_SYS_VOL_DB   9
#define PORT_LOUDNESS_OVR 10
#define NUM_PORTS         11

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
#define ISO226_REF_PHON 78.0f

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
static float g_band_inv_oct[ST_NUM_BAND20];
static float g_f20_log[ST_NUM_BAND20];
static float g_bin_kwt2[ST_FFT_BINS];
static float g_iso_af[ST_NUM_BAND20];
static float g_iso_lu[ST_NUM_BAND20];
static float g_iso_bf[ST_NUM_BAND20];
static float g_iso_ref_spl[ST_NUM_BAND20];

static inline float clampf(float x, float lo, float hi) {
    if (!isfinite(x)) {
        return lo;
    }
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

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
    return table[lo] + clampf(t, 0.0f, 1.0f) * (table[hi] - table[lo]);
}

static inline float iso226_spl(float ln_phon, float af, float lu, float bf) {
    float a_f = fmaxf(1e-12f, 4.47e-3f * (powf(10.0f, 0.025f * ln_phon) - 1.15f) + bf);
    return (10.0f / af) * log10f(a_f) - lu + 94.0f;
}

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
    /* ITU-R BS.1770-4 48 kHz K-weighting pre-filter + RLB high-pass squared magnitude */
    g_bin_kwt2[0] = 0.0f;
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float w = 2.0f * M_PI_F * (float)k / (float)ST_FFT_SIZE;
        float h1 = eval_biquad_mag2(w,
                                    1.53512485958697f, -2.69169618940638f, 1.19839281085285f,
                                    1.0f, -1.69065929318241f, 0.73248077421585f);
        float h2 = eval_biquad_mag2(w,
                                    1.0f, -2.0f, 1.0f,
                                    1.0f, -1.99004745483398f, 0.99007225036621f);
        g_bin_kwt2[k] = h1 * h2;
    }
    float oct_bw[ST_NUM_BAND20];
    memset(oct_bw, 0, sizeof(oct_bw));
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float wk = (k == ST_FFT_BINS - 1) ? 0.5f : 1.0f;
        oct_bw[ST_BIN_TO_BAND20[k]] += wk / (float)k;
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        g_band_inv_oct[b] = (oct_bw[b] > 1e-6f) ? (1.0f / oct_bw[b]) : 1.0f;
        g_f20_log[b] = logf(ST_F20_HZ[b]);
        float af = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_AF);
        float lu = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_LU);
        float tf = iso226_interp_table(ST_F20_HZ[b], ST_ISO226_TF);
        float bf = powf(0.4f * powf(10.0f, (tf + lu) * 0.1f - 9.0f), af);
        g_iso_af[b] = af;
        g_iso_lu[b] = lu;
        g_iso_bf[b] = bf;
        g_iso_ref_spl[b] = iso226_spl(ISO226_REF_PHON, af, lu, bf);
    }
    g_tables_init = 1;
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
    const LADSPA_Data *port_sys_vol_db;
    const LADSPA_Data *port_loudness_ovr;

    /* Loaded runtime XML calibration + precomputed AO & regularized XTC bin tables */
    SpeakerTuneCalibration cal;
    float ao_bin_lin_l[ST_NUM_PROFILES][ST_FFT_BINS];
    float ao_bin_lin_r[ST_NUM_PROFILES][ST_FFT_BINS];
    float xtc_s_re[ST_NUM_PROFILES][ST_FFT_BINS];
    float xtc_s_im[ST_NUM_PROFILES][ST_FFT_BINS];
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
    float vl_drc_db;
    float vl_mom_pwr;
    float vl_st_db;
    int vl_quiet_hops;
    int vl_init;
    float vl_contour_db[ST_NUM_BAND20];

    float loud_tgt_db[ST_NUM_BAND20];
    float loud_gain_db[ST_NUM_BAND20];
    float loud_last_vol_db;
    int loud_tgt_valid;

    float ieq_env_db[ST_NUM_BAND20];
    float ieq_gain_db[ST_NUM_BAND20];
    float ieq_rel_est[ST_NUM_BAND20];
    int ieq_init;

    float de_prob;
    float de_env_fast;
    float de_env_slow;
    float de_mod_db;
    float sp_psd[66];
    int de_env_init;

    float mi_prev_band_db[ST_NUM_BAND20];
    int mi_prev_init;
    float mi_w_voice;
    float mi_w_music;
    float mi_w_movie;

    float mbc_gain_db[ST_MAX_MBC_GROUPS];
    float reg_gr_db[ST_NUM_BAND20];

    /* Per-sample safety limiter state */
    float lim_gain;
    int was_bypass;

    /* Exponential smoothing coefficients computed for sample_rate */
    float a_vl_att;
    float a_vl_rel;
    float a_vl_gate_rel;
    float a_vl_mom;
    float a_vl_st;
    float a_loud;
    float a_ieq_env;
    float a_ieq_gain;
    float a_de_att;
    float a_de_rel;
    float a_de_fast;
    float a_de_slow;
    float a_de_mod;
    float a_sp_psd;
    float a_mi;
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

static void precompute_xtc_tables(SpeakerTuneInstance *st, int p, float df) {
    const SpeakerTuneProfile *pt = &st->cal.profiles[p];
    const float a = 0.0875f;
    const float c = 343.0f;
    const float theta = pt->virt_spk_angle_deg * (M_PI_F / 180.0f);
    const float dtau = (a / c) * (theta + sinf(theta));
    const float f_sh = c / (2.0f * M_PI_F * a);
    /* Narrower speaker angle => stronger acoustic crosstalk => stronger Side compensation */
    const float alpha_0 = clampf(0.96f - 0.72f * sinf(theta), 0.35f, 0.90f);
    /* Duplex-theory ITD->ILD transition frequency below half-wave anti-resonance */
    const float f_itd = clampf(0.25f / fmaxf(dtau, 1e-6f), 900.0f, 2400.0f);
    const float boost_norm = clampf(pt->surr_boost_db / 6.0f, 0.0f, 1.0f);
    const float angle_scale = alpha_0 / 0.835f;
    const float target_peak_db = (1.8f + 2.2f * boost_norm) * angle_scale;
    const float target_ild_db = (0.9f + 1.3f * boost_norm) * angle_scale;

    st->xtc_s_re[p][0] = 1.0f;
    st->xtc_s_im[p][0] = 0.0f;
    st->xtc_s_re[p][ST_FFT_BINS - 1] = 1.0f;
    st->xtc_s_im[p][ST_FFT_BINS - 1] = 0.0f;

    for (int k = 1; k < ST_FFT_BINS - 1; ++k) {
        float f = (float)k * df;
        float w_xtc = 0.0f;
        if (f > 180.0f && f < 9500.0f) {
            if (f < 380.0f) {
                w_xtc = 0.5f * (1.0f - cosf(M_PI_F * (f - 180.0f) / 200.0f));
            } else if (f <= 6000.0f) {
                w_xtc = 1.0f;
            } else {
                w_xtc = 0.5f * (1.0f + cosf(M_PI_F * (f - 6000.0f) / 3500.0f));
            }
        }
        if (w_xtc <= 0.0f) {
            st->xtc_s_re[p][k] = 1.0f;
            st->xtc_s_im[p][k] = 0.0f;
            continue;
        }
        float fn = f / f_sh;
        float alpha = alpha_0 * (1.0f + 0.55f * fn) / (1.0f + fn);
        float r_itd = f / f_itd;
        float r2 = r_itd * r_itd;
        float w_itd = 1.0f / (1.0f + r2 * r2);

        float phi = fminf(0.48f * M_PI_F, 2.0f * M_PI_F * f * dtau);
        float gr = alpha * cosf(phi);
        float gi = -alpha * sinf(phi);
        float lm_r = 1.0f + gr;
        float lm_i = gi;
        float ls_r = 1.0f - gr;
        float ls_i = -gi;

        float fn2 = f / 1500.0f;
        float beta_p = 0.35f + 0.25f * fn2 * fn2;
        float denom = ls_r * ls_r + ls_i * ls_i + beta_p;
        /* Direct regularized dipole L_M * conj(L_S) / (|L_S|^2 + beta): no division by H_M */
        float wr = (lm_r * ls_r + lm_i * ls_i) / denom;
        float wi = (lm_i * ls_r - lm_r * ls_i) / denom;
        float raw_ph = atan2f(wi, wr);
        float safe_ph = clampf(raw_ph * 0.38f * w_itd, -0.55f, 0.0f);

        float dipole_db = fmaxf(0.0f, 20.0f * log10f(fmaxf(hypotf(wr, wi), 1.0f)));
        float dipole_shape = fminf(1.0f, dipole_db / 5.0f);
        float gain_db = w_itd * (target_peak_db * (0.45f + 0.55f * dipole_shape)) +
                        (1.0f - w_itd) * target_ild_db;
        float g_lin = expf(gain_db * DB_TO_LN);
        float ws_r = g_lin * cosf(safe_ph);
        float ws_i = g_lin * sinf(safe_ph);

        st->xtc_s_re[p][k] = (1.0f - w_xtc) + w_xtc * ws_r;
        st->xtc_s_im[p][k] = w_xtc * ws_i;
    }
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
        precompute_xtc_tables(st, p, df);
        for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
            st->mbc_a_att[p][g] = time_coeff(dt_hop, pt->mbc_groups[g].attack_s);
            st->mbc_a_rel[p][g] = time_coeff(dt_hop, pt->mbc_groups[g].release_s);
        }
    }
}

static inline float soft_knee_gr_db(float lvl_db, float th_db, float raw_ratio, float knee_db) {
    float ratio = fmaxf(1.0f, raw_ratio);
    float slope = 1.0f - (1.0f / ratio);
    float half_k = 0.5f * knee_db;
    if (lvl_db <= th_db - half_k) {
        return 0.0f;
    }
    if (lvl_db >= th_db + half_k) {
        return slope * (th_db - lvl_db);
    }
    float d = lvl_db - (th_db - half_k);
    return -slope * (d * d) / (2.0f * knee_db);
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
    st->vl_drc_db = 0.0f;
    st->vl_mom_pwr = 1e-6f;
    st->vl_st_db = -30.0f;
    st->vl_quiet_hops = 0;
    st->vl_init = 0;
    memset(st->vl_contour_db, 0, sizeof(st->vl_contour_db));

    memset(st->loud_tgt_db, 0, sizeof(st->loud_tgt_db));
    memset(st->loud_gain_db, 0, sizeof(st->loud_gain_db));
    st->loud_last_vol_db = 1.0f;
    st->loud_tgt_valid = 0;

    memset(st->ieq_env_db, 0, sizeof(st->ieq_env_db));
    memset(st->ieq_gain_db, 0, sizeof(st->ieq_gain_db));
    memset(st->ieq_rel_est, 0, sizeof(st->ieq_rel_est));
    st->ieq_init = 0;

    st->de_prob = 0.0f;
    st->de_env_fast = -40.0f;
    st->de_env_slow = -40.0f;
    st->de_mod_db = 0.0f;
    memset(st->sp_psd, 0, sizeof(st->sp_psd));
    st->de_env_init = 0;

    memset(st->mi_prev_band_db, 0, sizeof(st->mi_prev_band_db));
    st->mi_prev_init = 0;
    st->mi_w_voice = 0.25f;
    st->mi_w_music = 0.45f;
    st->mi_w_movie = 0.30f;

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
    int vl_drc_en;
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
    int vol_fb_active;
    float sys_vol_db;
    int loudness_en;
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

    int vol_fb_active = (st->port_sys_vol_db && isfinite(*st->port_sys_vol_db) && *st->port_sys_vol_db <= 0.5f);
    float sys_vol_db = vol_fb_active ? clampf(*st->port_sys_vol_db, -96.0f, 0.0f) : 0.0f;
    int loudness_en = (p_idx != 0 && vol_fb_active && sys_vol_db < -1.0f) ? 1 : 0;

    int ieq_idx = p->ieq_curve_idx;
    if (ieq_idx < 0 || ieq_idx >= st->cal.ieq_count) {
        ieq_idx = 0;
    }

    EffectiveConfig cfg = {
        .p_idx = p_idx,
        .vl_en = p->vl_enable,
        .vl_drc_en = p->vl_drc_enable,
        .vl_amount = p->vl_amount,
        .vl_target_db = p->vl_target_db,
        .ieq_en = (p->ieq_enable && st->cal.ieq_count > 0),
        .ieq_amount = p->ieq_amount,
        .ieq_curve_idx = ieq_idx,
        .de_en = p->de_enable,
        .de_amount = p->de_amount,
        .surr_en = p->surr_enable,
        .surr_boost_db = p->surr_boost_db,
        .reg_en = ((!hw_offload || vol_fb_active) && p->reg_enable),
        .hw_offload = hw_offload,
        .ao_en = (!hw_offload && p->ao_enable),
        .mbc_en = ((!hw_offload || vol_fb_active) && p->mbc_enable && p->mbc_group_count > 0),
        .volmax_boost_db = p->volmax_boost_db,
        .vol_fb_active = vol_fb_active,
        .sys_vol_db = sys_vol_db,
        .loudness_en = loudness_en,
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
    if (st->port_loudness_ovr && isfinite(*st->port_loudness_ovr)) {
        int ov = (int)lrintf(*st->port_loudness_ovr);
        if (ov == 0 || p_idx == 0) {
            cfg.loudness_en = 0;
        } else if (ov > 0) {
            cfg.loudness_en = 1;
        }
    }
    if (p_idx == 0) {
        cfg.loudness_en = 0;
    }
    return cfg;
}

static void process_stft_hop(SpeakerTuneInstance *st, const EffectiveConfig *cfg) {
    const SpeakerTuneProfile *prof = &st->cal.profiles[cfg->p_idx];

    /* 0. Measure incoming hop peak before FFT windowing (crest factor for transient protection) */
    float frame_peak = 0.0f;
    for (int n = ST_FFT_HOP; n < ST_FFT_SIZE; ++n) {
        float al = fabsf(st->in_fifo_l[n]);
        float ar = fabsf(st->in_fifo_r[n]);
        if (al > frame_peak) {
            frame_peak = al;
        }
        if (ar > frame_peak) {
            frame_peak = ar;
        }
    }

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

    /* 2. Accumulate ITU-R BS.1770-4 K-weighted RMS power + 20-band Mid/Side/Total energy */
    const float inv_n2 = 1.0f / ((float)ST_FFT_SIZE * (float)ST_FFT_SIZE);
    double p_k_sum = 0.0;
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
        p_k_sum += (double)g_bin_kwt2[k] * (double)(w_bin * (pl + pr));

        float mr = 0.5f * (lk.re + rk.re);
        float mi = 0.5f * (lk.im + rk.im);
        float sr = 0.5f * (lk.re - rk.re);
        float si = 0.5f * (lk.im - rk.im);
        int b = ST_BIN_TO_BAND20[k];
        e_mid[b] += w_bin * (mr * mr + mi * mi);
        e_side[b] += w_bin * (sr * sr + si * si);
        e_tot[b] += w_bin * (pl + pr);
    }

    float p_k = (float)(p_k_sum * (double)inv_n2);
    float l_inst_db = LN_TO_DB10 * logf(p_k + EPS_PWR);
    float crest_db = 20.0f * log10f(frame_peak + 1e-6f) - l_inst_db;
    int gate_open = (l_inst_db >= NOISE_GATE_DB);

    const int any_mi = (prof->mi_de_steering || prof->mi_vl_steering ||
                        prof->mi_ieq_steering || prof->mi_surr_comp_steering ||
                        prof->mi_virt_steering);

    /* 2b. Shared speech features: speech ratio, coherence, 80ms-PSD SFM tonality & 3-8 Hz syllabic mod */
    float p_speech_raw = 0.0f;
    if ((cfg->de_en || any_mi) && gate_open) {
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

        /* Spectral Flatness over speech band (bins 7..72: ~328..3375 Hz) */
        float sp_sum_p = 0.0f;
        float sp_sum_log_p = 0.0f;
        float sp_inst_sum = 0.0f;
        for (int k = 7; k <= 72; ++k) {
            Cplx lk = st->spec[k].l;
            Cplx rk = st->spec[k].r;
            float mr = 0.5f * (lk.re + rk.re);
            float mi = 0.5f * (lk.im + rk.im);
            float pm = mr * mr + mi * mi + EPS_PWR;
            sp_inst_sum += pm;
            float m_avg = st->de_env_init
                              ? (st->sp_psd[k - 7] + st->a_sp_psd * (pm - st->sp_psd[k - 7]))
                              : pm;
            st->sp_psd[k - 7] = m_avg;
            sp_sum_p += m_avg;
            sp_sum_log_p += logf(m_avg);
        }
        float sfm = expf(sp_sum_log_p / 66.0f) / (sp_sum_p / 66.0f + EPS_PWR);
        float f_tonal = clampf((0.72f - sfm) / 0.40f, 0.0f, 1.0f);

        float sp_db = LN_TO_DB10 * logf((sp_inst_sum / 66.0f) * inv_n2 + EPS_PWR);
        if (!st->de_env_init) {
            st->de_env_fast = sp_db;
            st->de_env_slow = sp_db;
            st->de_env_init = 1;
        } else {
            st->de_env_fast += st->a_de_fast * (sp_db - st->de_env_fast);
            st->de_env_slow += st->a_de_slow * (sp_db - st->de_env_slow);
        }
        float diff_env = fabsf(st->de_env_fast - st->de_env_slow);
        st->de_mod_db += st->a_de_mod * (diff_env - st->de_mod_db);

        float mod_score = clampf((st->de_mod_db - 0.35f) / 2.2f, 0.0f, 1.0f);
        float tonal_floor = 0.35f + 0.55f * f_tonal;
        float f_mod = tonal_floor + (1.0f - tonal_floor) * mod_score;
        p_speech_raw = clampf((ratio - 0.14f) / 0.22f, 0.0f, 1.0f) *
                       clampf((coh - 0.40f) / 0.40f, 0.0f, 1.0f) *
                       f_tonal * f_mod;
    }

    /* 2c. Content-Adaptive Steering (mi-*-steering weights for dynamic adaptation) */
    float eff_de_amount = cfg->de_amount;
    float eff_vl_boost = cfg->vl_amount;
    float eff_vl_cut = cfg->vl_amount;
    float eff_ieq_amount = cfg->ieq_amount;
    float eff_virt_scale = 1.0f;
    float eff_surr_comp_scale = 1.0f;
    if (any_mi) {
        if (gate_open) {
            float e_mid_sum = 0.0f;
            float e_side_sum = 0.0f;
            float e_bass_sum = 0.0f;
            float e_all_sum = 0.0f;
            float flux_sum = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                e_mid_sum += e_mid[b];
                e_side_sum += e_side[b];
                e_all_sum += e_tot[b];
                if (b <= 3) {
                    e_bass_sum += e_tot[b];
                }
                float b_db = LN_TO_DB10 * logf(e_tot[b] * g_band_inv_oct[b] * inv_n2 + EPS_PWR);
                if (st->mi_prev_init) {
                    flux_sum += fmaxf(0.0f, b_db - st->mi_prev_band_db[b]);
                }
                st->mi_prev_band_db[b] = b_db;
            }
            st->mi_prev_init = 1;
            float flux_norm = clampf(flux_sum / (20.0f * 2.5f), 0.0f, 1.0f);
            float stereo_width = clampf((e_side_sum / (e_mid_sum + e_side_sum + EPS_PWR)) * 2.2f,
                                        0.0f, 1.0f);
            float bass_ratio = e_bass_sum / (e_all_sum + EPS_PWR);

            float raw_voice = clampf(
                p_speech_raw * (1.0f - 0.60f * stereo_width) *
                    (1.0f - 0.50f * clampf((bass_ratio - 0.18f) / 0.25f, 0.0f, 1.0f)),
                0.0f, 1.0f);
            float raw_music = clampf(
                0.45f * stereo_width +
                    0.40f * clampf((bass_ratio - 0.10f) / 0.25f, 0.0f, 1.0f) +
                    0.20f * flux_norm +
                    0.15f * (1.0f - p_speech_raw),
                0.05f, 1.0f);
            float raw_movie = clampf(
                0.15f +
                    0.45f * clampf((crest_db - 13.0f) / 8.0f, 0.0f, 1.0f) +
                    0.45f * stereo_width * p_speech_raw,
                0.05f, 1.0f);
            float w_sum = raw_voice + raw_music + raw_movie + 1e-6f;
            float tgt_v = raw_voice / w_sum;
            float tgt_mu = raw_music / w_sum;
            float tgt_mo = raw_movie / w_sum;

            st->mi_w_voice += st->a_mi * (tgt_v - st->mi_w_voice);
            st->mi_w_music += st->a_mi * (tgt_mu - st->mi_w_music);
            st->mi_w_movie += st->a_mi * (tgt_mo - st->mi_w_movie);
            float norm = st->mi_w_voice + st->mi_w_music + st->mi_w_movie + 1e-6f;
            st->mi_w_voice /= norm;
            st->mi_w_music /= norm;
            st->mi_w_movie /= norm;
        }
        if (prof->mi_de_steering) {
            eff_de_amount = cfg->de_amount *
                            (0.25f * st->mi_w_music + 1.00f * st->mi_w_movie + 1.35f * st->mi_w_voice);
        }
        if (prof->mi_vl_steering) {
            eff_vl_boost = cfg->vl_amount *
                           (0.75f * st->mi_w_music + 1.00f * st->mi_w_movie + 1.15f * st->mi_w_voice);
            eff_vl_cut = cfg->vl_amount *
                         (0.20f * st->mi_w_music + 0.80f * st->mi_w_movie + 1.00f * st->mi_w_voice);
        }
        if (prof->mi_ieq_steering) {
            eff_ieq_amount = cfg->ieq_amount *
                             (0.65f * st->mi_w_music + 0.90f * st->mi_w_movie + 0.35f * st->mi_w_voice);
        }
        if (prof->mi_virt_steering) {
            eff_virt_scale = clampf(0.70f * st->mi_w_music + 1.15f * st->mi_w_movie + 0.20f * st->mi_w_voice,
                                    0.20f, 1.25f);
        }
        if (prof->mi_surr_comp_steering) {
            eff_surr_comp_scale = clampf(0.45f * st->mi_w_music + 1.05f * st->mi_w_movie + 0.15f * st->mi_w_voice,
                                         0.15f, 1.15f);
        }
    }

    /* 3a. Stage 1a: ITU-R BS.1770-4 / EBU R128 Gated Volume Leveler + Transient Protection */
    if (gate_open) {
        if (!st->vl_init) {
            st->vl_mom_pwr = p_k;
            st->vl_st_db = l_inst_db;
            st->vl_env_db = l_inst_db;
            st->vl_init = 1;
        } else {
            st->vl_mom_pwr += st->a_vl_mom * (p_k - st->vl_mom_pwr);
        }
    } else if (st->vl_init) {
        st->vl_mom_pwr += st->a_vl_mom * (p_k - st->vl_mom_pwr);
    }
    float vl_mom_db = st->vl_init ? (LN_TO_DB10 * logf(st->vl_mom_pwr + EPS_PWR)) : l_inst_db;

    float vl_dc_lin = 1.0f;
    float vl_band_lin[ST_NUM_BAND20];
    if (cfg->vl_en && (eff_vl_boost > 0.0f || eff_vl_cut > 0.0f)) {
        if (gate_open || (st->vl_init && vl_mom_db >= NOISE_GATE_DB)) {
            int rel_open = (vl_mom_db >= st->vl_st_db - 10.0f) &&
                           (l_inst_db >= st->vl_st_db - 10.0f);
            float env_ref = rel_open ? l_inst_db : vl_mom_db;
            float alpha = 0.0f;
            if (rel_open) {
                st->vl_quiet_hops = 0;
                st->vl_st_db += st->a_vl_st * (vl_mom_db - st->vl_st_db);
                alpha = (env_ref > st->vl_env_db) ? st->a_vl_att : st->a_vl_rel;
            } else {
                st->vl_quiet_hops++;
                if (st->vl_quiet_hops >= 140) {
                    /* Sustained quiet scene (> ~1.5 s): gently unlock integrated/env trackers */
                    st->vl_st_db += 0.25f * st->a_vl_st * (vl_mom_db - st->vl_st_db);
                    alpha = 0.25f * st->a_vl_rel;
                }
            }
            if (alpha > 0.0f) {
                st->vl_env_db += alpha * (env_ref - st->vl_env_db);
                float tgt_gain = 0.0f;
                float cut_ref = cfg->vl_target_db + 4.0f;
                if (st->vl_env_db < cfg->vl_target_db) {
                    tgt_gain = (eff_vl_boost / 10.0f) * (cfg->vl_target_db - st->vl_env_db);
                } else if (st->vl_env_db > cut_ref) {
                    tgt_gain = 0.45f * (eff_vl_cut / 10.0f) * (cut_ref - st->vl_env_db);
                }
                tgt_gain = clampf(tgt_gain, -4.5f, 10.0f);
                float g_alpha = alpha;
                if (crest_db > 10.0f && tgt_gain < st->vl_gain_db) {
                    g_alpha *= clampf(1.0f - (crest_db - 10.0f) / 8.0f, 0.15f, 1.0f);
                }
                st->vl_gain_db += g_alpha * (tgt_gain - st->vl_gain_db);

                float drc_tgt = 0.0f;
                if (cfg->vl_drc_en && eff_vl_boost > 0.0f) {
                    float post_vl = st->vl_env_db + st->vl_gain_db;
                    float drc_scale = clampf(eff_vl_boost / 5.0f, 0.0f, 1.2f);
                    drc_tgt = clampf((-10.0f - post_vl) * 0.25f * drc_scale, 0.0f, 2.4f);
                }
                st->vl_drc_db += alpha * (drc_tgt - st->vl_drc_db);
            }

            float contour_scale = cfg->loudness_en ? 0.35f : 1.0f;
            float rem_hi = cfg->loudness_en ? 0.0f : 4.0f;
            float rem_delta = clampf((st->vl_env_db + st->vl_gain_db) - cfg->vl_target_db,
                                     -25.0f, rem_hi);
            float raw_eq[ST_NUM_BAND20];
            float sum_eq = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                raw_eq[b] = clampf(rem_delta * ST_VOL_EQ_SLOPE_20[b] * contour_scale, -4.5f, 4.5f);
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
            st->vl_drc_db += st->a_vl_gate_rel * (0.0f - st->vl_drc_db);
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                st->vl_contour_db[b] += ST_VOL_ALPHA_SLOW_20[b] * (0.0f - st->vl_contour_db[b]);
            }
        }
        float tot_vl_db = clampf(st->vl_gain_db + st->vl_drc_db, -4.5f, 10.5f);
        vl_dc_lin = expf(tot_vl_db * DB_TO_LN);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            vl_band_lin[b] = expf((tot_vl_db + st->vl_contour_db[b]) * DB_TO_LN);
        }
    } else {
        st->vl_gain_db += st->a_vl_gate_rel * (0.0f - st->vl_gain_db);
        st->vl_drc_db += st->a_vl_gate_rel * (0.0f - st->vl_drc_db);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            st->vl_contour_db[b] += ST_VOL_ALPHA_SLOW_20[b] * (0.0f - st->vl_contour_db[b]);
            vl_band_lin[b] = 1.0f;
        }
    }

    /* 3a-2. Stage 1b: ISO 226 Volume-Linked Equal-Loudness Compensation (anchored at 1031 Hz = 0 dB) */
    float loud_lin[ST_NUM_BAND20];
    if (cfg->loudness_en) {
        if (!st->loud_tgt_valid || fabsf(cfg->sys_vol_db - st->loud_last_vol_db) > 0.05f) {
            float l_cur = clampf(ISO226_REF_PHON + cfg->sys_vol_db, 28.0f, ISO226_REF_PHON);
            float delta_anchor =
                iso226_spl(l_cur, g_iso_af[7], g_iso_lu[7], g_iso_bf[7]) - g_iso_ref_spl[7];
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float delta_b =
                    iso226_spl(l_cur, g_iso_af[b], g_iso_lu[b], g_iso_bf[b]) - g_iso_ref_spl[b];
                float comp_db = (delta_b - delta_anchor) * 0.45f * ST_LOUD_BAND_WT[b];
                st->loud_tgt_db[b] = clampf(comp_db, -2.0f, 7.5f);
            }
            st->loud_last_vol_db = cfg->sys_vol_db;
            st->loud_tgt_valid = 1;
        }
    } else {
        st->loud_tgt_valid = 0;
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        float tgt_loud = cfg->loudness_en ? st->loud_tgt_db[b] : 0.0f;
        st->loud_gain_db[b] += st->a_loud * (tgt_loud - st->loud_gain_db[b]);
        loud_lin[b] = expf(st->loud_gain_db[b] * DB_TO_LN);
    }

    /* 3b. Stage 2: Intelligent EQ 20-band gain */
    float ieq_lin[ST_NUM_BAND20];
    if (cfg->ieq_en && eff_ieq_amount > 0.0f) {
        if (gate_open) {
            float max_env = -120.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float band_e = e_tot[b] * g_band_inv_oct[b] * inv_n2;
                float cur_db = LN_TO_DB10 * logf(band_e + EPS_PWR);
                if (!st->ieq_init) {
                    st->ieq_env_db[b] = cur_db;
                } else {
                    st->ieq_env_db[b] += st->a_ieq_env * (cur_db - st->ieq_env_db[b]);
                }
                if (st->ieq_env_db[b] > max_env) {
                    max_env = st->ieq_env_db[b];
                }
            }
            st->ieq_init = 1;

            const float abs_floor = NOISE_GATE_DB - 10.0f;
            float w_act[ST_NUM_BAND20];
            float w_sum = 0.0f;
            float sum_env = 0.0f;
            float sum_tgt = 0.0f;
            const float *target = st->cal.ieq_curves[cfg->ieq_curve_idx];
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float w = (st->ieq_env_db[b] >= abs_floor)
                              ? clampf((st->ieq_env_db[b] - (max_env - 34.0f)) / 16.0f, 0.0f, 1.0f)
                              : 0.0f;
                w_act[b] = w;
                if (w > 1e-4f) {
                    w_sum += w;
                    sum_env += w * st->ieq_env_db[b];
                    sum_tgt += w * target[b];
                }
            }

            if (w_sum > 1e-3f) {
                float mean_env = sum_env / w_sum;
                float mean_tgt = sum_tgt / w_sum;
                const float amt_scale = eff_ieq_amount / 16.0f;
                float raw_corr[ST_NUM_BAND20];
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    if (w_act[b] > 1e-4f) {
                        float rel = st->ieq_env_db[b] - mean_env;
                        st->ieq_rel_est[b] = rel;
                        float err = (target[b] - mean_tgt) - rel;
                        raw_corr[b] = w_act[b] * 4.5f * tanhf((amt_scale * err) / 4.5f);
                    } else {
                        st->ieq_rel_est[b] = 0.0f;
                        raw_corr[b] = 0.0f;
                    }
                }
                float sm_corr[ST_NUM_BAND20];
                float sum_corr = 0.0f;
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    int bl = (b > 0) ? (b - 1) : 0;
                    int br = (b < ST_NUM_BAND20 - 1) ? (b + 1) : (ST_NUM_BAND20 - 1);
                    sm_corr[b] = 0.25f * raw_corr[bl] + 0.50f * raw_corr[b] + 0.25f * raw_corr[br];
                    sum_corr += w_act[b] * sm_corr[b];
                }
                float mean_corr = sum_corr / w_sum;
                for (int b = 0; b < ST_NUM_BAND20; ++b) {
                    float tgt = (w_act[b] > 1e-4f)
                                    ? clampf(sm_corr[b] - mean_corr * w_act[b], -4.5f, 4.5f)
                                    : 0.0f;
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

    /* 3c. Stage 3: SFM & Syllabic-Modulation Gated Dialog Enhancer + Subtle Side Clarity Ducking */
    float de_lin[ST_NUM_BAND20];
    float de_side_lin[ST_NUM_BAND20];
    if (cfg->de_en && eff_de_amount > 0.0f) {
        if (gate_open) {
            float a_de = (p_speech_raw > st->de_prob) ? st->a_de_att : st->a_de_rel;
            st->de_prob += a_de * (p_speech_raw - st->de_prob);
        } else {
            st->de_prob += st->a_de_rel * (0.0f - st->de_prob);
        }
        const float peak_db = clampf(st->de_prob * (eff_de_amount / 16.0f) * 7.5f, 0.0f, 7.5f);
        const float duck_prob = clampf((st->de_prob - 0.35f) / 0.65f, 0.0f, 1.0f);
        const float amt_norm = clampf(eff_de_amount / 16.0f, 0.0f, 1.25f);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float w_rel = ST_DE_WT_20[b] / ST_DE_WT_MAX;
            float boost_db = peak_db * w_rel;
            de_lin[b] = expf(boost_db * DB_TO_LN);
            float duck_db = (ST_DE_WT_20[b] > 0.15f) ? (-1.5f * duck_prob * amt_norm * w_rel) : 0.0f;
            de_side_lin[b] = expf(duck_db * DB_TO_LN);
        }
    } else {
        st->de_prob += st->a_de_rel * (0.0f - st->de_prob);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            de_lin[b] = 1.0f;
            de_side_lin[b] = 1.0f;
        }
    }

    /* 3d. Apply VL + Loudness + IEQ + DE + Stage 4 Tikhonov XTC Surround Virtualizer + 4-Ch FDN */
    const float wet = ((cfg->surr_boost_db > 0.1f) ? 0.060f : 0.040f) *
                      eff_virt_scale * eff_surr_comp_scale;
    const float df = st->sample_rate / (float)ST_FFT_SIZE;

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
    const float *restrict xtc_re = st->xtc_s_re[cfg->p_idx];
    const float *restrict xtc_im = st->xtc_s_im[cfg->p_idx];

    /* DC bin k=0: apply only broadband Leveler gain (+ SW AO if enabled), keep purely real */
    float dc_ao_l = cfg->ao_en ? ao_l[0] : 1.0f;
    float dc_ao_r = cfg->ao_en ? ao_r[0] : 1.0f;
    st->spec[0].l.re *= vl_dc_lin * dc_ao_l;
    st->spec[0].l.im = 0.0f;
    st->spec[0].r.re *= vl_dc_lin * dc_ao_r;
    st->spec[0].r.im = 0.0f;

    for (int k = 1; k < ST_FFT_BINS; ++k) {
        int b = ST_BIN_TO_BAND20[k];
        float g_eq = vl_band_lin[b] * loud_lin[b] * ieq_lin[b];
        float g_de = de_lin[b];
        float g_de_s = de_side_lin[b];

        Cplx lk = st->spec[k].l;
        Cplx rk = st->spec[k].r;
        float mr = 0.5f * (lk.re + rk.re) * g_eq * g_de;
        float mi = 0.5f * (lk.im + rk.im) * g_eq * g_de;
        float sr_in = 0.5f * (lk.re - rk.re) * g_eq * g_de_s;
        float si_in = 0.5f * (lk.im - rk.im) * g_eq * g_de_s;
        float sr = sr_in;
        float si = si_in;

        float amb_lr = 0.0f;
        float amb_li = 0.0f;
        float amb_rr = 0.0f;
        float amb_ri = 0.0f;
        if (cfg->surr_en) {
            float xr = 1.0f + eff_virt_scale * (xtc_re[k] - 1.0f);
            float xi = eff_virt_scale * xtc_im[k];
            if (k < ST_FFT_BINS - 1) {
                float nsr = sr * xr - si * xi;
                float nsi = sr * xi + si * xr;
                sr = nsr;
                si = nsi;

                float f = (float)k * df;
                float fdn_hp = (f <= 240.0f)
                                   ? 0.0f
                                   : ((f >= 480.0f)
                                          ? 1.0f
                                          : 0.5f * (1.0f - cosf(M_PI_F * (f - 240.0f) / 240.0f)));
                float fdn_lp = (f <= 5000.0f)
                                   ? 1.0f
                                   : ((f >= 10000.0f)
                                          ? 0.35f
                                          : 0.675f + 0.325f * cosf(M_PI_F * (f - 5000.0f) / 5000.0f));
                float fdn_bp = fdn_hp * fdn_lp;
                int q = ST_BIN_TO_QMF77[k];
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

                float ew = 0.5f * ST_VIRT_EARLY_WT[q] * fdn_bp;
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

                float hw = 0.5f * wet * fdn_bp;
                amb_lr = hw * (z0r + z1r);
                amb_li = hw * (z0i + z1i);
                amb_rr = hw * (z2r + z3r);
                amb_ri = hw * (z2i + z3i);
            } else {
                sr *= xr;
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

    /* 3e. Pre-Volume XML MBC (SW or volume-linked HW offload) + SW VolMax Boost */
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
        const int sc_ao = (!cfg->ao_en && prof->ao_enable);
        for (int k = 1; k < ST_FFT_BINS; ++k) {
            float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
            Cplx lk = st->spec[k].l;
            Cplx rk = st->spec[k].r;
            float wl = sc_ao ? (ao_l[k] * ao_l[k]) : 1.0f;
            float wr = sc_ao ? (ao_r[k] * ao_r[k]) : 1.0f;
            int g = band_to_grp[ST_BIN_TO_BAND20[k]];
            grp_el[g] += w_bin * (lk.re * lk.re + lk.im * lk.im) * wl;
            grp_er[g] += w_bin * (rk.re * rk.re + rk.im * rk.im) * wr;
        }

        float mbc_lin[ST_MAX_MBC_GROUPS];
        const float volmax_lin = cfg->hw_offload ? 1.0f : expf(cfg->volmax_boost_db * DB_TO_LN);
        for (int g = 0; g < gc; ++g) {
            const SpeakerTuneMbcGroup *mg = &prof->mbc_groups[g];
            float p_pk = fmaxf(grp_el[g], grp_er[g]) * (4.0f * inv_n2);
            float lvl_db = LN_TO_DB10 * logf(p_pk + EPS_PWR) + cfg->volmax_boost_db;
            float gr_tgt = soft_knee_gr_db(lvl_db, mg->threshold_db, mg->ratio, 6.0f);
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
        if (!cfg->hw_offload && fabsf(cfg->volmax_boost_db) > 1e-3f) {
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

    /* 3f. Stage 5: Volume-Aware 20-Band Multiband Regulator (C1 soft-knee + XML timbre preservation) */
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

        const float vol_off = cfg->vol_fb_active ? cfg->sys_vol_db : 0.0f;
        float mbc_off[ST_NUM_BAND20];
        memset(mbc_off, 0, sizeof(mbc_off));
        if (cfg->hw_offload && !cfg->mbc_en && prof->mbc_enable && prof->mbc_group_count > 0) {
            int gc = prof->mbc_group_count;
            int band_to_grp[ST_NUM_BAND20];
            float grp_el[ST_MAX_MBC_GROUPS];
            float grp_er[ST_MAX_MBC_GROUPS];
            memset(grp_el, 0, sizeof(grp_el));
            memset(grp_er, 0, sizeof(grp_er));
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                int chosen = gc - 1;
                for (int g = 0; g < gc; ++g) {
                    if (b < prof->mbc_groups[g].xover_band_idx) {
                        chosen = g;
                        break;
                    }
                }
                band_to_grp[b] = chosen;
                float ao_l_off = prof->ao_enable ? prof->ao_db_l[b] : 0.0f;
                float ao_r_off = prof->ao_enable ? prof->ao_db_r[b] : 0.0f;
                grp_el[chosen] += e_rl[b] * expf((vol_off + ao_l_off) * (2.0f * DB_TO_LN));
                grp_er[chosen] += e_rr[b] * expf((vol_off + ao_r_off) * (2.0f * DB_TO_LN));
            }
            float grp_net_db[ST_MAX_MBC_GROUPS];
            for (int g = 0; g < gc; ++g) {
                const SpeakerTuneMbcGroup *mg = &prof->mbc_groups[g];
                float p_pk = fmaxf(grp_el[g], grp_er[g]) * (2.0f * inv_n2);
                float lvl_db = LN_TO_DB10 * logf(p_pk + EPS_PWR);
                float gr_tgt = soft_knee_gr_db(lvl_db, mg->threshold_db, mg->ratio, 6.0f);
                grp_net_db[g] = gr_tgt + mg->makeup_db;
            }
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                mbc_off[b] = grp_net_db[band_to_grp[b]];
            }
        }

        const float slope = clampf(prof->reg_slope, 0.0f, 1.0f);
        const float timbre = clampf(prof->reg_timbre_pres, 0.0f, 1.0f);
        float gr_raw[ST_NUM_BAND20];
        float gr_min_coupled = 0.0f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float l_db_l = LN_TO_DB10 * logf(e_rl[b] * (2.0f * inv_n2) + EPS_PWR) + vol_off;
            float l_db_r = LN_TO_DB10 * logf(e_rr[b] * (2.0f * inv_n2) + EPS_PWR) + vol_off;
            if (cfg->hw_offload) {
                /* Predict speaker excitation downstream of pre-SOF volume + AO + Music MBC + VolMax */
                float ao_l_off = prof->ao_enable ? prof->ao_db_l[b] : 0.0f;
                float ao_r_off = prof->ao_enable ? prof->ao_db_r[b] : 0.0f;
                l_db_l += ao_l_off + mbc_off[b] + cfg->volmax_boost_db;
                l_db_r += ao_r_off + mbc_off[b] + cfg->volmax_boost_db;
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
    st->a_vl_mom = time_coeff(dt_hop, 0.400f);
    st->a_vl_st = time_coeff(dt_hop, 3.000f);
    st->a_loud = time_coeff(dt_hop, 0.035f);
    st->a_ieq_env = time_coeff(dt_hop, 0.500f);
    st->a_ieq_gain = time_coeff(dt_hop, 0.250f);
    st->a_de_att = time_coeff(dt_hop, 0.080f);
    st->a_de_rel = time_coeff(dt_hop, 0.250f);
    st->a_de_fast = time_coeff(dt_hop, 0.020f);
    st->a_de_slow = time_coeff(dt_hop, 0.065f);
    st->a_de_mod = time_coeff(dt_hop, 0.300f);
    st->a_sp_psd = time_coeff(dt_hop, 0.080f);
    st->a_mi = time_coeff(dt_hop, 1.800f);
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
    case PORT_SYS_VOL_DB:
        st->port_sys_vol_db = data_location;
        break;
    case PORT_LOUDNESS_OVR:
        st->port_loudness_ovr = data_location;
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
    int all_off = (!cfg.vl_en && !cfg.loudness_en && !cfg.ieq_en && !cfg.de_en &&
                   !cfg.surr_en && !cfg.mbc_en && !cfg.reg_en &&
                   (cfg.hw_offload || (!cfg.ao_en && fabsf(cfg.volmax_boost_db) < 1e-3f)));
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
    "System Volume dB",
    "Loudness Comp Enable",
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
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MAXIMUM, -96.0f, 1.0f },
    { LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_INTEGER | LADSPA_HINT_DEFAULT_MINIMUM, -1.0f, 1.0f },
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
