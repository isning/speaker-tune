#include "speaker_tune_dsp.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__SSE__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

typedef struct {
#if defined(__SSE__) || defined(__x86_64__)
    unsigned int saved_mxcsr;
#elif defined(__aarch64__)
    uint64_t saved_fpcr;
#else
    int unused;
#endif
} StDenormalGuard;

/* Enable hardware FTZ/DAZ while running the RT callback so decaying tails never stall PipeWire. */
static inline StDenormalGuard st_denormal_enter(void) {
    StDenormalGuard g;
#if defined(__SSE2__) || defined(__x86_64__)
    g.saved_mxcsr = _mm_getcsr();
    _mm_setcsr(g.saved_mxcsr | 0x8040u); /* FTZ (bit 15) + DAZ (bit 6) */
#elif defined(__SSE__)
    g.saved_mxcsr = _mm_getcsr();
    _mm_setcsr(g.saved_mxcsr | 0x8000u); /* FTZ (bit 15) */
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    g.saved_fpcr = fpcr;
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr | (1ULL << 24))); /* FZ (bit 24) */
#else
    g.unused = 0;
#endif
    return g;
}

static inline void st_denormal_leave(StDenormalGuard g) {
#if defined(__SSE__) || defined(__x86_64__)
    _mm_setcsr(g.saved_mxcsr);
#elif defined(__aarch64__)
    __asm__ __volatile__("msr fpcr, %0" : : "r"(g.saved_fpcr));
#else
    (void)g;
#endif
}

static inline float st_flush_denormal(float x) {
    return (fabsf(x) < 1e-20f) ? 0.0f : x;
}

typedef struct {
    float p_k;
    float l_inst_db;
    float crest_db;
    int gate_open;
    float e_mid[ST_NUM_BAND20];
    float e_side[ST_NUM_BAND20];
    float e_tot[ST_NUM_BAND20];
} HopFeatures;

typedef struct {
    float eff_de_amount;
    float eff_vl_boost;
    float eff_vl_cut;
    float eff_ieq_amount;
    float eff_virt_scale;
    float eff_surr_comp_scale;
} MiWeights;

static void precompute_xtc_tables(SpeakerTuneDsp *dsp, int p, float df) {
    const SpeakerTuneProfile *pt = &dsp->cal.profiles[p];
    const float a = 0.0875f;
    const float c = 343.0f;
    const float theta = pt->virt_spk_angle_deg * (ST_PI_F / 180.0f);
    const float dtau = (a / c) * (theta + sinf(theta));
    const float f_sh = c / (2.0f * ST_PI_F * a);
    /* Narrower speaker angle => stronger acoustic crosstalk => stronger Side compensation */
    const float alpha_0 = st_clampf(0.96f - 0.72f * sinf(theta), 0.35f, 0.90f);
    /* Duplex-theory ITD->ILD transition frequency below half-wave anti-resonance */
    const float f_itd = st_clampf(0.25f / fmaxf(dtau, 1e-6f), 900.0f, 2400.0f);
    const float boost_norm = st_clampf(pt->surr_boost_db / 6.0f, 0.0f, 1.0f);
    const float angle_scale = alpha_0 / 0.835f;
    const float target_peak_db = (1.8f + 2.2f * boost_norm) * angle_scale;
    const float target_ild_db = (0.9f + 1.3f * boost_norm) * angle_scale;

    dsp->xtc_s_re[p][0] = 1.0f;
    dsp->xtc_s_im[p][0] = 0.0f;
    dsp->xtc_s_re[p][ST_FFT_BINS - 1] = 1.0f;
    dsp->xtc_s_im[p][ST_FFT_BINS - 1] = 0.0f;

    for (int k = 1; k < ST_FFT_BINS - 1; ++k) {
        float f = (float)k * df;
        float w_xtc = 0.0f;
        if (f > 180.0f && f < 9500.0f) {
            if (f < 380.0f) {
                w_xtc = 0.5f * (1.0f - cosf(ST_PI_F * (f - 180.0f) / 200.0f));
            } else if (f <= 6000.0f) {
                w_xtc = 1.0f;
            } else {
                w_xtc = 0.5f * (1.0f + cosf(ST_PI_F * (f - 6000.0f) / 3500.0f));
            }
        }
        if (w_xtc <= 0.0f) {
            dsp->xtc_s_re[p][k] = 1.0f;
            dsp->xtc_s_im[p][k] = 0.0f;
            continue;
        }
        float fn = f / f_sh;
        float alpha = alpha_0 * (1.0f + 0.55f * fn) / (1.0f + fn);
        float r_itd = f / f_itd;
        float r2 = r_itd * r_itd;
        float w_itd = 1.0f / (1.0f + r2 * r2);

        float phi = fminf(0.48f * ST_PI_F, 2.0f * ST_PI_F * f * dtau);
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
        float safe_ph = st_clampf(raw_ph * 0.38f * w_itd, -0.55f, 0.0f);

        float dipole_db = fmaxf(0.0f, 20.0f * log10f(fmaxf(hypotf(wr, wi), 1.0f)));
        float dipole_shape = fminf(1.0f, dipole_db / 5.0f);
        float gain_db = w_itd * (target_peak_db * (0.45f + 0.55f * dipole_shape)) +
                        (1.0f - w_itd) * target_ild_db;
        float g_lin = expf(gain_db * ST_DB_TO_LN);
        float ws_r = g_lin * cosf(safe_ph);
        float ws_i = g_lin * sinf(safe_ph);

        dsp->xtc_s_re[p][k] = (1.0f - w_xtc) + w_xtc * ws_r;
        dsp->xtc_s_im[p][k] = w_xtc * ws_i;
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

static void analyze_stft_frame(SpeakerTuneDsp *dsp,
                               const StSharedTables *tbl,
                               float inv_n2,
                               HopFeatures *f) {
    /* 0. Measure incoming hop peak before FFT windowing (crest factor for transient protection) */
    float frame_peak = 0.0f;
    for (int n = ST_FFT_HOP; n < ST_FFT_SIZE; ++n) {
        float al = fabsf(dsp->in_fifo_l[n]);
        float ar = fabsf(dsp->in_fifo_r[n]);
        if (al > frame_peak) {
            frame_peak = al;
        }
        if (ar > frame_peak) {
            frame_peak = ar;
        }
    }

    /* 1. Pack windowed stereo frame into one 1024-pt complex FFT */
    for (int n = 0; n < ST_FFT_SIZE; ++n) {
        dsp->fft_buf[n].re = tbl->window[n] * dsp->in_fifo_l[n];
        dsp->fft_buf[n].im = tbl->window[n] * dsp->in_fifo_r[n];
    }
    st_fft_radix2(dsp->fft_buf, 0);

    /* Unpack symmetric L/R spectra into interleaved StStereoSpec (zero 4K aliasing) */
    for (int k = 0; k < ST_FFT_BINS; ++k) {
        int km = (k == 0) ? 0 : (ST_FFT_SIZE - k);
        StCplx xk = dsp->fft_buf[k];
        StCplx xm = dsp->fft_buf[km];
        dsp->spec[k].l.re = 0.5f * (xk.re + xm.re);
        dsp->spec[k].l.im = 0.5f * (xk.im - xm.im);
        dsp->spec[k].r.re = 0.5f * (xk.im + xm.im);
        dsp->spec[k].r.im = 0.5f * (xm.re - xk.re);
    }

    /* 2. Accumulate ITU-R BS.1770-4 K-weighted RMS power + 20-band Mid/Side/Total energy */
    double p_k_sum = 0.0;
    memset(f->e_mid, 0, sizeof(f->e_mid));
    memset(f->e_side, 0, sizeof(f->e_side));
    memset(f->e_tot, 0, sizeof(f->e_tot));

    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
        StCplx lk = dsp->spec[k].l;
        StCplx rk = dsp->spec[k].r;
        float pl = lk.re * lk.re + lk.im * lk.im;
        float pr = rk.re * rk.re + rk.im * rk.im;
        p_k_sum += (double)tbl->bin_kwt2[k] * (double)(w_bin * (pl + pr));

        float mr = 0.5f * (lk.re + rk.re);
        float mi = 0.5f * (lk.im + rk.im);
        float sr = 0.5f * (lk.re - rk.re);
        float si = 0.5f * (lk.im - rk.im);
        int b = ST_BIN_TO_BAND20[k];
        f->e_mid[b] += w_bin * (mr * mr + mi * mi);
        f->e_side[b] += w_bin * (sr * sr + si * si);
        f->e_tot[b] += w_bin * (pl + pr);
    }

    float p_k = (float)(p_k_sum * (double)inv_n2);
    f->p_k = p_k;
    f->l_inst_db = ST_LN_TO_DB10 * logf(p_k + ST_EPS_PWR);
    f->crest_db = 20.0f * log10f(frame_peak + 1e-6f) - f->l_inst_db;
    f->gate_open = (f->l_inst_db >= ST_NOISE_GATE_DB);
}

static float compute_speech_features(SpeakerTuneDsp *dsp,
                                     const HopFeatures *f,
                                     float inv_n2) {
    float e_mid_sp = 0.0f;
    float e_side_sp = 0.0f;
    float e_mid_tot = 0.0f;
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        e_mid_sp += ST_DE_WT_20[b] * f->e_mid[b];
        e_side_sp += ST_DE_WT_20[b] * f->e_side[b];
        e_mid_tot += f->e_mid[b];
    }
    float ratio = e_mid_sp / (e_mid_tot + ST_EPS_PWR);
    float coh = e_mid_sp / (e_mid_sp + e_side_sp + ST_EPS_PWR);

    /* Spectral Flatness over speech band (bins 7..72: ~328..3375 Hz) */
    float sp_sum_p = 0.0f;
    float sp_sum_log_p = 0.0f;
    float sp_inst_sum = 0.0f;
    for (int k = 7; k <= 72; ++k) {
        StCplx lk = dsp->spec[k].l;
        StCplx rk = dsp->spec[k].r;
        float mr = 0.5f * (lk.re + rk.re);
        float mi = 0.5f * (lk.im + rk.im);
        float pm = mr * mr + mi * mi + ST_EPS_PWR;
        sp_inst_sum += pm;
        float m_avg = dsp->de_env_init
                          ? (dsp->sp_psd[k - 7] + dsp->a_sp_psd * (pm - dsp->sp_psd[k - 7]))
                          : pm;
        dsp->sp_psd[k - 7] = m_avg;
        sp_sum_p += m_avg;
        sp_sum_log_p += logf(m_avg);
    }
    float sfm = expf(sp_sum_log_p / 66.0f) / (sp_sum_p / 66.0f + ST_EPS_PWR);
    float f_tonal = st_clampf((0.72f - sfm) / 0.40f, 0.0f, 1.0f);

    float sp_db = ST_LN_TO_DB10 * logf((sp_inst_sum / 66.0f) * inv_n2 + ST_EPS_PWR);
    if (!dsp->de_env_init) {
        dsp->de_env_fast = sp_db;
        dsp->de_env_slow = sp_db;
        dsp->de_env_init = 1;
    } else {
        dsp->de_env_fast += dsp->a_de_fast * (sp_db - dsp->de_env_fast);
        dsp->de_env_slow += dsp->a_de_slow * (sp_db - dsp->de_env_slow);
    }
    float diff_env = fabsf(dsp->de_env_fast - dsp->de_env_slow);
    dsp->de_mod_db += dsp->a_de_mod * (diff_env - dsp->de_mod_db);

    float mod_score = st_clampf((dsp->de_mod_db - 0.35f) / 2.2f, 0.0f, 1.0f);
    float tonal_floor = 0.35f + 0.55f * f_tonal;
    float f_mod = tonal_floor + (1.0f - tonal_floor) * mod_score;
    return st_clampf((ratio - 0.14f) / 0.22f, 0.0f, 1.0f) *
           st_clampf((coh - 0.40f) / 0.40f, 0.0f, 1.0f) *
           f_tonal * f_mod;
}

