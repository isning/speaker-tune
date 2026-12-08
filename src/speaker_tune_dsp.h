/* Device-independent 48 kHz multi-stage psychoacoustic DSP core (LADSPA-agnostic). */
#ifndef SPEAKER_TUNE_DSP_H
#define SPEAKER_TUNE_DSP_H

#include "speaker_tune_fft.h"
#include "speaker_tune_tables.h"
#include "speaker_tune_xml.h"

#define ST_RING_CAP      4096
#define ST_RING_MASK     (ST_RING_CAP - 1)
#define ST_NOISE_GATE_DB (-55.0f)
#define ST_LIMITER_CEIL  0.9772372f /* -0.20 dBFS */
#define ST_HARD_CEIL     0.982f     /* -0.158 dBFS guard */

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
} SpeakerTuneConfig;

typedef struct {
    float sample_rate;
    const StSharedTables *tables;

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

    float out_ring_l[ST_RING_CAP + 16];
    float out_ring_r[ST_RING_CAP + 16];
    int out_head;
    int out_tail;
    int out_count;

    StCplx fft_buf[ST_FFT_SIZE];
    StStereoSpec spec[ST_FFT_BINS];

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
    StCplx fdn_buf[8][520][4];
} SpeakerTuneDsp;

/* Initialize sample-rate smoothing constants and acquire shared tables. */
void st_dsp_init(SpeakerTuneDsp *dsp, float sample_rate);

/* Precompute per-profile Audio Optimizer, Duplex-Theory XTC, and MBC coefficient tables from dsp->cal. */
void st_dsp_precompute(SpeakerTuneDsp *dsp);

/* Clear STFT FIFOs, adaptive envelope trackers, FDN state, and limiter state. */
void st_dsp_reset(SpeakerTuneDsp *dsp);

/* Process one stereo block in-place or out-of-place according to cfg. */
void st_dsp_process_block(SpeakerTuneDsp *dsp,
                          const SpeakerTuneConfig *cfg,
                          const float *in_l,
                          const float *in_r,
                          float *out_l,
                          float *out_r,
                          unsigned long sample_count);

#endif /* SPEAKER_TUNE_DSP_H */
