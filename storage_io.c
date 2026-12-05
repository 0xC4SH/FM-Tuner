#include "fm_tuner.h"

#include <storage/storage.h>
#include <toolbox/stream/stream.h>
#include <toolbox/stream/file_stream.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t fm_clamp_freq(uint32_t khz) {
    if(khz < TEA5767_BAND_MIN_KHZ) return TEA5767_BAND_MIN_KHZ;
    if(khz > TEA5767_BAND_MAX_KHZ) return TEA5767_BAND_MAX_KHZ;
    return khz;
}

/* Accepts "101.1", "101,15", "101100", "89.3" -> returns kHz (e.g. 101100) or 0 if invalid */
uint32_t fm_parse_freq_str(const char* s) {
    if(!s) return 0;
    while(*s == ' ' || *s == '\t') s++;
    if(*s < '0' || *s > '9') return 0;

    uint32_t int_part = 0;
    while(*s >= '0' && *s <= '9') {
        int_part = int_part * 10UL + (uint32_t)(*s - '0');
        s++;
    }

    if(*s == '.' || *s == ',') {
        s++;
        uint32_t frac_khz = 0;
        uint32_t mult = 100UL;
        while(*s >= '0' && *s <= '9') {
            if(mult > 0) {
                frac_khz += (uint32_t)(*s - '0') * mult;
                mult /= 10UL;
            }
            s++;
        }
        uint32_t khz = int_part * 1000UL + frac_khz;
        if(khz < TEA5767_BAND_MIN_KHZ || khz > TEA5767_BAND_MAX_KHZ) return 0;
        return khz;
    }

    /* Raw kHz integer (e.g. 101100) or whole MHz (e.g. 101) */
    uint32_t khz = (int_part <= 108UL) ? (int_part * 1000UL) :
                   (int_part <= 10800UL) ? (int_part * 10UL) :
                                           int_part;
    if(khz < TEA5767_BAND_MIN_KHZ || khz > TEA5767_BAND_MAX_KHZ) return 0;
    return khz;
}

void fm_format_freq_mhz(uint32_t khz, char* out, size_t out_size) {
    uint32_t mhz = khz / 1000UL;
    uint32_t rem10 = (khz % 1000UL) / 10UL;
    if((rem10 % 10UL) == 0UL) {
        snprintf(out, out_size, "%lu.%lu", (unsigned long)mhz, (unsigned long)(rem10 / 10UL));
    } else {
        snprintf(out, out_size, "%lu.%02lu", (unsigned long)mhz, (unsigned long)rem10);
    }
}

static void sanitize_station_name(char* name) {
    for(char* p = name; *p; p++) {
        if(*p == '|' || *p == '\r' || *p == '\n' || (unsigned char)*p < 0x20U) {
            *p = ' ';
        }
    }
}

void fm_favs_sort(FmTunerApp* app) {
    for(uint8_t i = 1; i < app->fav_count; i++) {
        FmStation tmp = app->favs[i];
        uint8_t j = i;
        while(j > 0 && app->favs[j - 1].freq_khz > tmp.freq_khz) {
            app->favs[j] = app->favs[j - 1];
            j--;
        }
        app->favs[j] = tmp;
    }
}

int fm_fav_find(const FmTunerApp* app, uint32_t khz, uint32_t tol_khz) {
    int best = -1;
    uint32_t best_diff = tol_khz + 1UL;
    for(uint8_t i = 0; i < app->fav_count; i++) {
        uint32_t f = app->favs[i].freq_khz;
        uint32_t d = (f > khz) ? (f - khz) : (khz - f);
        if(d <= tol_khz && d < best_diff) {
            best = (int)i;
            best_diff = d;
        }
    }
    return best;
}

int fm_fav_upsert(FmTunerApp* app, uint32_t khz, const char* name) {
    khz = fm_clamp_freq(khz);
    int idx = fm_fav_find(app, khz, 25UL);
    if(idx >= 0) {
        app->favs[idx].freq_khz = khz;
        if(name && name[0]) {
            strlcpy(app->favs[idx].name, name, FMT_NAME_LEN);
            sanitize_station_name(app->favs[idx].name);
        }
    } else {
        if(app->fav_count >= FMT_MAX_FAVS) return -1;
        idx = (int)app->fav_count++;
        app->favs[idx].freq_khz = khz;
        if(name && name[0]) {
            strlcpy(app->favs[idx].name, name, FMT_NAME_LEN);
            sanitize_station_name(app->favs[idx].name);
        } else {
            char fstr[12];
            fm_format_freq_mhz(khz, fstr, sizeof(fstr));
            snprintf(app->favs[idx].name, FMT_NAME_LEN, "FM %s", fstr);
        }
    }
    fm_favs_sort(app);
    return fm_fav_find(app, khz, 0UL);
}

