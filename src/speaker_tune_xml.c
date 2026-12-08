#include "speaker_tune_xml.h"

#include <expat.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XML_DB_SCALE 16.0f

typedef struct {
    char name[48];
    int values[ST_NUM_BAND20];
} XmlPreset20;

typedef struct {
    SpeakerTuneCalibration *cal;
    const char *req_endpoint;
    const char *req_mode;

    XmlPreset20 presets[ST_MAX_PRESETS];
    int preset_count;

    int depth;
    int in_constant;
    int in_endpoint;
    int ep_depth;
    int prof_idx; /* 0..5, or -1 */
    int prof_depth;
    int sec_kind; /* 0=none, 1=tuning-cp, 2=tuning-vlldp */
    int sec_depth;
    int sub_kind; /* 0=none, 1=ao-bands, 2=regulator-tuning, 3=mb-compressor-tuning */
    int sub_depth;

    int have_ch0;
    int have_ch1;
    int matched_profiles;
} XmlParseCtx;

static const char *const k_profile_names[ST_NUM_PROFILES] = {
    "off", "movie", "dynamic", "music", "game", "voice"
};

static int profile_index(const char *name) {
    if (!name) {
        return -1;
    }
    for (int i = 0; i < ST_NUM_PROFILES; ++i) {
        if (strcmp(name, k_profile_names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

static const char *attr_get(const char **atts, const char *key) {
    for (int i = 0; atts && atts[i]; i += 2) {
        if (strcmp(atts[i], key) == 0) {
            return atts[i + 1];
        }
    }
    return NULL;
}

static int parse_csv_ints(const char *raw, int *dst, int max_count) {
    if (!raw) {
        return 0;
    }
    int count = 0;
    const char *p = raw;
    while (*p && count < max_count) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') {
            ++p;
        }
        if (!*p) {
            break;
        }
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        dst[count++] = (int)v;
        p = end;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    return (*p == '\0') ? count : -count;
}

static void add_preset(XmlParseCtx *ctx, const char *name, const int *vals) {
    if (!name || !*name) {
        return;
    }
    for (int i = 0; i < ctx->preset_count; ++i) {
        if (strcmp(ctx->presets[i].name, name) == 0) {
            memcpy(ctx->presets[i].values, vals, ST_NUM_BAND20 * sizeof(int));
            return;
        }
    }
    if (ctx->preset_count < ST_MAX_PRESETS) {
        XmlPreset20 *dst = &ctx->presets[ctx->preset_count++];
        snprintf(dst->name, sizeof(dst->name), "%s", name);
        memcpy(dst->values, vals, ST_NUM_BAND20 * sizeof(int));
    }
}

static const XmlPreset20 *find_preset(const XmlParseCtx *ctx, const char *name) {
    if (!name) {
        return NULL;
    }
    for (int i = 0; i < ctx->preset_count; ++i) {
        if (strcmp(ctx->presets[i].name, name) == 0) {
            return &ctx->presets[i];
        }
    }
    return NULL;
}

static int ensure_ieq_curve(XmlParseCtx *ctx, const char *name, const int *raw_vals) {
    SpeakerTuneCalibration *cal = ctx->cal;
    if (name && *name) {
        for (int i = 0; i < cal->ieq_count; ++i) {
            if (strcmp(cal->ieq_curve_names[i], name) == 0) {
                return i;
            }
        }
    }
    const int *vals = raw_vals;
    if (!vals && name) {
        const XmlPreset20 *p = find_preset(ctx, name);
        if (p) {
            vals = p->values;
        }
    }
    if (!vals || cal->ieq_count >= ST_MAX_IEQ_CURVES) {
        return 0;
    }
    int idx = cal->ieq_count++;
    snprintf(cal->ieq_curve_names[idx], sizeof(cal->ieq_curve_names[idx]), "%s",
             (name && *name) ? name : "custom");
    float sum = 0.0f;
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        float db = (float)vals[b] / XML_DB_SCALE;
        cal->ieq_curves[idx][b] = db;
        sum += db;
    }
    float mean = sum / (float)ST_NUM_BAND20;
    for (int b = 0; b < ST_NUM_BAND20; ++b) {
        cal->ieq_curves[idx][b] -= mean;
    }
    return idx;
}

static int resolve_array20_ints(const XmlParseCtx *ctx, const char **atts, int *out_vals) {
    const char *raw = attr_get(atts, "value");
    if (!raw) {
        raw = attr_get(atts, "target");
    }
    if (raw) {
        return parse_csv_ints(raw, out_vals, ST_NUM_BAND20) == ST_NUM_BAND20;
    }
    const char *pname = attr_get(atts, "preset");
    const XmlPreset20 *p = find_preset(ctx, pname);
    if (p) {
        memcpy(out_vals, p->values, ST_NUM_BAND20 * sizeof(int));
        return 1;
    }
    return 0;
}

static void init_defaults(SpeakerTuneCalibration *out) {
    memset(out, 0, sizeof(*out));
    for (int p = 0; p < ST_NUM_PROFILES; ++p) {
        SpeakerTuneProfile *pt = &out->profiles[p];
        pt->vl_target_db = -20.0f;
        pt->virt_spk_angle_deg = 10.0f;
        pt->reg_timbre_pres = 0.75f;
        pt->reg_slope = 1.0f;
        for (int b = 0; b < ST_NUM_BAND20; ++b) {
            pt->reg_th_low_db[b] = -12.0f;
            pt->reg_th_high_db[b] = 0.0f;
        }
    }
}

static void handle_constant_elem(XmlParseCtx *ctx, const char *name, const char **atts) {
    const char *raw = attr_get(atts, "target");
    if (!raw) {
        raw = attr_get(atts, "value");
    }
    if (!raw) {
        return;
    }
    int vals[ST_NUM_BAND20];
    if (parse_csv_ints(raw, vals, ST_NUM_BAND20) == ST_NUM_BAND20) {
        add_preset(ctx, name, vals);
        if (strncmp(name, "ieq_", 4) == 0) {
            ensure_ieq_curve(ctx, name, vals);
        }
    }
}

static void handle_tuning_cp(XmlParseCtx *ctx, const char *name, const char **atts) {
    SpeakerTuneProfile *pt = &ctx->cal->profiles[ctx->prof_idx];
    const char *vstr = attr_get(atts, "value");
    if (strcmp(name, "ieq-bands-set") == 0) {
        const char *preset = attr_get(atts, "preset");
        const char *inline_vals = attr_get(atts, "value");
        if (!inline_vals) {
            inline_vals = attr_get(atts, "target");
        }
        int vals[ST_NUM_BAND20];
        if (inline_vals && parse_csv_ints(inline_vals, vals, ST_NUM_BAND20) == ST_NUM_BAND20) {
            pt->ieq_curve_idx = ensure_ieq_curve(ctx, preset ? preset : k_profile_names[ctx->prof_idx], vals);
        } else if (preset) {
            pt->ieq_curve_idx = ensure_ieq_curve(ctx, preset, NULL);
        }
        return;
    }
    if (!vstr) {
        return;
    }
    int iv = (int)strtol(vstr, NULL, 10);
    if (strcmp(name, "volume-leveler-enable") == 0) {
        pt->vl_enable = (iv != 0);
    } else if (strcmp(name, "volume-leveler-drc-enable") == 0) {
        pt->vl_drc_enable = (iv != 0);
    } else if (strcmp(name, "volume-leveler-amount") == 0) {
        pt->vl_amount = (float)iv;
    } else if (strcmp(name, "volume-leveler-in-target") == 0) {
        pt->vl_target_db = (float)iv / XML_DB_SCALE;
    } else if (strcmp(name, "ieq-enable") == 0) {
        pt->ieq_enable = (iv != 0);
    } else if (strcmp(name, "ieq-amount") == 0) {
        pt->ieq_amount = (float)iv;
    } else if (strcmp(name, "dialog-enhancer-enable") == 0) {
        pt->de_enable = (iv != 0);
    } else if (strcmp(name, "dialog-enhancer-amount") == 0) {
        pt->de_amount = (float)iv;
    } else if (strcmp(name, "output-mode-partial-surround-virtualizer-enable") == 0) {
        pt->surr_enable = (iv != 0);
    } else if (strcmp(name, "surround-boost") == 0) {
        pt->surr_boost_db = (float)iv / XML_DB_SCALE;
    } else if (strcmp(name, "virtualizer-front-speaker-angle") == 0) {
        float ang = (float)iv;
        pt->virt_spk_angle_deg = (ang < 5.0f) ? 5.0f : ((ang > 45.0f) ? 45.0f : ang);
    } else if (strcmp(name, "mi-dialog-enhancer-steering-enable") == 0) {
        pt->mi_de_steering = (iv != 0);
    } else if (strcmp(name, "mi-dv-leveler-steering-enable") == 0) {
        pt->mi_vl_steering = (iv != 0);
    } else if (strcmp(name, "mi-ieq-steering-enable") == 0) {
        pt->mi_ieq_steering = (iv != 0);
    } else if (strcmp(name, "mi-surround-compressor-steering-enable") == 0) {
        pt->mi_surr_comp_steering = (iv != 0);
    } else if (strcmp(name, "mi-virt-steering-enable") == 0) {
        pt->mi_virt_steering = (iv != 0);
    } else if (strcmp(name, "volmax-boost") == 0) {
        pt->volmax_boost_db = (float)iv / XML_DB_SCALE;
    } else if (strcmp(name, "regulator-relaxation-amount") == 0) {
        float v = (float)iv / XML_DB_SCALE;
        pt->reg_relaxation_db = (v < 0.0f) ? 0.0f : ((v > 12.0f) ? 12.0f : v);
    }
}

static void handle_tuning_vlldp(XmlParseCtx *ctx, const char *name, const char **atts) {
    SpeakerTuneProfile *pt = &ctx->cal->profiles[ctx->prof_idx];
    if (ctx->sub_kind == 1) { /* audio-optimizer-bands */
        int vals[ST_NUM_BAND20];
        if (strcmp(name, "ch_00") == 0 && resolve_array20_ints(ctx, atts, vals)) {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                pt->ao_db_l[b] = (float)vals[b] / XML_DB_SCALE;
            }
            ctx->have_ch0 = 1;
        } else if (strcmp(name, "ch_01") == 0 && resolve_array20_ints(ctx, atts, vals)) {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                pt->ao_db_r[b] = (float)vals[b] / XML_DB_SCALE;
            }
            ctx->have_ch1 = 1;
        }
        return;
    }
    if (ctx->sub_kind == 2) { /* regulator-tuning */
        int vals[ST_NUM_BAND20];
        if (strcmp(name, "threshold_high") == 0 && resolve_array20_ints(ctx, atts, vals)) {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                pt->reg_th_high_db[b] = (float)vals[b] / XML_DB_SCALE;
            }
        } else if (strcmp(name, "threshold_low") == 0 && resolve_array20_ints(ctx, atts, vals)) {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                pt->reg_th_low_db[b] = (float)vals[b] / XML_DB_SCALE;
            }
        } else if (strcmp(name, "isolated_band") == 0 && resolve_array20_ints(ctx, atts, vals)) {
            for (int b = 0; b < ST_NUM_BAND20; ++b) {
                pt->reg_isolated[b] = (vals[b] != 0);
            }
        }
        return;
    }
    if (ctx->sub_kind == 3) { /* mb-compressor-tuning */
        const char *vstr = attr_get(atts, "value");
        if (!vstr) {
            return;
        }
        if (strcmp(name, "group_count") == 0) {
            int gc = (int)strtol(vstr, NULL, 10);
            pt->mbc_group_count = (gc < 0) ? 0 : ((gc > ST_MAX_MBC_GROUPS) ? ST_MAX_MBC_GROUPS : gc);
        } else if (strncmp(name, "band_group_", 11) == 0 && name[11] >= '0' && name[11] <= '3') {
            int gidx = name[11] - '0';
            int vals[6];
            if (parse_csv_ints(vstr, vals, 6) == 6) {
                SpeakerTuneMbcGroup *g = &pt->mbc_groups[gidx];
                g->xover_band_idx = vals[0];
                g->threshold_db = (float)vals[1] / XML_DB_SCALE;
                if (vals[2] >= 32767) {
                    g->ratio = 1.0f;
                } else if (vals[2] <= 0) {
                    g->ratio = 100.0f;
                } else {
                    g->ratio = 32768.0f / (float)vals[2];
                }
                g->attack_s = fmaxf(0.0005f, (float)vals[3] / 1000.0f);
                g->release_s = fmaxf(0.005f, (float)vals[4] / 1000.0f);
                g->makeup_db = (float)vals[5] / XML_DB_SCALE;
            }
        }
        return;
    }

    if (strcmp(name, "audio-optimizer-bands") == 0) {
        ctx->sub_kind = 1;
        ctx->sub_depth = ctx->depth;
        return;
    }
    if (strcmp(name, "regulator-tuning") == 0) {
        ctx->sub_kind = 2;
        ctx->sub_depth = ctx->depth;
        return;
    }
    if (strcmp(name, "mb-compressor-tuning") == 0) {
        ctx->sub_kind = 3;
        ctx->sub_depth = ctx->depth;
        return;
    }

    const char *vstr = attr_get(atts, "value");
    if (!vstr) {
        return;
    }
    int iv = (int)strtol(vstr, NULL, 10);
    if (strcmp(name, "audio-optimizer-enable") == 0) {
        pt->ao_enable = (iv != 0);
    } else if (strcmp(name, "regulator-speaker-dist-enable") == 0) {
        pt->reg_enable = (iv != 0);
    } else if (strcmp(name, "regulator-timbre-preservation") == 0) {
        pt->reg_timbre_pres = (float)iv / XML_DB_SCALE;
    } else if (strcmp(name, "regulator-distortion-slope") == 0) {
        pt->reg_slope = (float)iv / XML_DB_SCALE;
    } else if (strcmp(name, "mb-compressor-enable") == 0) {
        pt->mbc_enable = (iv != 0);
    }
}