static void compute_mi_steering(SpeakerTuneDsp *dsp,
                                const SpeakerTuneConfig *cfg,
                                const SpeakerTuneProfile *prof,
                                const StSharedTables *tbl,
                                const HopFeatures *f,
                                float p_speech_raw,
                                float inv_n2,
                                int any_mi,
                                MiWeights *mi) {
    mi->eff_de_amount = cfg->de_amount;
    mi->eff_vl_boost = cfg->vl_amount;
    mi->eff_vl_cut = cfg->vl_amount;
    mi->eff_ieq_amount = cfg->ieq_amount;
    mi->eff_virt_scale = 1.0f;
    mi->eff_surr_comp_scale = 1.0f;
    if (!any_mi) {
        return;
    }

    if (f->gate_open) {
        float e_mid_sum = 0.0f;
        float e_side_sum = 0.0f;
        float e_bass_sum = 0.0f;
        float e_all_sum = 0.0f;
        float flux_sum = 0.0f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            e_mid_sum += f->e_mid[b];
            e_side_sum += f->e_side[b];
            e_all_sum += f->e_tot[b];
            if (b <= 3) {
                e_bass_sum += f->e_tot[b];
            }
            float b_db = ST_LN_TO_DB10 * logf(f->e_tot[b] * tbl->band_inv_oct[b] * inv_n2 + ST_EPS_PWR);
            if (dsp->mi_prev_init) {
                flux_sum += fmaxf(0.0f, b_db - dsp->mi_prev_band_db[b]);
            }
            dsp->mi_prev_band_db[b] = b_db;
        }
        dsp->mi_prev_init = 1;
        float flux_norm = st_clampf(flux_sum / (20.0f * 2.5f), 0.0f, 1.0f);
        float stereo_width = st_clampf((e_side_sum / (e_mid_sum + e_side_sum + ST_EPS_PWR)) * 2.2f,
                                       0.0f, 1.0f);
        float bass_ratio = e_bass_sum / (e_all_sum + ST_EPS_PWR);

        float raw_voice = st_clampf(
            p_speech_raw * (1.0f - 0.60f * stereo_width) *
                (1.0f - 0.50f * st_clampf((bass_ratio - 0.18f) / 0.25f, 0.0f, 1.0f)),
            0.0f, 1.0f);
        float raw_music = st_clampf(
            0.45f * stereo_width +
                0.40f * st_clampf((bass_ratio - 0.10f) / 0.25f, 0.0f, 1.0f) +
                0.20f * flux_norm +
                0.15f * (1.0f - p_speech_raw),
            0.05f, 1.0f);
        float raw_movie = st_clampf(
            0.15f +
                0.45f * st_clampf((f->crest_db - 13.0f) / 8.0f, 0.0f, 1.0f) +
                0.45f * stereo_width * p_speech_raw,
            0.05f, 1.0f);
        float w_sum = raw_voice + raw_music + raw_movie + 1e-6f;
        float tgt_v = raw_voice / w_sum;
        float tgt_mu = raw_music / w_sum;
        float tgt_mo = raw_movie / w_sum;

        dsp->mi_w_voice += dsp->a_mi * (tgt_v - dsp->mi_w_voice);
        dsp->mi_w_music += dsp->a_mi * (tgt_mu - dsp->mi_w_music);
        dsp->mi_w_movie += dsp->a_mi * (tgt_mo - dsp->mi_w_movie);
        float norm = dsp->mi_w_voice + dsp->mi_w_music + dsp->mi_w_movie + 1e-6f;
        dsp->mi_w_voice /= norm;
        dsp->mi_w_music /= norm;
        dsp->mi_w_movie /= norm;
    }

    if (prof->mi_de_steering) {
        mi->eff_de_amount = cfg->de_amount *
                            (0.25f * dsp->mi_w_music + 1.00f * dsp->mi_w_movie + 1.35f * dsp->mi_w_voice);
    }
    if (prof->mi_vl_steering) {
        mi->eff_vl_boost = cfg->vl_amount *
                           (0.75f * dsp->mi_w_music + 1.00f * dsp->mi_w_movie + 1.15f * dsp->mi_w_voice);
        mi->eff_vl_cut = cfg->vl_amount *
                         (0.20f * dsp->mi_w_music + 0.80f * dsp->mi_w_movie + 1.00f * dsp->mi_w_voice);
    }
    if (prof->mi_ieq_steering) {
        mi->eff_ieq_amount = cfg->ieq_amount *
                             (0.65f * dsp->mi_w_music + 0.90f * dsp->mi_w_movie + 0.35f * dsp->mi_w_voice);
    }
    if (prof->mi_virt_steering) {
        mi->eff_virt_scale = st_clampf(0.70f * dsp->mi_w_music + 1.15f * dsp->mi_w_movie + 0.20f * dsp->mi_w_voice,
                                       0.20f, 1.25f);
    }
    if (prof->mi_surr_comp_steering) {
        mi->eff_surr_comp_scale = st_clampf(0.45f * dsp->mi_w_music + 1.05f * dsp->mi_w_movie + 0.15f * dsp->mi_w_voice,
                                            0.15f, 1.15f);
    }
}

