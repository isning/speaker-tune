/*
 * Universal Linux Speaker Tune LADSPA v1.1 Plugin Adapter
 *
 * Exposes `speaker_tune_speaker`, `speaker_tune_headphone`, and generic
 * `speaker_tune` LADSPA descriptors backed by the device-independent DSP core
 * (`speaker_tune_dsp.h`) and runtime XML calibration parser (`speaker_tune_xml.h`).
 */

#include <math.h>
#include <stdlib.h>

#include "ladspa_abi.h"
#include "speaker_tune_dsp.h"
#include "speaker_tune_fft.h"
#include "speaker_tune_xml.h"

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

#define NUM_DESCRIPTORS   3
#define DEFAULT_XML_PATH  "/etc/speaker-tune/calibration.xml"

typedef struct {
    const char *endpoint;
    const char *primary_env;
} DescriptorRole;

typedef struct {
    SpeakerTuneDsp dsp;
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
} SpeakerTuneInstance;

static SpeakerTuneConfig resolve_config(const SpeakerTuneInstance *st) {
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
    const SpeakerTuneProfile *p = &st->dsp.cal.profiles[p_idx];
    int hw_offload = 0;
    if (st->port_hw_offload && isfinite(*st->port_hw_offload)) {
        hw_offload = ((int)lrintf(*st->port_hw_offload) > 0) ? 1 : 0;
    }

    int vol_fb_active = (st->port_sys_vol_db && isfinite(*st->port_sys_vol_db) && *st->port_sys_vol_db <= 0.5f);
    float sys_vol_db = vol_fb_active ? st_clampf(*st->port_sys_vol_db, -96.0f, 0.0f) : 0.0f;
    int loudness_en = (p_idx != 0 && vol_fb_active && sys_vol_db < -1.0f) ? 1 : 0;

    int ieq_idx = p->ieq_curve_idx;
    if (ieq_idx < 0 || ieq_idx >= st->dsp.cal.ieq_count) {
        ieq_idx = 0;
    }

    SpeakerTuneConfig cfg = {
        .p_idx = p_idx,
        .vl_en = p->vl_enable,
        .vl_drc_en = p->vl_drc_enable,
        .vl_amount = p->vl_amount,
        .vl_target_db = p->vl_target_db,
        .ieq_en = (p->ieq_enable && st->dsp.cal.ieq_count > 0),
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

static const DescriptorRole g_roles[NUM_DESCRIPTORS] = {
    { "internal_speaker", "SPEAKER_TUNE_SPEAKER_XML" },
    { "headphone", "SPEAKER_TUNE_HEADPHONE_XML" },
    { NULL, "SPEAKER_TUNE_XML" },
};

static LADSPA_Handle st_instantiate(const LADSPA_Descriptor *descriptor,
                                    unsigned long sample_rate) {
    st_tables_init();

    SpeakerTuneInstance *st = (SpeakerTuneInstance *)calloc(1, sizeof(SpeakerTuneInstance));
    if (!st) {
        return NULL;
    }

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

    float fs = (sample_rate > 0) ? (float)sample_rate : ST_FS_HZ;
    st_dsp_init(&st->dsp, fs);
    speaker_tune_xml_load(xml_path, endpoint, mode, &st->dsp.cal);
    st_dsp_precompute(&st->dsp);
    st_dsp_reset(&st->dsp);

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
    st_dsp_reset(&st->dsp);
}

static void st_run(LADSPA_Handle instance, unsigned long sample_count) {
    SpeakerTuneInstance *st = (SpeakerTuneInstance *)instance;
    if (!st || !st->in_l || !st->in_r || !st->out_l || !st->out_r || sample_count == 0) {
        return;
    }

    SpeakerTuneConfig cfg = resolve_config(st);
    st_dsp_process_block(&st->dsp, &cfg, st->in_l, st->in_r, st->out_l, st->out_r, sample_count);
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

ST_EXPORT const LADSPA_Descriptor *ladspa_descriptor(unsigned long index) {
    return (index < NUM_DESCRIPTORS) ? &g_descriptors[index] : NULL;
}