static void XMLCALL on_start_elem(void *userdata, const char *name, const char **atts) {
    XmlParseCtx *ctx = (XmlParseCtx *)userdata;
    ctx->depth++;

    if (strcmp(name, "constant") == 0 && ctx->in_constant == 0) {
        ctx->in_constant = ctx->depth;
        return;
    }
    if (ctx->in_constant > 0) {
        handle_constant_elem(ctx, name, atts);
        return;
    }

    if (strcmp(name, "endpoint") == 0 && !ctx->in_endpoint) {
        const char *ep_type = attr_get(atts, "type");
        const char *op_mode = attr_get(atts, "operating_mode");
        if (ep_type && op_mode &&
            strcmp(ep_type, ctx->req_endpoint) == 0 &&
            strcmp(op_mode, ctx->req_mode) == 0) {
            ctx->in_endpoint = 1;
            ctx->ep_depth = ctx->depth;
        }
        return;
    }
    if (!ctx->in_endpoint) {
        return;
    }

    if (strcmp(name, "profile") == 0 && ctx->prof_idx < 0) {
        int pidx = profile_index(attr_get(atts, "type"));
        if (pidx >= 0) {
            ctx->prof_idx = pidx;
            ctx->prof_depth = ctx->depth;
            ctx->sec_kind = 0;
            ctx->sub_kind = 0;
            ctx->have_ch0 = 0;
            ctx->have_ch1 = 0;
            ctx->matched_profiles++;
        }
        return;
    }
    if (ctx->prof_idx < 0) {
        return;
    }

    if (ctx->sec_kind == 0) {
        if (strcmp(name, "tuning-cp") == 0) {
            ctx->sec_kind = 1;
            ctx->sec_depth = ctx->depth;
        } else if (strcmp(name, "tuning-vlldp") == 0) {
            ctx->sec_kind = 2;
            ctx->sec_depth = ctx->depth;
        }
        return;
    }

    if (ctx->sec_kind == 1) {
        handle_tuning_cp(ctx, name, atts);
    } else if (ctx->sec_kind == 2) {
        handle_tuning_vlldp(ctx, name, atts);
    }
}