static void stage_volume_leveler(SpeakerTuneDsp *dsp,
                                 const SpeakerTuneConfig *cfg,
                                 const HopFeatures *f,
                                 const MiWeights *mi,
                                 float *vl_dc_lin_out,
                                 float *vl_band_lin) {
    float p_k = f->p_k;

    if (f->gate_open) {
        if (!dsp->vl_init) {
            dsp->vl_mom_pwr = p_k;
            dsp->vl_st_db = f->l_inst_db;
            dsp->vl_env_db = f->l_inst_db;
            dsp->vl_init = 1;
        } else {
            dsp->vl_mom_pwr = st_flush_denormal(dsp->vl_mom_pwr + dsp->a_vl_mom * (p_k - dsp->vl_mom_pwr));
        }
    } else if (dsp->vl_init) {
        dsp->vl_mom_pwr = st_flush_denormal(dsp->vl_mom_pwr + dsp->a_vl_mom * (p_k - dsp->vl_mom_pwr));
    }
    float vl_mom_db = dsp->vl_init ? (ST_LN_TO_DB10 * logf(dsp->vl_mom_pwr + ST_EPS_PWR)) : f->l_inst_db;

    float vl_dc_lin = 1.0f;
    if (cfg->vl_en && (mi->eff_vl_boost > 0.0f || mi->eff_vl_cut > 0.0f)) {
        if (f->gate_open || (dsp->vl_init && vl_mom_db >= ST_NOISE_GATE_DB)) {
            int rel_open = (vl_mom_db >= dsp->vl_st_db - 10.0f) &&
                           (f->l_inst_db >= dsp->vl_st_db - 10.0f);
            float env_ref = rel_open ? f->l_inst_db : vl_mom_db;
            float alpha = 0.0f;
            if (rel_open) {
                dsp->vl_quiet_hops = 0;
                dsp->vl_st_db += dsp->a_vl_st * (vl_mom_db - dsp->vl_st_db);
                alpha = (env_ref > dsp->vl_env_db) ? dsp->a_vl_att : dsp->a_vl_rel;
            } else {
                dsp->vl_quiet_hops++;
                if (dsp->vl_quiet_hops >= 140) {
                    /* Sustained quiet scene (> ~1.5 s): gently unlock integrated/env trackers */
                    dsp->vl_st_db += 0.25f * dsp->a_vl_st * (vl_mom_db - dsp->vl_st_db);
                    alpha = 0.25f * dsp->a_vl_rel;
                }
            }
            if (alpha > 0.0f) {
                dsp->vl_env_db += alpha * (env_ref - dsp->vl_env_db);
                float tgt_gain = 0.0f;
                float cut_ref = cfg->vl_target_db + 4.0f;
                if (dsp->vl_env_db < cfg->vl_target_db) {
                    tgt_gain = (mi->eff_vl_boost / 10.0f) * (cfg->vl_target_db - dsp->vl_env_db);
                } else if (dsp->vl_env_db > cut_ref) {
                    tgt_gain = 0.45f * (mi->eff_vl_cut / 10.0f) * (cut_ref - dsp->vl_env_db);
                }
                tgt_gain = st_clampf(tgt_gain, -4.5f, 10.0f);
                float g_alpha = alpha;
                if (f->crest_db > 10.0f && tgt_gain < dsp->vl_gain_db) {
                    g_alpha *= st_clampf(1.0f - (f->crest_db - 10.0f) / 8.0f, 0.15f, 1.0f);
                }
                dsp->vl_gain_db += g_alpha * (tgt_gain - dsp->vl_gain_db);

                float drc_tgt = 0.0f;
                if (cfg->vl_drc_en && mi->eff_vl_boost > 0.0f) {
                    float post_vl = dsp->vl_env_db + dsp->vl_gain_db;
                    float drc_scale = st_clampf(mi->eff_vl_boost / 5.0f, 0.0f, 1.2f);
                    drc_tgt = st_clampf((-10.0f - post_vl) * 0.25f * drc_scale, 0.0f, 2.4f);
                }
                dsp->vl_drc_db += alpha * (drc_tgt - dsp->vl_drc_db);
            }

            float contour_scale = cfg->loudness_en ? 0.35f : 1.0f;
            float rem_hi = cfg->loudness_en ? 0.0f : 4.0f;
            float rem_delta = st_clampf((dsp->vl_env_db + dsp->vl_gain_db) - cfg->vl_target_db,
                                        -25.0f, rem_hi);
            float raw_eq[ST_NUM_BAND20];
            float sum_eq = 0.0f;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                raw_eq[b] = st_clampf(rem_delta * ST_VOL_EQ_SLOPE_20[b] * contour_scale, -4.5f, 4.5f);
                sum_eq += raw_eq[b];
            }
            float mean_eq = sum_eq / (float)ST_NUM_BAND20;
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float tgt_eq = raw_eq[b] - mean_eq;
                float eq_alpha = (fabsf(tgt_eq) > fabsf(dsp->vl_contour_db[b]))
                                     ? ST_VOL_ALPHA_FAST_20[b]
                                     : ST_VOL_ALPHA_SLOW_20[b];
                dsp->vl_contour_db[b] += eq_alpha * (tgt_eq - dsp->vl_contour_db[b]);
            }
        } else {
            dsp->vl_gain_db = st_flush_denormal(dsp->vl_gain_db + dsp->a_vl_gate_rel * (0.0f - dsp->vl_gain_db));
            dsp->vl_drc_db = st_flush_denormal(dsp->vl_drc_db + dsp->a_vl_gate_rel * (0.0f - dsp->vl_drc_db));
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                dsp->vl_contour_db[b] = st_flush_denormal(
                    dsp->vl_contour_db[b] + ST_VOL_ALPHA_SLOW_20[b] * (0.0f - dsp->vl_contour_db[b]));
            }
        }
        float tot_vl_db = st_clampf(dsp->vl_gain_db + dsp->vl_drc_db, -4.5f, 10.5f);
        vl_dc_lin = expf(tot_vl_db * ST_DB_TO_LN);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            vl_band_lin[b] = expf((tot_vl_db + dsp->vl_contour_db[b]) * ST_DB_TO_LN);
        }
    } else {
        dsp->vl_gain_db = st_flush_denormal(dsp->vl_gain_db + dsp->a_vl_gate_rel * (0.0f - dsp->vl_gain_db));
        dsp->vl_drc_db = st_flush_denormal(dsp->vl_drc_db + dsp->a_vl_gate_rel * (0.0f - dsp->vl_drc_db));
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            dsp->vl_contour_db[b] = st_flush_denormal(
                dsp->vl_contour_db[b] + ST_VOL_ALPHA_SLOW_20[b] * (0.0f - dsp->vl_contour_db[b]));
            vl_band_lin[b] = 1.0f;
        }
    }
    *vl_dc_lin_out = vl_dc_lin;
}

