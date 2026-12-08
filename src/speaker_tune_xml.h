/* XML calibration schema parser for speaker-tune.
 *
 * Calibration files store gains and thresholds in fixed-point 1/16 dB units,
 * compression ratios as Q15 inverse slopes (`32768 / val`), and time
 * constants (`attack_s` / `release_s`) in milliseconds.
 */
#ifndef SPEAKER_TUNE_XML_H
#define SPEAKER_TUNE_XML_H

#include "speaker_tune_tables.h"

#define ST_MAX_MBC_GROUPS 4
#define ST_MAX_IEQ_CURVES 8
#define ST_MAX_PRESETS    64

typedef struct {
    int xover_band_idx;
    float threshold_db;
    float ratio;
    float attack_s;
    float release_s;
    float makeup_db;
} SpeakerTuneMbcGroup;

typedef struct {
    int vl_enable;
    int vl_drc_enable;
    float vl_amount;
    float vl_target_db;
    int ieq_enable;
    float ieq_amount;
    int ieq_curve_idx;
    int de_enable;
    float de_amount;
    int surr_enable;
    float surr_boost_db;
    float virt_spk_angle_deg;
    int mi_de_steering;
    int mi_vl_steering;
    int mi_ieq_steering;
    int mi_surr_comp_steering;
    int mi_virt_steering;
    int reg_enable;
    float volmax_boost_db;
    int ao_enable;
    float ao_db_l[ST_NUM_BAND20];
    float ao_db_r[ST_NUM_BAND20];
    float reg_th_high_db[ST_NUM_BAND20];
    float reg_th_low_db[ST_NUM_BAND20];
    int reg_isolated[ST_NUM_BAND20];
    float reg_timbre_pres;
    float reg_slope;
    float reg_relaxation_db;
    int mbc_enable;
    int mbc_group_count;
    SpeakerTuneMbcGroup mbc_groups[ST_MAX_MBC_GROUPS];
} SpeakerTuneProfile;

typedef struct {
    float ieq_curves[ST_MAX_IEQ_CURVES][ST_NUM_BAND20];
    char ieq_curve_names[ST_MAX_IEQ_CURVES][32];
    int ieq_count;
    SpeakerTuneProfile profiles[ST_NUM_PROFILES];
    int loaded;
} SpeakerTuneCalibration;

/* Parse speaker calibration XML for the requested endpoint and operating_mode.
 * Always initializes `out` to neutral defaults before parsing.
 * Returns 0 if the requested endpoint+mode yielded at least one profile, else -1.
 */
int speaker_tune_xml_load(const char *path,
                   const char *endpoint,
                   const char *mode,
                   SpeakerTuneCalibration *out);

#endif /* SPEAKER_TUNE_XML_H */