static void XMLCALL on_end_elem(void *userdata, const char *name) {
    XmlParseCtx *ctx = (XmlParseCtx *)userdata;
    (void)name;

    if (ctx->in_constant > 0 && ctx->depth == ctx->in_constant) {
        ctx->in_constant = 0;
    } else if (ctx->sub_kind > 0 && ctx->depth == ctx->sub_depth) {
        ctx->sub_kind = 0;
        ctx->sub_depth = 0;
    } else if (ctx->sec_kind > 0 && ctx->depth == ctx->sec_depth) {
        if (ctx->sec_kind == 2 && ctx->prof_idx >= 0 && ctx->have_ch0 && !ctx->have_ch1) {
            SpeakerTuneProfile *pt = &ctx->cal->profiles[ctx->prof_idx];
            memcpy(pt->ao_db_r, pt->ao_db_l, sizeof(pt->ao_db_r));
        }
        ctx->sec_kind = 0;
        ctx->sec_depth = 0;
    } else if (ctx->prof_idx >= 0 && ctx->depth == ctx->prof_depth) {
        ctx->prof_idx = -1;
        ctx->prof_depth = 0;
    } else if (ctx->in_endpoint && ctx->depth == ctx->ep_depth) {
        ctx->in_endpoint = 0;
        ctx->ep_depth = 0;
    }

    ctx->depth--;
}