static void stage_iso226_loudness(SpeakerTuneDsp *dsp,
                                  const SpeakerTuneConfig *cfg,
                                  const StSharedTables *tbl,
                                  float *loud_lin) {
    if (cfg->loudness_en) {
        if (!dsp->loud_tgt_valid || fabsf(cfg->sys_vol_db - dsp->loud_last_vol_db) > 0.05f) {
            float l_cur = st_clampf(ST_ISO226_REF_PHON + cfg->sys_vol_db, 28.0f, ST_ISO226_REF_PHON);
            float delta_anchor =
                st_iso226_spl(l_cur, tbl->iso_af[7], tbl->iso_lu[7], tbl->iso_bf[7]) -
                tbl->iso_ref_spl[7];
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                float delta_b =
                    st_iso226_spl(l_cur, tbl->iso_af[b], tbl->iso_lu[b], tbl->iso_bf[b]) -
                    tbl->iso_ref_spl[b];
                float comp_db = (delta_b - delta_anchor) * 0.45f * ST_LOUD_BAND_WT[b];
                dsp->loud_tgt_db[b] = st_clampf(comp_db, -2.0f, 7.5f);
            }
            dsp->loud_last_vol_db = cfg->sys_vol_db;
            dsp->loud_tgt_valid = 1;
        }
    } else {
        dsp->loud_tgt_valid = 0;
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        float tgt_loud = cfg->loudness_en ? dsp->loud_tgt_db[b] : 0.0f;
        dsp->loud_gain_db[b] = st_flush_denormal(dsp->loud_gain_db[b] + dsp->a_loud * (tgt_loud - dsp->loud_gain_db[b]));
        loud_lin[b] = expf(dsp->loud_gain_db[b] * ST_DB_TO_LN);
    }
}

static void stage_intelligent_eq(SpeakerTuneDsp *dsp,
                                 const SpeakerTuneConfig *cfg,
                                 const StSharedTables *tbl,
                                 const HopFeatures *f,
                                 const MiWeights *mi,
                                 float inv_n2,
                                 float *ieq_lin) {
    if (!(cfg->ieq_en && mi->eff_ieq_amount > 0.0f)) {
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            dsp->ieq_gain_db[b] = 0.0f;
            ieq_lin[b] = 1.0f;
        }
        return;
    }

    if (f->gate_open) {
        float max_env = -120.0f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float band_e = f->e_tot[b] * tbl->band_inv_oct[b] * inv_n2;
            float cur_db = ST_LN_TO_DB10 * logf(band_e + ST_EPS_PWR);
            if (!dsp->ieq_init) {
                dsp->ieq_env_db[b] = cur_db;
            } else {
                dsp->ieq_env_db[b] += dsp->a_ieq_env * (cur_db - dsp->ieq_env_db[b]);
            }
            if (dsp->ieq_env_db[b] > max_env) {
                max_env = dsp->ieq_env_db[b];
            }
        }
        dsp->ieq_init = 1;

        const float abs_floor = ST_NOISE_GATE_DB - 10.0f;
        float w_act[ST_NUM_BAND20];
        float w_sum = 0.0f;
        float sum_env = 0.0f;
        float sum_tgt = 0.0f;
        const float *target = dsp->cal.ieq_curves[cfg->ieq_curve_idx];
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float w = (dsp->ieq_env_db[b] >= abs_floor)
                          ? st_clampf((dsp->ieq_env_db[b] - (max_env - 34.0f)) / 16.0f, 0.0f, 1.0f)
                          : 0.0f;
            w_act[b] = w;
            if (w > 1e-4f) {
                w_sum += w;
                sum_env += w * dsp->ieq_env_db[b];
                sum_tgt += w * target[b];
            }
        }

        if (w_sum > 1e-3f) {
            float mean_env = sum_env / w_sum;
            float mean_tgt = sum_tgt / w_sum;
            const float amt_scale = mi->eff_ieq_amount / 16.0f;
            float raw_corr[ST_NUM_BAND20];
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                if (w_act[b] > 1e-4f) {
                    float rel = dsp->ieq_env_db[b] - mean_env;
                    dsp->ieq_rel_est[b] = rel;
                    float err = (target[b] - mean_tgt) - rel;
                    raw_corr[b] = w_act[b] * 4.5f * tanhf((amt_scale * err) / 4.5f);
                } else {
                    dsp->ieq_rel_est[b] = 0.0f;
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
                                ? st_clampf(sm_corr[b] - mean_corr * w_act[b], -4.5f, 4.5f)
                                : 0.0f;
                dsp->ieq_gain_db[b] += dsp->a_ieq_gain * (tgt - dsp->ieq_gain_db[b]);
            }
        } else {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                dsp->ieq_gain_db[b] = st_flush_denormal(
                    dsp->ieq_gain_db[b] + dsp->a_ieq_gain * (0.0f - dsp->ieq_gain_db[b]));
            }
        }
    } else {
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            dsp->ieq_gain_db[b] = st_flush_denormal(
                dsp->ieq_gain_db[b] + dsp->a_ieq_gain * (0.0f - dsp->ieq_gain_db[b]));
        }
    }
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        ieq_lin[b] = expf(dsp->ieq_gain_db[b] * ST_DB_TO_LN);
    }
}