void fm_fav_delete(FmTunerApp* app, uint8_t idx) {
    if(idx >= app->fav_count) return;
    if(idx + 1U < app->fav_count) {
        memmove(
            &app->favs[idx],
            &app->favs[idx + 1U],
            (size_t)(app->fav_count - idx - 1U) * sizeof(FmStation));
    }
    app->fav_count--;
    if(app->fav_sel >= app->fav_count && app->fav_count > 0) {
        app->fav_sel = app->fav_count - 1U;
    }
}

void fm_settings_defaults(FmSettings* s) {
    memset(s, 0, sizeof(FmSettings));
    s->last_freq_khz = 101100UL;
    s->step_khz = 100UL;
    s->audio_mode = TeaAudioAuto; /* Smart Auto-Mono: crystal clear on weak indoor signals */
    s->inj_mode = TeaInjModeAuto; /* Auto Hi/Lo image rejection */
    s->hcc = true;                /* High Cut Control ON */
    s->snc = true;                /* Stereo Noise Cancelling ON */
    s->smute = false;             /* Soft-Mute OFF by default so indoor signals stay loud */
    s->deemph_75us = false;       /* 50 us European standard */
    s->offset = 0;
    s->seek_threshold = 5U;
    s->stereo_threshold = 9U;
    s->use_5v_pin1 = false;       /* Pin 9 (3V3) clean LDO rail by default! */
    s->keep_playing_on_exit = false;
}

static void import_favs_from_stream(FmTunerApp* app, Stream* stream) {
    FuriString* line = furi_string_alloc();
    char buf[96];
    while(stream_read_line(stream, line) && app->fav_count < FMT_MAX_FAVS) {
        furi_string_trim(line);
        const char* cs = furi_string_get_cstr(line);
        if(!cs[0] || cs[0] == '#') continue;
        strlcpy(buf, cs, sizeof(buf));
        char* bar = strchr(buf, '|');
        char* name = "";
        if(bar) {
            *bar = '\0';
            name = bar + 1;
            /* Support stations.txt format: kHz|Name|Fav|... */
            char* bar2 = strchr(name, '|');
            if(bar2) *bar2 = '\0';
        }
        uint32_t khz = fm_parse_freq_str(buf);
        if(khz > 0) {
            fm_fav_upsert(app, khz, name);
        }
    }
    furi_string_free(line);
}