int speaker_tune_xml_load(const char *path,
                   const char *endpoint,
                   const char *mode,
                   SpeakerTuneCalibration *out) {
    if (!out) {
        return -1;
    }
    init_defaults(out);
    if (!path || !*path) {
        return -1;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return -1;
    }

    XML_Parser parser = XML_ParserCreate(NULL);
    if (!parser) {
        fclose(fp);
        return -1;
    }

    XmlParseCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cal = out;
    ctx.req_endpoint = (endpoint && *endpoint) ? endpoint : "internal_speaker";
    ctx.req_mode = (mode && *mode) ? mode : "normal";
    ctx.prof_idx = -1;

    XML_SetUserData(parser, &ctx);
    XML_SetElementHandler(parser, on_start_elem, on_end_elem);

    char buf[8192];
    int ok = 1;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        int is_final = feof(fp);
        if (ferror(fp)) {
            ok = 0;
            break;
        }
        if (XML_Parse(parser, buf, (int)n, is_final) == XML_STATUS_ERROR) {
            ok = 0;
            break;
        }
        if (is_final) {
            break;
        }
    }

    XML_ParserFree(parser);
    fclose(fp);

    if (!ok || ctx.matched_profiles <= 0) {
        init_defaults(out);
        return -1;
    }
    out->loaded = 1;
    return 0;
}