static void stage_dialog_enhancer(SpeakerTuneDsp *dsp,
                                  const SpeakerTuneConfig *cfg,
                                  const HopFeatures *f,
                                  const MiWeights *mi,
                                  float p_speech_raw,
                                  float *de_lin,
                                  float *de_side_lin) {
    if (cfg->de_en && mi->eff_de_amount > 0.0f) {
        if (f->gate_open) {
            float a_de = (p_speech_raw > dsp->de_prob) ? dsp->a_de_att : dsp->a_de_rel;
            dsp->de_prob += a_de * (p_speech_raw - dsp->de_prob);
        } else {
            dsp->de_prob = st_flush_denormal(dsp->de_prob + dsp->a_de_rel * (0.0f - dsp->de_prob));
        }
        const float peak_db = st_clampf(dsp->de_prob * (mi->eff_de_amount / 16.0f) * 7.5f, 0.0f, 7.5f);
        const float duck_prob = st_clampf((dsp->de_prob - 0.35f) / 0.65f, 0.0f, 1.0f);
        const float amt_norm = st_clampf(mi->eff_de_amount / 16.0f, 0.0f, 1.25f);
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            float w_rel = ST_DE_WT_20[b] / ST_DE_WT_MAX;
            float boost_db = peak_db * w_rel;
            de_lin[b] = expf(boost_db * ST_DB_TO_LN);
            float duck_db = (ST_DE_WT_20[b] > 0.15f) ? (-1.5f * duck_prob * amt_norm * w_rel) : 0.0f;
            de_side_lin[b] = expf(duck_db * ST_DB_TO_LN);
        }
    } else {
        dsp->de_prob = st_flush_denormal(dsp->de_prob + dsp->a_de_rel * (0.0f - dsp->de_prob));
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            de_lin[b] = 1.0f;
            de_side_lin[b] = 1.0f;
        }
    }
}

static void stage_apply_spectral_and_virtualizer(SpeakerTuneDsp *dsp,
                                                 const SpeakerTuneConfig *cfg,
                                                 const MiWeights *mi,
                                                 float vl_dc_lin,
                                                 const float *vl_band_lin,
                                                 const float *loud_lin,
                                                 const float *ieq_lin,
                                                 const float *de_lin,
                                                 const float *de_side_lin) {
    const float wet = ((cfg->surr_boost_db > 0.1f) ? 0.060f : 0.040f) *
                      mi->eff_virt_scale * mi->eff_surr_comp_scale;
    const float df = dsp->sample_rate / (float)ST_FFT_SIZE;

    if (!cfg->surr_en && dsp->fdn_active) {
        memset(dsp->fdn_buf, 0, sizeof(dsp->fdn_buf));
        dsp->fdn_pos = 0;
        dsp->fdn_active = 0;
    }

    const StCplx (*restrict r0)[4] = NULL;
    const StCplx (*restrict r1)[4] = NULL;
    const StCplx (*restrict r2)[4] = NULL;
    const StCplx (*restrict r3)[4] = NULL;
    StCplx (*restrict w_slot)[4] = NULL;
    if (cfg->surr_en) {
        dsp->fdn_active = 1;
        int wp = dsp->fdn_pos;
        r0 = dsp->fdn_buf[(wp - ST_FDN_DELAY_HOPS[0]) & 7];
        r1 = dsp->fdn_buf[(wp - ST_FDN_DELAY_HOPS[1]) & 7];
        r2 = dsp->fdn_buf[(wp - ST_FDN_DELAY_HOPS[2]) & 7];
        r3 = dsp->fdn_buf[(wp - ST_FDN_DELAY_HOPS[3]) & 7];
        w_slot = dsp->fdn_buf[wp];
    }

    const float *restrict ao_l = dsp->ao_bin_lin_l[cfg->p_idx];
    const float *restrict ao_r = dsp->ao_bin_lin_r[cfg->p_idx];
    const float *restrict xtc_re = dsp->xtc_s_re[cfg->p_idx];
    const float *restrict xtc_im = dsp->xtc_s_im[cfg->p_idx];

    /* DC bin k=0: apply only broadband Leveler gain (+ SW AO if enabled), keep purely real */
    float dc_ao_l = cfg->ao_en ? ao_l[0] : 1.0f;
    float dc_ao_r = cfg->ao_en ? ao_r[0] : 1.0f;
    dsp->spec[0].l.re *= vl_dc_lin * dc_ao_l;
    dsp->spec[0].l.im = 0.0f;
    dsp->spec[0].r.re *= vl_dc_lin * dc_ao_r;
    dsp->spec[0].r.im = 0.0f;

    for (int k = 1; k < ST_FFT_BINS; ++k) {
        int b = ST_BIN_TO_BAND20[k];
        float g_eq = vl_band_lin[b] * loud_lin[b] * ieq_lin[b];
        float g_de = de_lin[b];
        float g_de_s = de_side_lin[b];

        StCplx lk = dsp->spec[k].l;
        StCplx rk = dsp->spec[k].r;
        float mr = 0.5f * (lk.re + rk.re) * g_eq * g_de;
        float mi_c = 0.5f * (lk.im + rk.im) * g_eq * g_de;
        float sr_in = 0.5f * (lk.re - rk.re) * g_eq * g_de_s;
        float si_in = 0.5f * (lk.im - rk.im) * g_eq * g_de_s;
        float sr = sr_in;
        float si = si_in;

        float amb_lr = 0.0f;
        float amb_li = 0.0f;
        float amb_rr = 0.0f;
        float amb_ri = 0.0f;
        if (cfg->surr_en) {
            float xr = 1.0f + mi->eff_virt_scale * (xtc_re[k] - 1.0f);
            float xi = mi->eff_virt_scale * xtc_im[k];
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
                                          : 0.5f * (1.0f - cosf(ST_PI_F * (f - 240.0f) / 240.0f)));
                float fdn_lp = (f <= 5000.0f)
                                   ? 1.0f
                                   : ((f >= 10000.0f)
                                          ? 0.35f
                                          : 0.675f + 0.325f * cosf(ST_PI_F * (f - 5000.0f) / 5000.0f));
                float fdn_bp = fdn_hp * fdn_lp;
                int q = ST_BIN_TO_QMF77[k];
                StCplx d0 = r0[k][0];
                StCplx d1 = r1[k][1];
                StCplx d2 = r2[k][2];
                StCplx d3 = r3[k][3];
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

                w_slot[k][0].re = st_flush_denormal(ST_FDN_MAT[0][0] * z0r + ST_FDN_MAT[0][1] * z1r +
                                                    ST_FDN_MAT[0][2] * z2r + ST_FDN_MAT[0][3] * z3r + inj_r);
                w_slot[k][0].im = st_flush_denormal(ST_FDN_MAT[0][0] * z0i + ST_FDN_MAT[0][1] * z1i +
                                                    ST_FDN_MAT[0][2] * z2i + ST_FDN_MAT[0][3] * z3i + inj_i);
                w_slot[k][1].re = st_flush_denormal(ST_FDN_MAT[1][0] * z0r + ST_FDN_MAT[1][1] * z1r +
                                                    ST_FDN_MAT[1][2] * z2r + ST_FDN_MAT[1][3] * z3r - inj_r);
                w_slot[k][1].im = st_flush_denormal(ST_FDN_MAT[1][0] * z0i + ST_FDN_MAT[1][1] * z1i +
                                                    ST_FDN_MAT[1][2] * z2i + ST_FDN_MAT[1][3] * z3i - inj_i);
                w_slot[k][2].re = st_flush_denormal(ST_FDN_MAT[2][0] * z0r + ST_FDN_MAT[2][1] * z1r +
                                                    ST_FDN_MAT[2][2] * z2r + ST_FDN_MAT[2][3] * z3r - inj_i);
                w_slot[k][2].im = st_flush_denormal(ST_FDN_MAT[2][0] * z0i + ST_FDN_MAT[2][1] * z1i +
                                                    ST_FDN_MAT[2][2] * z2i + ST_FDN_MAT[2][3] * z3i + inj_r);
                w_slot[k][3].re = st_flush_denormal(ST_FDN_MAT[3][0] * z0r + ST_FDN_MAT[3][1] * z1r +
                                                    ST_FDN_MAT[3][2] * z2r + ST_FDN_MAT[3][3] * z3r + inj_i);
                w_slot[k][3].im = st_flush_denormal(ST_FDN_MAT[3][0] * z0i + ST_FDN_MAT[3][1] * z1i +
                                                    ST_FDN_MAT[3][2] * z2i + ST_FDN_MAT[3][3] * z3i - inj_r);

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
        dsp->spec[k].l.re = (mr + sr + amb_lr) * gl;
        dsp->spec[k].l.im = (mi_c + si + amb_li) * gl;
        dsp->spec[k].r.re = (mr - sr + amb_rr) * gr;
        dsp->spec[k].r.im = (mi_c - si + amb_ri) * gr;
    }
    if (cfg->surr_en) {
        dsp->fdn_pos = (dsp->fdn_pos + 1) & 7;
    }

    /* Ensure Nyquist bin stays purely real */
    dsp->spec[ST_FFT_BINS - 1].l.im = 0.0f;
    dsp->spec[ST_FFT_BINS - 1].r.im = 0.0f;
}