void fm_storage_load_all(FmTunerApp* app) {
    fm_settings_defaults(&app->set);
    app->fav_count = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, FMT_DATA_DIR);
    Stream* stream = file_stream_alloc(storage);

    /* 1. Load favorites.txt */
    if(file_stream_open(stream, FMT_FAV_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        import_favs_from_stream(app, stream);
        file_stream_close(stream);
    }

    /* 2. Rescue stations from fm_radio_plus/stations.txt if favorites were empty */
    if(app->fav_count == 0) {
        if(file_stream_open(stream, FMT_PLUS_STATIONS, FSAM_READ, FSOM_OPEN_EXISTING)) {
            import_favs_from_stream(app, stream);
            file_stream_close(stream);
        }
    }

    /* 3. Load legacy last.txt as fallback for frequency */
    if(file_stream_open(stream, FMT_LAST_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        FuriString* line = furi_string_alloc();
        if(stream_read_line(stream, line)) {
            furi_string_trim(line);
            uint32_t khz = fm_parse_freq_str(furi_string_get_cstr(line));
            if(khz > 0) app->set.last_freq_khz = khz;
        }
        furi_string_free(line);
        file_stream_close(stream);
    }

    /* 4. Load modern settings.txt (overrides fallback if present) */
    if(file_stream_open(stream, FMT_SETTINGS_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        FuriString* line = furi_string_alloc();
        char buf[64];
        while(stream_read_line(stream, line)) {
            furi_string_trim(line);
            const char* cs = furi_string_get_cstr(line);
            if(!cs[0] || cs[0] == '#') continue;
            strlcpy(buf, cs, sizeof(buf));
            char* eq = strchr(buf, '=');
            if(!eq) continue;
            *eq = '\0';
            const char* k = buf;
            const char* v = eq + 1;
            int iv = atoi(v);
            if(strcmp(k, "freq_khz") == 0) {
                uint32_t f = fm_parse_freq_str(v);
                if(f > 0) app->set.last_freq_khz = f;
            } else if(strcmp(k, "step_khz") == 0) {
                if(iv == 50 || iv == 100) app->set.step_khz = (uint32_t)iv;
            } else if(strcmp(k, "audio_mode") == 0) {
                if(iv >= 0 && iv <= 2) app->set.audio_mode = (TeaAudioMode)iv;
            } else if(strcmp(k, "inj_mode") == 0) {
                if(iv >= 0 && iv <= 2) app->set.inj_mode = (TeaInjMode)iv;
            } else if(strcmp(k, "hcc") == 0) {
                app->set.hcc = (iv != 0);
            } else if(strcmp(k, "snc") == 0) {
                app->set.snc = (iv != 0);
            } else if(strcmp(k, "smute") == 0) {
                app->set.smute = (iv != 0);
            } else if(strcmp(k, "deemph75") == 0) {
                app->set.deemph_75us = (iv != 0);
            } else if(strcmp(k, "offset") == 0) {
                if(iv >= -3 && iv <= 3) app->set.offset = (int8_t)iv;
            } else if(strcmp(k, "seek_thr") == 0) {
                if(iv >= 3 && iv <= 12) app->set.seek_threshold = (uint8_t)iv;
            } else if(strcmp(k, "use_5v") == 0) {
                app->set.use_5v_pin1 = (iv != 0);
            } else if(strcmp(k, "keep_on") == 0) {
                app->set.keep_playing_on_exit = (iv != 0);
            }
        }
        furi_string_free(line);
        file_stream_close(stream);
    }

    stream_free(stream);
    furi_record_close(RECORD_STORAGE);

    /* Persist migrated favorites immediately if rescued */
    if(app->fav_count > 0) {
        fm_storage_save_favs(app);
    }
}

void fm_storage_save_settings(const FmTunerApp* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, FMT_DATA_DIR);
    Stream* stream = file_stream_alloc(storage);

    if(file_stream_open(stream, FMT_SETTINGS_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        const FmSettings* s = &app->set;
        stream_write_format(
            stream,
            "# FM Tuner settings\n"
            "freq_khz=%lu\n"
            "step_khz=%lu\n"
            "audio_mode=%d\n"
            "inj_mode=%d\n"
            "hcc=%d\n"
            "snc=%d\n"
            "smute=%d\n"
            "deemph75=%d\n"
            "offset=%d\n"
            "seek_thr=%u\n"
            "use_5v=%d\n"
            "keep_on=%d\n",
            (unsigned long)s->last_freq_khz,
            (unsigned long)s->step_khz,
            (int)s->audio_mode,
            (int)s->inj_mode,
            s->hcc ? 1 : 0,
            s->snc ? 1 : 0,
            s->smute ? 1 : 0,
            s->deemph_75us ? 1 : 0,
            (int)s->offset,
            (unsigned)s->seek_threshold,
            s->use_5v_pin1 ? 1 : 0,
            s->keep_playing_on_exit ? 1 : 0);
        file_stream_close(stream);
    }

    /* Also keep last.txt updated for full backwards compatibility */
    if(file_stream_open(stream, FMT_LAST_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char fstr[16];
        fm_format_freq_mhz(app->set.last_freq_khz, fstr, sizeof(fstr));
        stream_write_format(
            stream,
            "%s\n%s\n%s\n%s\n",
            fstr,
            app->active_inj == TeaInjHigh ? "hi" : "lo",
            app->set.use_5v_pin1 ? "5v" : "3v3",
            app->active_mono ? "mono" : "stereo");
        file_stream_close(stream);
    }

    stream_free(stream);
    furi_record_close(RECORD_STORAGE);
}

void fm_storage_save_favs(const FmTunerApp* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, FMT_DATA_DIR);
    Stream* stream = file_stream_alloc(storage);

    if(file_stream_open(stream, FMT_FAV_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        stream_write_cstring(stream, "# FM Tuner favorites: frequency|name\n");
        for(uint8_t i = 0; i < app->fav_count; i++) {
            char fstr[16];
            fm_format_freq_mhz(app->favs[i].freq_khz, fstr, sizeof(fstr));
            stream_write_format(stream, "%s|%s\n", fstr, app->favs[i].name);
        }
        file_stream_close(stream);
    }

    stream_free(stream);
    furi_record_close(RECORD_STORAGE);
}