static void stage_mb_compressor(SpeakerTuneDsp *dsp,
                                const SpeakerTuneConfig *cfg,
                                const SpeakerTuneProfile *prof,
                                float inv_n2) {
    if (!cfg->mbc_en) {
        for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
            dsp->mbc_gain_db[g] = 0.0f;
        }
        if (!cfg->hw_offload && fabsf(cfg->volmax_boost_db) > 1e-3f) {
            float volmax_lin = expf(cfg->volmax_boost_db * ST_DB_TO_LN);
            dsp->spec[0].l.re *= volmax_lin;
            dsp->spec[0].r.re *= volmax_lin;
            for (int k = 1; k < ST_FFT_BINS; ++k) {
                dsp->spec[k].l.re *= volmax_lin;
                dsp->spec[k].l.im *= volmax_lin;
                dsp->spec[k].r.re *= volmax_lin;
                dsp->spec[k].r.im *= volmax_lin;
            }
        }
        return;
    }

    const float *restrict ao_l = dsp->ao_bin_lin_l[cfg->p_idx];
    const float *restrict ao_r = dsp->ao_bin_lin_r[cfg->p_idx];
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
        StCplx lk = dsp->spec[k].l;
        StCplx rk = dsp->spec[k].r;
        float wl = sc_ao ? (ao_l[k] * ao_l[k]) : 1.0f;
        float wr = sc_ao ? (ao_r[k] * ao_r[k]) : 1.0f;
        int g = band_to_grp[ST_BIN_TO_BAND20[k]];
        grp_el[g] += w_bin * (lk.re * lk.re + lk.im * lk.im) * wl;
        grp_er[g] += w_bin * (rk.re * rk.re + rk.im * rk.im) * wr;
    }

    float mbc_lin[ST_MAX_MBC_GROUPS];
    const float volmax_lin = cfg->hw_offload ? 1.0f : expf(cfg->volmax_boost_db * ST_DB_TO_LN);
    for (int g = 0; g < gc; ++g) {
        const SpeakerTuneMbcGroup *mg = &prof->mbc_groups[g];
        float p_pk = fmaxf(grp_el[g], grp_er[g]) * (4.0f * inv_n2);
        float lvl_db = ST_LN_TO_DB10 * logf(p_pk + ST_EPS_PWR) + cfg->volmax_boost_db;
        float gr_tgt = soft_knee_gr_db(lvl_db, mg->threshold_db, mg->ratio, 6.0f);
        float alpha = (gr_tgt < dsp->mbc_gain_db[g])
                          ? dsp->mbc_a_att[cfg->p_idx][g]
                          : dsp->mbc_a_rel[cfg->p_idx][g];
        dsp->mbc_gain_db[g] += alpha * (gr_tgt - dsp->mbc_gain_db[g]);
        mbc_lin[g] = expf((dsp->mbc_gain_db[g] + mg->makeup_db) * ST_DB_TO_LN) * volmax_lin;
    }

    dsp->spec[0].l.re *= mbc_lin[band_to_grp[0]];
    dsp->spec[0].r.re *= mbc_lin[band_to_grp[0]];
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float gm = mbc_lin[band_to_grp[ST_BIN_TO_BAND20[k]]];
        dsp->spec[k].l.re *= gm;
        dsp->spec[k].l.im *= gm;
        dsp->spec[k].r.re *= gm;
        dsp->spec[k].r.im *= gm;
    }
}

static void stage_multiband_regulator(SpeakerTuneDsp *dsp,
                                      const SpeakerTuneConfig *cfg,
                                      const SpeakerTuneProfile *prof,
                                      float inv_n2) {
    if (!cfg->reg_en) {
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            dsp->reg_gr_db[b] = st_flush_denormal(
                dsp->reg_gr_db[b] + dsp->a_reg_rel * (0.0f - dsp->reg_gr_db[b]));
        }
        return;
    }

    float e_rl[ST_NUM_BAND20];
    float e_rr[ST_NUM_BAND20];
    memset(e_rl, 0, sizeof(e_rl));
    memset(e_rr, 0, sizeof(e_rr));
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float w_bin = (k == ST_FFT_BINS - 1) ? 1.0f : 2.0f;
        StCplx lk = dsp->spec[k].l;
        StCplx rk = dsp->spec[k].r;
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
            grp_el[chosen] += e_rl[b] * expf((vol_off + ao_l_off) * (2.0f * ST_DB_TO_LN));
            grp_er[chosen] += e_rr[b] * expf((vol_off + ao_r_off) * (2.0f * ST_DB_TO_LN));
        }
        float grp_net_db[ST_MAX_MBC_GROUPS];
        for (int g = 0; g < gc; ++g) {
            const SpeakerTuneMbcGroup *mg = &prof->mbc_groups[g];
            float p_pk = fmaxf(grp_el[g], grp_er[g]) * (2.0f * inv_n2);
            float lvl_db = ST_LN_TO_DB10 * logf(p_pk + ST_EPS_PWR);
            float gr_tgt = soft_knee_gr_db(lvl_db, mg->threshold_db, mg->ratio, 6.0f);
            grp_net_db[g] = gr_tgt + mg->makeup_db;
        }
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            mbc_off[b] = grp_net_db[band_to_grp[b]];
        }
    }

    const float slope = st_clampf(prof->reg_slope, 0.0f, 1.0f);
    const float timbre = st_clampf(prof->reg_timbre_pres, 0.0f, 1.0f);
    float gr_raw[ST_NUM_BAND20];
    float gr_min_coupled = 0.0f;
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        float l_db_l = ST_LN_TO_DB10 * logf(e_rl[b] * (2.0f * inv_n2) + ST_EPS_PWR) + vol_off;
        float l_db_r = ST_LN_TO_DB10 * logf(e_rr[b] * (2.0f * inv_n2) + ST_EPS_PWR) + vol_off;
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
        float alpha = (gr_tgt < dsp->reg_gr_db[b]) ? dsp->a_reg_att : dsp->a_reg_rel;
        dsp->reg_gr_db[b] = st_clampf(dsp->reg_gr_db[b] + alpha * (gr_tgt - dsp->reg_gr_db[b]),
                                      -48.0f, 0.0f);
        reg_lin[b] = expf(dsp->reg_gr_db[b] * ST_DB_TO_LN);
    }

    dsp->spec[0].l.re *= reg_lin[0];
    dsp->spec[0].r.re *= reg_lin[0];
    for (int k = 1; k < ST_FFT_BINS; ++k) {
        float g = reg_lin[ST_BIN_TO_BAND20[k]];
        dsp->spec[k].l.re *= g;
        dsp->spec[k].l.im *= g;
        dsp->spec[k].r.re *= g;
        dsp->spec[k].r.im *= g;
    }
}

static void synthesize_stft_hop(SpeakerTuneDsp *dsp, const StSharedTables *tbl) {
    /* Inverse pack & IFFT */
    dsp->fft_buf[0].re = dsp->spec[0].l.re;
    dsp->fft_buf[0].im = dsp->spec[0].r.re;
    dsp->fft_buf[ST_FFT_HOP].re = dsp->spec[ST_FFT_HOP].l.re;
    dsp->fft_buf[ST_FFT_HOP].im = dsp->spec[ST_FFT_HOP].r.re;
    for (int k = 1; k < ST_FFT_HOP; ++k) {
        StCplx yl = dsp->spec[k].l;
        StCplx yr = dsp->spec[k].r;
        dsp->fft_buf[k].re = yl.re - yr.im;
        dsp->fft_buf[k].im = yl.im + yr.re;
        dsp->fft_buf[ST_FFT_SIZE - k].re = yl.re + yr.im;
        dsp->fft_buf[ST_FFT_SIZE - k].im = -yl.im + yr.re;
    }
    st_fft_radix2(dsp->fft_buf, 1);

    /* Synthesis window + OLA emit first half (512 samples) & save second half */
    for (int n = 0; n < ST_FFT_HOP; ++n) {
        float y0l = dsp->ola_l[n] + tbl->window[n] * dsp->fft_buf[n].re;
        float y0r = dsp->ola_r[n] + tbl->window[n] * dsp->fft_buf[n].im;

        dsp->out_ring_l[dsp->out_tail] = y0l;
        dsp->out_ring_r[dsp->out_tail] = y0r;
        dsp->out_tail = (dsp->out_tail + 1) & ST_RING_MASK;
        dsp->out_count++;

        dsp->ola_l[n] = st_flush_denormal(tbl->window[n + ST_FFT_HOP] * dsp->fft_buf[n + ST_FFT_HOP].re);
        dsp->ola_r[n] = st_flush_denormal(tbl->window[n + ST_FFT_HOP] * dsp->fft_buf[n + ST_FFT_HOP].im);
    }

    /* Slide second half of input FIFO to first half */
    memmove(dsp->in_fifo_l, dsp->in_fifo_l + ST_FFT_HOP, ST_FFT_HOP * sizeof(float));
    memmove(dsp->in_fifo_r, dsp->in_fifo_r + ST_FFT_HOP, ST_FFT_HOP * sizeof(float));
    dsp->in_pos = ST_FFT_HOP;
}

static void process_stft_hop(SpeakerTuneDsp *dsp, const SpeakerTuneConfig *cfg) {
    const SpeakerTuneProfile *prof = &dsp->cal.profiles[cfg->p_idx];
    const StSharedTables *tbl = dsp->tables;
    const float inv_n2 = 1.0f / ((float)ST_FFT_SIZE * (float)ST_FFT_SIZE);
    const int any_mi = (prof->mi_de_steering || prof->mi_vl_steering ||
                        prof->mi_ieq_steering || prof->mi_surr_comp_steering ||
                        prof->mi_virt_steering);

    HopFeatures feat;
    analyze_stft_frame(dsp, tbl, inv_n2, &feat);

    float p_speech_raw = 0.0f;
    if ((cfg->de_en || any_mi) && feat.gate_open) {
        p_speech_raw = compute_speech_features(dsp, &feat, inv_n2);
    }

    MiWeights mi;
    compute_mi_steering(dsp, cfg, prof, tbl, &feat, p_speech_raw, inv_n2, any_mi, &mi);

    float vl_dc_lin = 1.0f;
    float vl_band_lin[ST_NUM_BAND20];
    float loud_lin[ST_NUM_BAND20];
    float ieq_lin[ST_NUM_BAND20];
    float de_lin[ST_NUM_BAND20];
    float de_side_lin[ST_NUM_BAND20];

    stage_volume_leveler(dsp, cfg, &feat, &mi, &vl_dc_lin, vl_band_lin);
    stage_iso226_loudness(dsp, cfg, tbl, loud_lin);
    stage_intelligent_eq(dsp, cfg, tbl, &feat, &mi, inv_n2, ieq_lin);
    stage_dialog_enhancer(dsp, cfg, &feat, &mi, p_speech_raw, de_lin, de_side_lin);

    stage_apply_spectral_and_virtualizer(dsp, cfg, &mi, vl_dc_lin, vl_band_lin,
                                         loud_lin, ieq_lin, de_lin, de_side_lin);
    stage_mb_compressor(dsp, cfg, prof, inv_n2);
    stage_multiband_regulator(dsp, cfg, prof, inv_n2);

    synthesize_stft_hop(dsp, tbl);
}

void st_dsp_init(SpeakerTuneDsp *dsp, float sample_rate) {
    dsp->tables = st_tables_get();
    float fs = (sample_rate > 0.0f) ? sample_rate : ST_FS_HZ;
    dsp->sample_rate = fs;
    float dt_hop = (float)ST_FFT_HOP / fs;
    float dt_smp = 1.0f / fs;

    dsp->a_vl_att = st_time_coeff(dt_hop, 0.250f);
    dsp->a_vl_rel = st_time_coeff(dt_hop, 0.800f);
    dsp->a_vl_gate_rel = st_time_coeff(dt_hop, 0.250f);
    dsp->a_vl_mom = st_time_coeff(dt_hop, 0.400f);
    dsp->a_vl_st = st_time_coeff(dt_hop, 3.000f);
    dsp->a_loud = st_time_coeff(dt_hop, 0.035f);
    dsp->a_ieq_env = st_time_coeff(dt_hop, 0.500f);
    dsp->a_ieq_gain = st_time_coeff(dt_hop, 0.250f);
    dsp->a_de_att = st_time_coeff(dt_hop, 0.080f);
    dsp->a_de_rel = st_time_coeff(dt_hop, 0.250f);
    dsp->a_de_fast = st_time_coeff(dt_hop, 0.020f);
    dsp->a_de_slow = st_time_coeff(dt_hop, 0.065f);
    dsp->a_de_mod = st_time_coeff(dt_hop, 0.300f);
    dsp->a_sp_psd = st_time_coeff(dt_hop, 0.080f);
    dsp->a_mi = st_time_coeff(dt_hop, 1.800f);
    dsp->a_reg_att = st_time_coeff(dt_hop, 0.005f);
    dsp->a_reg_rel = st_time_coeff(dt_hop, 0.120f);
    dsp->a_lim_rel = st_time_coeff(dt_smp, 0.030f);

    st_dsp_reset(dsp);
}

void st_dsp_precompute(SpeakerTuneDsp *dsp) {
    const float df = dsp->sample_rate / (float)ST_FFT_SIZE;
    const float dt_hop = (float)ST_FFT_HOP / dsp->sample_rate;

    for (int p = 0; p < ST_NUM_PROFILES; ++p) {
        const SpeakerTuneProfile *pt = &dsp->cal.profiles[p];
        if (pt->ao_enable) {
            for (int k = 0; k < ST_FFT_BINS; ++k) {
                float f = (float)k * df;
                float dbl = st_interp_log_20band(f, pt->ao_db_l);
                float dbr = st_interp_log_20band(f, pt->ao_db_r);
                dsp->ao_bin_lin_l[p][k] = expf(dbl * ST_DB_TO_LN);
                dsp->ao_bin_lin_r[p][k] = expf(dbr * ST_DB_TO_LN);
            }
        } else {
            for (int k = 0; k < ST_FFT_BINS; ++k) {
                dsp->ao_bin_lin_l[p][k] = 1.0f;
                dsp->ao_bin_lin_r[p][k] = 1.0f;
            }
        }
        precompute_xtc_tables(dsp, p, df);
        for (int g = 0; g < ST_MAX_MBC_GROUPS; ++g) {
            dsp->mbc_a_att[p][g] = st_time_coeff(dt_hop, pt->mbc_groups[g].attack_s);
            dsp->mbc_a_rel[p][g] = st_time_coeff(dt_hop, pt->mbc_groups[g].release_s);
        }
    }
}

void st_dsp_reset(SpeakerTuneDsp *dsp) {
    memset(dsp->in_fifo_l, 0, sizeof(dsp->in_fifo_l));
    memset(dsp->in_fifo_r, 0, sizeof(dsp->in_fifo_r));
    dsp->in_pos = ST_FFT_HOP;

    memset(dsp->ola_l, 0, sizeof(dsp->ola_l));
    memset(dsp->ola_r, 0, sizeof(dsp->ola_r));

    /* Pre-fill 512 zeros so causal I/O stays aligned across 1024-sample WOLA delay */
    memset(dsp->out_ring_l, 0, sizeof(dsp->out_ring_l));
    memset(dsp->out_ring_r, 0, sizeof(dsp->out_ring_r));
    dsp->out_head = 0;
    dsp->out_tail = ST_FFT_HOP;
    dsp->out_count = ST_FFT_HOP;

    dsp->vl_env_db = -30.0f;
    dsp->vl_gain_db = 0.0f;
    dsp->vl_drc_db = 0.0f;
    dsp->vl_mom_pwr = 1e-6f;
    dsp->vl_st_db = -30.0f;
    dsp->vl_quiet_hops = 0;
    dsp->vl_init = 0;
    memset(dsp->vl_contour_db, 0, sizeof(dsp->vl_contour_db));

    memset(dsp->loud_tgt_db, 0, sizeof(dsp->loud_tgt_db));
    memset(dsp->loud_gain_db, 0, sizeof(dsp->loud_gain_db));
    dsp->loud_last_vol_db = 1.0f;
    dsp->loud_tgt_valid = 0;

    memset(dsp->ieq_env_db, 0, sizeof(dsp->ieq_env_db));
    memset(dsp->ieq_gain_db, 0, sizeof(dsp->ieq_gain_db));
    memset(dsp->ieq_rel_est, 0, sizeof(dsp->ieq_rel_est));
    dsp->ieq_init = 0;

    dsp->de_prob = 0.0f;
    dsp->de_env_fast = -40.0f;
    dsp->de_env_slow = -40.0f;
    dsp->de_mod_db = 0.0f;
    memset(dsp->sp_psd, 0, sizeof(dsp->sp_psd));
    dsp->de_env_init = 0;

    memset(dsp->mi_prev_band_db, 0, sizeof(dsp->mi_prev_band_db));
    dsp->mi_prev_init = 0;
    dsp->mi_w_voice = 0.25f;
    dsp->mi_w_music = 0.45f;
    dsp->mi_w_movie = 0.30f;

    memset(dsp->mbc_gain_db, 0, sizeof(dsp->mbc_gain_db));
    memset(dsp->reg_gr_db, 0, sizeof(dsp->reg_gr_db));
    dsp->lim_gain = 1.0f;
    dsp->was_bypass = 0;
    dsp->fdn_pos = 0;
    dsp->fdn_active = 0;
    memset(dsp->fdn_buf, 0, sizeof(dsp->fdn_buf));
}

void st_dsp_process_block(SpeakerTuneDsp *dsp,
                          const SpeakerTuneConfig *cfg,
                          const float *in_l,
                          const float *in_r,
                          float *out_l,
                          float *out_r,
                          unsigned long sample_count) {
    int all_off = (!cfg->vl_en && !cfg->loudness_en && !cfg->ieq_en && !cfg->de_en &&
                   !cfg->surr_en && !cfg->mbc_en && !cfg->reg_en &&
                   (cfg->hw_offload || (!cfg->ao_en && fabsf(cfg->volmax_boost_db) < 1e-3f)));
    if (all_off) {
        if (out_l != in_l) {
            memcpy(out_l, in_l, sample_count * sizeof(float));
        }
        if (out_r != in_r) {
            memcpy(out_r, in_r, sample_count * sizeof(float));
        }
        dsp->was_bypass = 1;
        return;
    }

    StDenormalGuard dn_guard = st_denormal_enter();

    if (dsp->was_bypass) {
        st_dsp_reset(dsp);
    }

    for (unsigned long i = 0; i < sample_count; ++i) {
        float xl = isfinite(in_l[i]) ? in_l[i] : 0.0f;
        float xr = isfinite(in_r[i]) ? in_r[i] : 0.0f;

        dsp->in_fifo_l[dsp->in_pos] = xl;
        dsp->in_fifo_r[dsp->in_pos] = xr;
        dsp->in_pos++;

        if (dsp->in_pos == ST_FFT_SIZE) {
            process_stft_hop(dsp, cfg);
        }

        float yl = 0.0f;
        float yr = 0.0f;
        if (dsp->out_count > 0) {
            yl = dsp->out_ring_l[dsp->out_head];
            yr = dsp->out_ring_r[dsp->out_head];
            dsp->out_head = (dsp->out_head + 1) & ST_RING_MASK;
            dsp->out_count--;
        }

        /* Per-sample instant-attack / 30 ms release safety limiter + hard guard */
        float peak = fmaxf(fabsf(yl), fabsf(yr));
        float tgt_gain = (peak > ST_LIMITER_CEIL) ? (ST_LIMITER_CEIL / peak) : 1.0f;
        if (tgt_gain < dsp->lim_gain) {
            dsp->lim_gain = tgt_gain;
        } else {
            dsp->lim_gain += dsp->a_lim_rel * (tgt_gain - dsp->lim_gain);
        }

        out_l[i] = st_clampf(yl * dsp->lim_gain, -ST_HARD_CEIL, ST_HARD_CEIL);
        out_r[i] = st_clampf(yr * dsp->lim_gain, -ST_HARD_CEIL, ST_HARD_CEIL);
    }

    st_denormal_leave(dn_guard);
}
