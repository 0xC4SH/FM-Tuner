#include "fm_tuner.h"

#include <gui/canvas.h>
#include <input/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Hardware & Silent-Bus Tuning ---------------- */

void fm_stop_job_locked(FmTunerApp* app) {
    app->job = BgJobNone;
    app->align_ticks_left = 0;
    if(app->timer) {
        furi_timer_stop(app->timer);
    }
}

void fm_apply_power_locked(FmTunerApp* app) {
    bool otg_now = power_is_otg_enabled(app->power);
    if(app->set.use_5v_pin1) {
        if(!otg_now) {
            power_enable_otg(app->power, true);
            furi_delay_ms(120); /* Let 220 uF board cap settle cleanly */
        }
    } else {
        /* Turn OFF noisy 1.5 MHz OTG boost converter when running cleanly on Pin 9 (3V3) */
        if(otg_now && !app->initial_otg) {
            power_enable_otg(app->power, false);
            furi_delay_ms(40);
        }
    }
}

bool fm_refresh_status_once_locked(FmTunerApp* app) {
    bool ok = tea5767_read_status(app->active_inj, &app->status);
    app->chip_present = ok;
    return ok;
}

bool fm_tune_clean_locked(FmTunerApp* app, uint32_t freq_khz, bool probe_inj) {
    freq_khz = fm_clamp_freq(freq_khz);
    app->set.last_freq_khz = freq_khz;
    app->no_station_notice = false;

    if(!tea5767_is_present()) {
        app->chip_present = false;
        memset(&app->status, 0, sizeof(TeaStatus));
        return false;
    }
    app->chip_present = true;

    /* 1. Select High-Side vs Low-Side LO injection */
    if(app->set.inj_mode == TeaInjModeHigh) {
        app->active_inj = TeaInjHigh;
    } else if(app->set.inj_mode == TeaInjModeLow) {
        app->active_inj = TeaInjLow;
    } else if(probe_inj) {
        app->active_inj = tea5767_pick_injection(freq_khz, app->set.hcc, app->set.snc);
    }

    /* 2. Lock PLL with L/R audio muted (ML+MR=1, W1_MUTE=0) so zero pop/spark is heard
     *    and IF counter + stereo pilot detector measure accurately! */
    TeaHwConfig hw = {
        .freq_khz = freq_khz,
        .inj = app->active_inj,
        .offset = app->set.offset,
        .mono = (app->set.audio_mode == TeaAudioMono),
        .audio_mute_lr = true,
        .hard_mute = false,
        .standby = false,
        .hcc = app->set.hcc,
        .snc = app->set.snc,
        .smute = false,
        .deemph_75us = app->set.deemph_75us,
    };
    if(!tea5767_apply(&hw, app->last_regs)) {
        app->chip_present = false;
        return false;
    }

    /* Wait once for VCO, IF counter, RSSI ADC, and 38 kHz pilot detector to settle */
    furi_delay_ms(55);
    tea5767_read_status(app->active_inj, &app->status);

    /* 3. Smart Auto-Mono decision: only unmute Stereo on strong clean stereo signal */
    if(app->set.audio_mode == TeaAudioMono) {
        app->active_mono = true;
    } else if(app->set.audio_mode == TeaAudioStereo) {
        app->active_mono = false;
    } else {
        bool strong_stereo = app->status.stereo && (app->status.level >= app->set.stereo_threshold);
        app->active_mono = !strong_stereo;
    }

    /* 4. Final write: unmute L/R audio (unless user muted) and enter 100% Silent-Bus mode! */
    hw.mono = app->active_mono;
    hw.smute = app->set.smute;
    hw.audio_mute_lr = app->user_muted;
    hw.hard_mute = app->user_muted;
    bool ok = tea5767_apply(&hw, app->last_regs);
    app->chip_present = ok;
    return ok;
}

void fm_request_redraw(FmTunerApp* app) {
    if(app->radio_view) view_commit_model(app->radio_view, true);
    if(app->fav_view) view_commit_model(app->fav_view, true);
    if(app->freq_view) view_commit_model(app->freq_view, true);
    if(app->scan_view) view_commit_model(app->scan_view, true);
}

static View* alloc_app_view(
    FmTunerApp* app,
    ViewDrawCallback draw_cb,
    ViewInputCallback input_cb,
    ViewNavigationCallback prev_cb) {
    View* v = view_alloc();
    view_allocate_model(v, ViewModelTypeLockFree, sizeof(FmTunerApp*));
    FmTunerApp** m = view_get_model(v);
    *m = app;
    view_commit_model(v, false);
    view_set_context(v, app);
    view_set_draw_callback(v, draw_cb);
    view_set_input_callback(v, input_cb);
    view_set_previous_callback(v, prev_cb);
    return v;
}

static void text_input_done_cb(void* ctx) {
    FmTunerApp* app = ctx;
    view_dispatcher_send_custom_event(app->vd, EvCustomNameDone);
}

static void open_station_naming(FmTunerApp* app, uint8_t fav_idx, uint8_t ret_view) {
    if(fav_idx >= app->fav_count) return;
    app->naming_fav_idx = (int16_t)fav_idx;
    app->return_view = ret_view;
    strlcpy(app->name_buf, app->favs[fav_idx].name, FMT_NAME_LEN);

    text_input_reset(app->text_input);
    text_input_set_header_text(app->text_input, "Enter station name");
    text_input_set_result_callback(
        app->text_input, text_input_done_cb, app, app->name_buf, FMT_NAME_LEN, false);
    view_dispatcher_switch_to_view(app->vd, ViewTextInput);
}

/* ---------------- Navigation Callbacks ---------------- */

static uint32_t nav_exit_app(void* ctx) {
    UNUSED(ctx);
    return VIEW_NONE;
}

static uint32_t nav_to_radio(void* ctx) {
    UNUSED(ctx);
    return ViewRadio;
}

static uint32_t nav_from_text_input(void* ctx) {
    UNUSED(ctx);
    return ViewRadio;
}

/* ---------------- View 0: Main Radio View ---------------- */

static void draw_radio_cb(Canvas* canvas, void* _model) {
    FmTunerApp* app = *(FmTunerApp**)_model;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);

    if(!app->chip_present) {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str_aligned(canvas, 64, 10, AlignCenter, AlignBottom, "TEA5767 not found");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(
            canvas,
            64,
            23,
            AlignCenter,
            AlignBottom,
            app->set.use_5v_pin1 ? "VCC > Pin 1 (5V)  GND > Pin 8" :
                                   "VCC > Pin 9 (3V3) GND > Pin 8");
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignBottom, "SDA > Pin 15 (C1)");
        canvas_draw_str_aligned(canvas, 64, 45, AlignCenter, AlignBottom, "SCL > Pin 16 (C0)");
        canvas_draw_str_aligned(
            canvas, 64, 58, AlignCenter, AlignBottom, "OK: Retry | Hold Back: 3V3/5V");
        furi_mutex_release(app->mutex);
        return;
    }

    uint32_t khz = (app->job == BgJobSeek) ? app->seek_cur_khz : app->set.last_freq_khz;
    int fav_idx = fm_fav_find(app, khz, 25UL);

    /* Top status header */
    canvas_set_font(canvas, FontSecondary);
    char header[28];
    if(app->job == BgJobSeek) {
        snprintf(header, sizeof(header), "%s", app->seek_dir > 0 ? "Seeking >>" : "<< Seeking");
    } else if(app->job == BgJobAlign) {
        snprintf(header, sizeof(header), "Antenna: %us", (unsigned)((app->align_ticks_left + 2U) / 3U));
    } else if(app->user_muted) {
        snprintf(header, sizeof(header), "[MUTED]");
    } else if(app->no_station_notice) {
        snprintf(header, sizeof(header), "No station found");
    } else if(fav_idx >= 0 && app->favs[fav_idx].name[0]) {
        snprintf(header, sizeof(header), "%s", app->favs[fav_idx].name);
    } else {
        snprintf(header, sizeof(header), "FM Tuner");
    }
    canvas_draw_str(canvas, 0, 8, header);

    /* Mode badge (MO / ST) + 5-bar signal meter */
    canvas_draw_str(canvas, 86, 8, app->active_mono ? "MO" : "ST");
    uint8_t lvl = app->status.level;
    for(uint8_t b = 1; b <= 5; b++) {
        uint8_t bx = (uint8_t)(99 + b * 5);
        uint8_t bh = (uint8_t)(b * 2);
        uint8_t by = (uint8_t)(9 - bh);
        uint8_t need = (uint8_t)(b * 3 - 2);
        if(lvl >= need) {
            canvas_draw_box(canvas, bx, by, 3, bh);
        } else {
            canvas_draw_frame(canvas, bx, by, 3, bh);
        }
    }

    /* Big centered frequency */
    uint32_t mhz_int = khz / 1000UL;
    uint32_t dec_10 = (khz % 1000UL) / 10UL;
    char int_str[12];
    char dec_str[12];
    snprintf(int_str, sizeof(int_str), "%lu", (unsigned long)mhz_int);
    if((dec_10 % 10UL) == 0UL) {
        snprintf(dec_str, sizeof(dec_str), "%lu", (unsigned long)(dec_10 / 10UL));
    } else {
        snprintf(dec_str, sizeof(dec_str), "%02lu", (unsigned long)dec_10);
    }

    canvas_set_font(canvas, FontBigNumbers);
    uint16_t w_int = canvas_string_width(canvas, int_str);
    uint16_t w_dec = canvas_string_width(canvas, dec_str);
    canvas_set_font(canvas, FontSecondary);
    uint16_t w_unit = canvas_string_width(canvas, "MHz");

    uint16_t total_w = (uint16_t)(w_int + 5U + w_dec + 3U + w_unit);
    int16_t start_x = (int16_t)((128 - (int)total_w) / 2);
    if(start_x < 8) start_x = 8;

    if(fav_idx >= 0) {
        canvas_draw_disc(canvas, start_x - 6, 22, 2);
    }

    canvas_set_font(canvas, FontBigNumbers);
    canvas_draw_str(canvas, start_x, 30, int_str);
    canvas_draw_box(canvas, start_x + (int16_t)w_int + 1, 27, 3, 3);
    canvas_draw_str(canvas, start_x + (int16_t)w_int + 5, 30, dec_str);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, start_x + (int16_t)w_int + 5 + (int16_t)w_dec + 3, 30, "MHz");

    /* Analog-style FM scale (87.5 .. 108.0 MHz -> x = 4 .. 123) */
    canvas_draw_line(canvas, 4, 40, 123, 40);
    for(uint32_t tick_khz = 88000UL; tick_khz <= 108000UL; tick_khz += 2000UL) {
        int16_t tx = (int16_t)(4 + ((tick_khz - 87500UL) * 119UL) / 20500UL);
        canvas_draw_line(canvas, tx, 38, tx, 40);
    }
    for(uint8_t i = 0; i < app->fav_count; i++) {
        int16_t fx = (int16_t)(4 + ((app->favs[i].freq_khz - 87500UL) * 119UL) / 20500UL);
        canvas_draw_dot(canvas, fx, 42);
    }
    int16_t needle_x = (int16_t)(4 + ((khz - 87500UL) * 119UL) / 20500UL);
    canvas_draw_line(canvas, needle_x, 35, needle_x, 43);
    canvas_draw_line(canvas, needle_x - 1, 35, needle_x + 1, 35);

    /* Cached clean status row (0 Hz Silent-Bus during playback!) */
    const char* mode_lbl = (app->set.audio_mode == TeaAudioAuto) ? "Auto-MO" :
                           (app->set.audio_mode == TeaAudioMono) ? "Mono" :
                                                                   "Stereo";
    char info[36];
    snprintf(
        info,
        sizeof(info),
        "Level %u/15  %s  %s %s",
        (unsigned)app->status.level,
        mode_lbl,
        app->active_inj == TeaInjHigh ? "Hi" : "Lo",
        app->set.use_5v_pin1 ? "5V" : "3V3");
    canvas_draw_str(canvas, 0, 53, info);

    /* Bottom action hint */
    canvas_draw_str(
        canvas,
        0,
        63,
        fav_idx >= 0 ? "OK:Menu  Hold:Name/Fav" : "OK:Menu  Hold:+Favorite");

    furi_mutex_release(app->mutex);
}

static bool input_radio_cb(InputEvent* ev, void* ctx) {
    FmTunerApp* app = ctx;

    /* Let Back Short exit the app via ViewDispatcher navigation */
    if(ev->key == InputKeyBack && ev->type != InputTypeLong) {
        if(ev->type == InputTypeShort) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            if(app->job != BgJobNone) {
                fm_stop_job_locked(app);
                fm_tune_clean_locked(app, app->set.last_freq_khz, false);
                furi_mutex_release(app->mutex);
                fm_request_redraw(app);
                return true;
            }
            furi_mutex_release(app->mutex);
        }
        return false;
    }

    furi_mutex_acquire(app->mutex, FuriWaitForever);

    /* Any button press while Seeking stops Seek at current frequency */
    if(app->job == BgJobSeek && ev->type == InputTypeShort) {
        uint32_t stop_f = app->seek_cur_khz;
        fm_stop_job_locked(app);
        fm_tune_clean_locked(app, stop_f, true);
        fm_storage_save_settings(app);
        furi_mutex_release(app->mutex);
        fm_request_redraw(app);
        return true;
    }

    /* When chip is missing: OK retries detection, Long Back switches 3V3/5V */
    if(!app->chip_present) {
        if(ev->type == InputTypeShort && ev->key == InputKeyOk) {
            fm_apply_power_locked(app);
            fm_tune_clean_locked(app, app->set.last_freq_khz, true);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
        if(ev->type == InputTypeLong && ev->key == InputKeyBack) {
            app->set.use_5v_pin1 = !app->set.use_5v_pin1;
            fm_apply_power_locked(app);
            fm_tune_clean_locked(app, app->set.last_freq_khz, true);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
        furi_mutex_release(app->mutex);
        return true;
    }

    /* Short presses (and Repeat ONLY for Left/Right step tuning when NOT seeking) */
    if(ev->type == InputTypeShort) {
        if(ev->key == InputKeyRight || ev->key == InputKeyLeft) {
            uint32_t step = app->set.step_khz;
            uint32_t f = app->set.last_freq_khz;
            if(ev->key == InputKeyRight) {
                f = (f + step > TEA5767_BAND_MAX_KHZ) ? TEA5767_BAND_MIN_KHZ : (f + step);
            } else {
                f = (f < TEA5767_BAND_MIN_KHZ + step) ? TEA5767_BAND_MAX_KHZ : (f - step);
            }
            fm_tune_clean_locked(app, f, true);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyUp || ev->key == InputKeyDown) {
            if(app->fav_count > 0) {
                uint32_t cur = app->set.last_freq_khz;
                uint8_t target = 0;
                if(ev->key == InputKeyUp) {
                    /* Next higher favorite, wrap to 0 */
                    target = 0;
                    for(uint8_t i = 0; i < app->fav_count; i++) {
                        if(app->favs[i].freq_khz > cur + 20UL) {
                            target = i;
                            break;
                        }
                    }
                } else {
                    /* Previous lower favorite, wrap to last */
                    target = app->fav_count - 1U;
                    for(int i = (int)app->fav_count - 1; i >= 0; i--) {
                        if(app->favs[i].freq_khz + 20UL < cur) {
                            target = (uint8_t)i;
                            break;
                        }
                    }
                }
                fm_tune_clean_locked(app, app->favs[target].freq_khz, true);
                fm_storage_save_settings(app);
            } else {
                /* Fast +-1.0 MHz jump when no favorites exist yet */
                uint32_t f = app->set.last_freq_khz;
                if(ev->key == InputKeyUp) {
                    f = (f + 1000UL > TEA5767_BAND_MAX_KHZ) ? TEA5767_BAND_MIN_KHZ : (f + 1000UL);
                } else {
                    f = (f < TEA5767_BAND_MIN_KHZ + 1000UL) ? TEA5767_BAND_MAX_KHZ : (f - 1000UL);
                }
                fm_tune_clean_locked(app, f, true);
                fm_storage_save_settings(app);
            }
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyOk) {
            furi_mutex_release(app->mutex);
            view_dispatcher_switch_to_view(app->vd, ViewMenu);
            return true;
        }
    } else if(ev->type == InputTypeLong) {
        if(ev->key == InputKeyRight || ev->key == InputKeyLeft) {
            /* Start silent click-free Peak-Climbing Seek */
            fm_stop_job_locked(app);
            app->job = BgJobSeek;
            app->seek_dir = (ev->key == InputKeyRight) ? 1 : -1;
            app->seek_start_khz = app->set.last_freq_khz;
            app->seek_cur_khz = app->set.last_freq_khz;
            app->seek_peak_khz = 0;
            app->seek_peak_lvl = 0;
            app->seek_steps = 0;
            app->no_station_notice = false;
            furi_timer_start(app->timer, furi_ms_to_ticks(45));
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyOk) {
            /* Add or rename favorite at current frequency */
            int idx = fm_fav_upsert(app, app->set.last_freq_khz, NULL);
            fm_storage_save_favs(app);
            furi_mutex_release(app->mutex);
            if(idx >= 0) {
                open_station_naming(app, (uint8_t)idx, ViewRadio);
            }
            return true;
        } else if(ev->key == InputKeyUp) {
            /* Instant audio cleanliness mode toggle: Auto-Mono -> Mono -> Stereo */
            app->set.audio_mode = (TeaAudioMode)(((int)app->set.audio_mode + 1) % 3);
            fm_tune_clean_locked(app, app->set.last_freq_khz, false);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyDown) {
            /* Launch full-band visual spectrum scanner */
            furi_mutex_release(app->mutex);
            view_dispatcher_send_custom_event(app->vd, EvCustomMenuScan);
            return true;
        } else if(ev->key == InputKeyBack) {
            /* Quick 3V3 / 5V toggle */
            app->set.use_5v_pin1 = !app->set.use_5v_pin1;
            fm_apply_power_locked(app);
            fm_tune_clean_locked(app, app->set.last_freq_khz, true);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
    }

    furi_mutex_release(app->mutex);
    return true;
}

/* ---------------- View 2: Favorites List View ---------------- */

static void draw_fav_cb(Canvas* canvas, void* _model) {
    FmTunerApp* app = *(FmTunerApp**)_model;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    char hdr[32];
    snprintf(hdr, sizeof(hdr), "Favorites (%u)", (unsigned)app->fav_count);
    canvas_draw_str(canvas, 0, 10, hdr);
    canvas_draw_line(canvas, 0, 12, 127, 12);

    canvas_set_font(canvas, FontSecondary);
    if(app->fav_count == 0) {
        canvas_draw_str_aligned(canvas, 64, 28, AlignCenter, AlignBottom, "No favorites yet.");
        canvas_draw_str_aligned(canvas, 64, 40, AlignCenter, AlignBottom, "Hold OK on the radio");
        canvas_draw_str_aligned(canvas, 64, 51, AlignCenter, AlignBottom, "screen to save one.");
        furi_mutex_release(app->mutex);
        return;
    }

    for(uint8_t row = 0; row < 4; row++) {
        uint8_t idx = (uint8_t)(app->fav_scroll + row);
        if(idx >= app->fav_count) break;
        int16_t y = (int16_t)(22 + row * 10);

        if(idx == app->fav_sel) {
            canvas_draw_box(canvas, 0, y - 8, 123, 10);
            canvas_set_color(canvas, ColorWhite);
        }

        char fstr[14];
        fm_format_freq_mhz(app->favs[idx].freq_khz, fstr, sizeof(fstr));
        canvas_draw_str(canvas, 2, y, fstr);
        canvas_draw_str(
            canvas, 36, y, app->favs[idx].name[0] ? app->favs[idx].name : "-");

        uint32_t d = (app->favs[idx].freq_khz > app->set.last_freq_khz) ?
                         (app->favs[idx].freq_khz - app->set.last_freq_khz) :
                         (app->set.last_freq_khz - app->favs[idx].freq_khz);
        if(d <= 25UL) {
            canvas_draw_disc(canvas, 118, y - 3, 2);
        }

        canvas_set_color(canvas, ColorBlack);
    }

    if(app->fav_count > 4) {
        canvas_draw_line(canvas, 126, 14, 126, 53);
        uint16_t thumb_h = (uint16_t)(156U / app->fav_count);
        if(thumb_h < 4) thumb_h = 4;
        uint16_t thumb_y =
            (uint16_t)(14U + ((uint32_t)(39U - thumb_h) * app->fav_scroll) / (app->fav_count - 4U));
        canvas_draw_box(canvas, 125, thumb_y, 3, thumb_h);
    }

    canvas_draw_str(canvas, 0, 63, "OK:Play  >:Rename  Hold:Delete");
    furi_mutex_release(app->mutex);
}

static void sync_fav_scroll(FmTunerApp* app) {
    if(app->fav_count <= 4) {
        app->fav_scroll = 0;
        return;
    }
    if(app->fav_sel < app->fav_scroll) {
        app->fav_scroll = app->fav_sel;
    } else if(app->fav_sel > app->fav_scroll + 3U) {
        app->fav_scroll = (uint8_t)(app->fav_sel - 3U);
    }
}

static bool input_fav_cb(InputEvent* ev, void* ctx) {
    FmTunerApp* app = ctx;
    if(ev->key == InputKeyBack) return false;

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->fav_count == 0) {
        furi_mutex_release(app->mutex);
        return true;
    }

    if(ev->type == InputTypeShort || ev->type == InputTypeRepeat) {
        if(ev->key == InputKeyUp) {
            app->fav_sel = (app->fav_sel == 0) ? (app->fav_count - 1U) : (app->fav_sel - 1U);
            sync_fav_scroll(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyDown) {
            app->fav_sel = (uint8_t)((app->fav_sel + 1U) % app->fav_count);
            sync_fav_scroll(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
    }

    if(ev->type == InputTypeShort) {
        if(ev->key == InputKeyOk) {
            uint32_t f = app->favs[app->fav_sel].freq_khz;
            fm_tune_clean_locked(app, f, true);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            view_dispatcher_switch_to_view(app->vd, ViewRadio);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyRight) {
            uint8_t idx = app->fav_sel;
            furi_mutex_release(app->mutex);
            open_station_naming(app, idx, ViewFavList);
            return true;
        }
    } else if(ev->type == InputTypeLong) {
        if(ev->key == InputKeyOk || ev->key == InputKeyLeft) {
            fm_fav_delete(app, app->fav_sel);
            sync_fav_scroll(app);
            fm_storage_save_favs(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
    }

    furi_mutex_release(app->mutex);
    return true;
}

/* ---------------- View 3: Direct Frequency Input View ---------------- */

static void draw_freq_cb(Canvas* canvas, void* _model) {
    FmTunerApp* app = *(FmTunerApp**)_model;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 11, AlignCenter, AlignBottom, "Enter Frequency");
    canvas_draw_line(canvas, 0, 13, 127, 13);

    uint32_t khz = app->edit_freq_khz;
    uint32_t mhz = khz / 1000UL;
    uint32_t d_tens = (mhz / 10UL);        /* 8..10 */
    uint32_t d_ones = (mhz % 10UL);        /* 0..9 */
    uint32_t d_tenths = (khz % 1000UL) / 100UL;
    uint32_t d_hunds = (khz % 100UL) / 10UL;

    char s0[12], s1[12], s2[12], s3[12];
    snprintf(s0, sizeof(s0), "%lu", (unsigned long)d_tens);
    snprintf(s1, sizeof(s1), "%lu", (unsigned long)d_ones);
    snprintf(s2, sizeof(s2), "%lu", (unsigned long)d_tenths);
    snprintf(s3, sizeof(s3), "%lu", (unsigned long)d_hunds);

    canvas_set_font(canvas, FontBigNumbers);
    uint16_t w0 = canvas_string_width(canvas, s0);
    uint16_t w1 = canvas_string_width(canvas, s1);
    uint16_t w2 = canvas_string_width(canvas, s2);
    uint16_t w3 = canvas_string_width(canvas, s3);

    int16_t x0 = (d_tens >= 10UL) ? 10 : 22;
    int16_t x1 = x0 + (int16_t)w0 + 2;
    int16_t xdot = x1 + (int16_t)w1 + 2;
    int16_t x2 = xdot + 6;
    int16_t x3 = x2 + (int16_t)w2 + 2;

    canvas_draw_str(canvas, x0, 38, s0);
    canvas_draw_str(canvas, x1, 38, s1);
    canvas_draw_box(canvas, xdot, 35, 3, 3);
    canvas_draw_str(canvas, x2, 38, s2);
    canvas_draw_str(canvas, x3, 38, s3);

    int16_t ux = x0, uw = (int16_t)w0;
    if(app->edit_digit_idx == 1) {
        ux = x1;
        uw = (int16_t)w1;
    } else if(app->edit_digit_idx == 2) {
        ux = x2;
        uw = (int16_t)w2;
    } else if(app->edit_digit_idx == 3) {
        ux = x3;
        uw = (int16_t)w3;
    }
    canvas_draw_box(canvas, ux, 41, (uint16_t)uw, 3);

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, x3 + (int16_t)w3 + 4, 38, "MHz");
    canvas_draw_str_aligned(
        canvas, 64, 62, AlignCenter, AlignBottom, "<> Digit   ^v Value   OK:Tune");

    furi_mutex_release(app->mutex);
}

static bool input_freq_cb(InputEvent* ev, void* ctx) {
    FmTunerApp* app = ctx;
    if(ev->key == InputKeyBack) return false;

    static const int32_t kSteps[4] = {10000, 1000, 100, 50};

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(ev->type == InputTypeShort || ev->type == InputTypeRepeat) {
        if(ev->key == InputKeyLeft) {
            app->edit_digit_idx = (app->edit_digit_idx == 0) ? 3 : (app->edit_digit_idx - 1U);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyRight) {
            app->edit_digit_idx = (uint8_t)((app->edit_digit_idx + 1U) % 4U);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyUp || ev->key == InputKeyDown) {
            int32_t delta = kSteps[app->edit_digit_idx];
            if(ev->key == InputKeyDown) delta = -delta;
            int32_t next = (int32_t)app->edit_freq_khz + delta;
            if(next < (int32_t)TEA5767_BAND_MIN_KHZ) next = (int32_t)TEA5767_BAND_MIN_KHZ;
            if(next > (int32_t)TEA5767_BAND_MAX_KHZ) next = (int32_t)TEA5767_BAND_MAX_KHZ;
            app->edit_freq_khz = (uint32_t)next;
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
    }
    if(ev->type == InputTypeShort && ev->key == InputKeyOk) {
        uint32_t target = app->edit_freq_khz;
        fm_tune_clean_locked(app, target, true);
        fm_storage_save_settings(app);
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewRadio);
        fm_request_redraw(app);
        return true;
    }

    furi_mutex_release(app->mutex);
    return true;
}

/* ---------------- View 4: Visual Band Spectrum Scanner ---------------- */

static void draw_scan_cb(Canvas* canvas, void* _model) {
    FmTunerApp* app = *(FmTunerApp**)_model;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);

    char hdr[36];
    if(app->job == BgJobScan) {
        uint32_t pct = ((uint32_t)app->scan_pos * 100UL) / FMT_SCAN_POINTS;
        snprintf(hdr, sizeof(hdr), "Scanning band... %lu%%", (unsigned long)pct);
    } else {
        uint32_t c_khz = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
        char fstr[12];
        fm_format_freq_mhz(c_khz, fstr, sizeof(fstr));
        snprintf(
            hdr,
            sizeof(hdr),
            "%s MHz  Sig %u%s",
            fstr,
            (unsigned)app->scan_rssi[app->scan_cursor],
            app->scan_valid[app->scan_cursor] ? " *" : "");
    }
    canvas_draw_str(canvas, 0, 8, hdr);

    /* Spectrum box (x = 2..125, y = 11..52) */
    canvas_draw_line(canvas, 2, 52, 125, 52);
    for(uint16_t i = 0; i < FMT_SCAN_POINTS; i++) {
        uint8_t rssi = app->scan_rssi[i];
        if(rssi == 0) continue;
        int16_t x = (int16_t)(2 + ((uint32_t)i * 123UL) / (FMT_SCAN_POINTS - 1U));
        int16_t h = (int16_t)(((uint32_t)rssi * 39UL) / 15UL);
        if(h < 1) h = 1;
        canvas_draw_line(canvas, x, 51, x, (int16_t)(51 - h));
    }

    if(app->job == BgJobScan && app->scan_pos < FMT_SCAN_POINTS) {
        int16_t sx = (int16_t)(2 + ((uint32_t)app->scan_pos * 123UL) / (FMT_SCAN_POINTS - 1U));
        canvas_draw_line(canvas, sx, 11, sx, 15);
    } else {
        int16_t cx = (int16_t)(2 + ((uint32_t)app->scan_cursor * 123UL) / (FMT_SCAN_POINTS - 1U));
        for(int16_t y = 11; y <= 51; y += 3) {
            canvas_draw_dot(canvas, cx, y);
        }
    }

    canvas_draw_str(canvas, 0, 63, "88");
    canvas_draw_str_aligned(canvas, 64, 63, AlignCenter, AlignBottom, "^v:Peak OK:Play");
    canvas_draw_str_aligned(canvas, 128, 63, AlignRight, AlignBottom, "108");

    furi_mutex_release(app->mutex);
}

static bool input_scan_cb(InputEvent* ev, void* ctx) {
    FmTunerApp* app = ctx;
    if(ev->key == InputKeyBack) {
        if(ev->type == InputTypeShort) {
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            fm_stop_job_locked(app);
            fm_tune_clean_locked(app, app->set.last_freq_khz, false);
            furi_mutex_release(app->mutex);
        }
        return false;
    }

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->job == BgJobScan) {
        furi_mutex_release(app->mutex);
        return true;
    }

    if(ev->type == InputTypeShort || ev->type == InputTypeRepeat) {
        if(ev->key == InputKeyLeft || ev->key == InputKeyRight) {
            int16_t step = (ev->type == InputTypeRepeat) ? 5 : 1;
            if(ev->key == InputKeyLeft) step = -step;
            int16_t next = (int16_t)app->scan_cursor + step;
            if(next < 0) next = 0;
            if(next >= (int16_t)FMT_SCAN_POINTS) next = (int16_t)FMT_SCAN_POINTS - 1;
            app->scan_cursor = (uint16_t)next;
            uint32_t khz = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
            fm_tune_clean_locked(app, khz, true);
            fm_storage_save_settings(app);
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        } else if(ev->key == InputKeyUp || ev->key == InputKeyDown) {
            /* Jump to next/previous detected valid peak (or high RSSI peak) */
            int dir = (ev->key == InputKeyUp) ? 1 : -1;
            int cur = (int)app->scan_cursor;
            int found = -1;
            for(int step_i = 1; step_i < (int)FMT_SCAN_POINTS; step_i++) {
                int idx = (cur + dir * step_i + (int)FMT_SCAN_POINTS) % (int)FMT_SCAN_POINTS;
                if(app->scan_valid[idx]) {
                    found = idx;
                    break;
                }
            }
            if(found >= 0) {
                app->scan_cursor = (uint16_t)found;
                uint32_t khz = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
                fm_tune_clean_locked(app, khz, true);
                fm_storage_save_settings(app);
            }
            furi_mutex_release(app->mutex);
            fm_request_redraw(app);
            return true;
        }
    }

    if(ev->type == InputTypeShort && ev->key == InputKeyOk) {
        uint32_t khz = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
        fm_tune_clean_locked(app, khz, true);
        fm_storage_save_settings(app);
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewRadio);
        fm_request_redraw(app);
        return true;
    } else if(ev->type == InputTypeLong && ev->key == InputKeyOk) {
        uint32_t khz = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
        fm_tune_clean_locked(app, khz, true);
        int idx = fm_fav_upsert(app, khz, NULL);
        fm_storage_save_favs(app);
        fm_storage_save_settings(app);
        furi_mutex_release(app->mutex);
        if(idx >= 0) {
            open_station_naming(app, (uint8_t)idx, ViewScan);
        }
        return true;
    }

    furi_mutex_release(app->mutex);
    return true;
}

/* ---------------- View 5: Audio & Reception Settings ---------------- */

static const char* const kAudioNames[] = {"Auto-MO", "Mono", "Stereo"};
static const char* const kOffOnNames[] = {"Off", "On"};
static const char* const kInjNames[] = {"Auto", "High", "Low"};
static const char* const kOffsetNames[] = {"-3", "-2", "-1", "0", "+1", "+2", "+3"};
static const char* const kStepNames[] = {"100 kHz", "50 kHz"};
static const char* const kSeekNames[] = {"4", "5", "6", "7", "8", "9", "10"};
static const char* const kDeemphNames[] = {"50us EU", "75us US"};
static const char* const kPowerNames[] = {"Pin9 3V3", "Pin1 5V"};
static const char* const kKeepNames[] = {"Stop", "Keep on"};

static void sync_settings_ui(FmTunerApp* app) {
    const FmSettings* s = &app->set;
    variable_item_set_current_value_index(app->vi_audio, (uint8_t)s->audio_mode);
    variable_item_set_current_value_text(app->vi_audio, kAudioNames[s->audio_mode]);

    variable_item_set_current_value_index(app->vi_hcc, s->hcc ? 1 : 0);
    variable_item_set_current_value_text(app->vi_hcc, kOffOnNames[s->hcc ? 1 : 0]);

    variable_item_set_current_value_index(app->vi_snc, s->snc ? 1 : 0);
    variable_item_set_current_value_text(app->vi_snc, kOffOnNames[s->snc ? 1 : 0]);

    variable_item_set_current_value_index(app->vi_smute, s->smute ? 1 : 0);
    variable_item_set_current_value_text(app->vi_smute, kOffOnNames[s->smute ? 1 : 0]);

    variable_item_set_current_value_index(app->vi_inj, (uint8_t)s->inj_mode);
    variable_item_set_current_value_text(app->vi_inj, kInjNames[s->inj_mode]);

    uint8_t off_idx = (uint8_t)(s->offset + 3);
    if(off_idx > 6) off_idx = 3;
    variable_item_set_current_value_index(app->vi_offset, off_idx);
    variable_item_set_current_value_text(app->vi_offset, kOffsetNames[off_idx]);

    uint8_t step_idx = (s->step_khz == 50UL) ? 1 : 0;
    variable_item_set_current_value_index(app->vi_step, step_idx);
    variable_item_set_current_value_text(app->vi_step, kStepNames[step_idx]);

    uint8_t seek_idx = (s->seek_threshold >= 4 && s->seek_threshold <= 10) ?
                           (uint8_t)(s->seek_threshold - 4U) :
                           2U;
    variable_item_set_current_value_index(app->vi_seek, seek_idx);
    variable_item_set_current_value_text(app->vi_seek, kSeekNames[seek_idx]);

    variable_item_set_current_value_index(app->vi_deemph, s->deemph_75us ? 1 : 0);
    variable_item_set_current_value_text(app->vi_deemph, kDeemphNames[s->deemph_75us ? 1 : 0]);

    variable_item_set_current_value_index(app->vi_power, s->use_5v_pin1 ? 1 : 0);
    variable_item_set_current_value_text(app->vi_power, kPowerNames[s->use_5v_pin1 ? 1 : 0]);

    variable_item_set_current_value_index(app->vi_keep, s->keep_playing_on_exit ? 1 : 0);
    variable_item_set_current_value_text(app->vi_keep, kKeepNames[s->keep_playing_on_exit ? 1 : 0]);
}

static void apply_setting_retune(FmTunerApp* app, bool probe_inj, bool power_changed) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(power_changed) fm_apply_power_locked(app);
    fm_tune_clean_locked(app, app->set.last_freq_khz, probe_inj);
    fm_storage_save_settings(app);
    sync_settings_ui(app);
    furi_mutex_release(app->mutex);
}

static void cb_vi_audio(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.audio_mode = (TeaAudioMode)variable_item_get_current_value_index(item);
    apply_setting_retune(app, false, false);
}

static void cb_vi_hcc(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.hcc = (variable_item_get_current_value_index(item) != 0);
    apply_setting_retune(app, false, false);
}

static void cb_vi_snc(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.snc = (variable_item_get_current_value_index(item) != 0);
    apply_setting_retune(app, false, false);
}

static void cb_vi_smute(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.smute = (variable_item_get_current_value_index(item) != 0);
    apply_setting_retune(app, false, false);
}

static void cb_vi_inj(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.inj_mode = (TeaInjMode)variable_item_get_current_value_index(item);
    apply_setting_retune(app, true, false);
}

static void cb_vi_offset(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.offset = (int8_t)((int)variable_item_get_current_value_index(item) - 3);
    apply_setting_retune(app, false, false);
}

static void cb_vi_step(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.step_khz = (variable_item_get_current_value_index(item) == 1) ? 50UL : 100UL;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    sync_settings_ui(app);
    fm_storage_save_settings(app);
    furi_mutex_release(app->mutex);
}

static void cb_vi_seek(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.seek_threshold = (uint8_t)(variable_item_get_current_value_index(item) + 4U);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    sync_settings_ui(app);
    fm_storage_save_settings(app);
    furi_mutex_release(app->mutex);
}

static void cb_vi_deemph(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.deemph_75us = (variable_item_get_current_value_index(item) != 0);
    apply_setting_retune(app, false, false);
}

static void cb_vi_power(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.use_5v_pin1 = (variable_item_get_current_value_index(item) != 0);
    apply_setting_retune(app, true, true);
}

static void cb_vi_keep(VariableItem* item) {
    FmTunerApp* app = variable_item_get_context(item);
    app->set.keep_playing_on_exit = (variable_item_get_current_value_index(item) != 0);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    sync_settings_ui(app);
    fm_storage_save_settings(app);
    furi_mutex_release(app->mutex);
}

/* ---------------- Submenu & Background Timer Events ---------------- */

static void submenu_cb(void* ctx, uint32_t index) {
    FmTunerApp* app = ctx;
    view_dispatcher_send_custom_event(app->vd, index);
}

static void timer_tick_isr(void* ctx) {
    FmTunerApp* app = ctx;
    view_dispatcher_send_custom_event(app->vd, EvCustomTimerTick);
}

static void finalize_band_scan_peaks(FmTunerApp* app) {
    /* Mark local RSSI peaks that also passed IF counter check (or stand clearly above floor) */
    uint16_t best_idx = 0;
    uint8_t best_score = 0;

    for(uint16_t i = 0; i < FMT_SCAN_POINTS; i++) {
        uint8_t r = app->scan_rssi[i];
        uint8_t left = (i > 0) ? app->scan_rssi[i - 1] : 0;
        uint8_t right = (i + 1U < FMT_SCAN_POINTS) ? app->scan_rssi[i + 1] : 0;
        bool is_peak = (r >= left) && (r >= right) && (r >= app->set.seek_threshold);
        if(app->scan_valid[i] && is_peak) {
            uint8_t score = (uint8_t)(r + 10U);
            if(score > best_score) {
                best_score = score;
                best_idx = i;
            }
        } else if(is_peak && r >= (uint8_t)(app->set.seek_threshold + 1U)) {
            app->scan_valid[i] = 1U;
            if(r > best_score) {
                best_score = r;
                best_idx = i;
            }
        } else {
            app->scan_valid[i] = 0U;
        }
    }

    if(best_score > 0) {
        app->scan_cursor = best_idx;
    } else {
        app->scan_cursor = (uint16_t)((app->set.last_freq_khz - TEA5767_BAND_MIN_KHZ) / 100UL);
    }
}

static bool custom_event_cb(void* ctx, uint32_t event) {
    FmTunerApp* app = ctx;

    if(event == EvCustomNameDone) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(app->naming_fav_idx >= 0 && app->naming_fav_idx < (int16_t)app->fav_count) {
            if(app->name_buf[0]) {
                strlcpy(app->favs[app->naming_fav_idx].name, app->name_buf, FMT_NAME_LEN);
                for(char* p = app->favs[app->naming_fav_idx].name; *p; p++) {
                    if(*p == '|' || *p == '\r' || *p == '\n') *p = ' ';
                }
            }
            fm_storage_save_favs(app);
        }
        uint8_t ret = app->return_view;
        app->naming_fav_idx = -1;
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ret);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuFavs) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        int cur = fm_fav_find(app, app->set.last_freq_khz, 25UL);
        if(cur >= 0) app->fav_sel = (uint8_t)cur;
        sync_fav_scroll(app);
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewFavList);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuFreq) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->edit_freq_khz = app->set.last_freq_khz;
        app->edit_digit_idx = 1U;
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewFreqInput);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuScan) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_stop_job_locked(app);
        memset(app->scan_rssi, 0, sizeof(app->scan_rssi));
        memset(app->scan_valid, 0, sizeof(app->scan_valid));
        app->scan_pos = 0;
        app->scan_cursor = (uint16_t)((app->set.last_freq_khz - TEA5767_BAND_MIN_KHZ) / 100UL);
        app->job = BgJobScan;
        furi_timer_start(app->timer, furi_ms_to_ticks(45));
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewScan);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuMute) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->user_muted = !app->user_muted;
        fm_tune_clean_locked(app, app->set.last_freq_khz, false);
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewRadio);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuAlign) {
        /* 15-second live antenna alignment helper (45 ticks * 333ms = 15s), then Silent-Bus! */
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_stop_job_locked(app);
        app->job = BgJobAlign;
        app->align_ticks_left = 45U;
        furi_timer_start(app->timer, furi_ms_to_ticks(333));
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewRadio);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomMenuSettings) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        sync_settings_ui(app);
        furi_mutex_release(app->mutex);
        view_dispatcher_switch_to_view(app->vd, ViewSettings);
        return true;
    }

    if(event == EvCustomCliRefresh) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        sync_settings_ui(app);
        furi_mutex_release(app->mutex);
        fm_request_redraw(app);
        return true;
    }

    if(event == EvCustomTimerTick) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);

        if(app->job == BgJobSeek) {
            int32_t next = (int32_t)app->seek_cur_khz + (int32_t)app->seek_dir * 100;
            if(next > (int32_t)TEA5767_BAND_MAX_KHZ) next = (int32_t)TEA5767_BAND_MIN_KHZ;
            if(next < (int32_t)TEA5767_BAND_MIN_KHZ) next = (int32_t)TEA5767_BAND_MAX_KHZ;
            app->seek_cur_khz = (uint32_t)next;
            app->seek_steps++;

            TeaStatus st_hi = {0};
            TeaStatus st_lo = {0};
            tea5767_probe_channel(
                app->seek_cur_khz, TeaInjHigh, app->set.hcc, app->set.snc, 30, &st_hi);
            tea5767_probe_channel(
                app->seek_cur_khz, TeaInjLow, app->set.hcc, app->set.snc, 30, &st_lo);

            /* Combine dual-side RSSI + IF-counter carrier lock (empty noise has IF=16..25; carriers hit IF=32..62!) */
            uint8_t min_l = (st_hi.level < st_lo.level) ? st_hi.level : st_lo.level;
            uint8_t max_l = (st_hi.level > st_lo.level) ? st_hi.level : st_lo.level;
            uint8_t eff_lvl = (min_l + 2U >= max_l) ? max_l : min_l;
            bool if_carrier = (st_hi.if_count >= 32U && st_hi.if_count <= 63U) ||
                              (st_lo.if_count >= 32U && st_lo.if_count <= 63U);
            uint8_t qual = eff_lvl + (if_carrier ? 3U : 0U);
            uint8_t need = app->set.seek_threshold + 2U;

            /* Skip immediate neighbor (+-100 kHz) of starting station so Seek moves off current peak */
            if(app->seek_steps >= 2U && qual >= need) {
                if(qual >= app->seek_peak_lvl) {
                    app->seek_peak_lvl = qual;
                    app->seek_peak_khz = app->seek_cur_khz;
                } else if(app->seek_peak_khz > 0) {
                    /* Just passed the peak -> lock dead-center onto peak_khz! */
                    uint32_t found = app->seek_peak_khz;
                    fm_stop_job_locked(app);
                    fm_tune_clean_locked(app, found, true);
                    fm_storage_save_settings(app);
                }
            } else if(app->seek_peak_khz > 0) {
                /* Signal dropped below threshold right after a valid peak -> lock onto peak_khz! */
                uint32_t found = app->seek_peak_khz;
                fm_stop_job_locked(app);
                fm_tune_clean_locked(app, found, true);
                fm_storage_save_settings(app);
            } else if(app->seek_cur_khz == app->seek_start_khz) {
                fm_stop_job_locked(app);
                fm_tune_clean_locked(app, app->seek_start_khz, false);
                app->no_station_notice = true;
            }
        } else if(app->job == BgJobScan) {
            /* Probe 2 channels per tick with dual-side Hi/Lo + IF carrier boost (muted via ML+MR!) */
            for(int k = 0; k < 2 && app->scan_pos < FMT_SCAN_POINTS; k++) {
                uint32_t f = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_pos * 100UL;
                TeaStatus st_hi = {0};
                TeaStatus st_lo = {0};
                tea5767_probe_channel(f, TeaInjHigh, app->set.hcc, app->set.snc, 22, &st_hi);
                tea5767_probe_channel(f, TeaInjLow, app->set.hcc, app->set.snc, 22, &st_lo);
                uint8_t min_l = (st_hi.level < st_lo.level) ? st_hi.level : st_lo.level;
                uint8_t max_l = (st_hi.level > st_lo.level) ? st_hi.level : st_lo.level;
                uint8_t eff_l = (min_l + 2U >= max_l) ? max_l : min_l;
                bool if_ok = (st_hi.if_count >= 32U && st_hi.if_count <= 63U) ||
                             (st_lo.if_count >= 32U && st_lo.if_count <= 63U);
                uint8_t disp_l = eff_l + (if_ok ? 3U : 0U);
                if(disp_l > 15U) disp_l = 15U;
                app->scan_rssi[app->scan_pos] = disp_l;
                app->scan_valid[app->scan_pos] =
                    (if_ok && eff_l >= 4U) || (eff_l >= app->set.seek_threshold) ? 1U : 0U;
                app->scan_pos++;
            }
            if(app->scan_pos >= FMT_SCAN_POINTS) {
                fm_stop_job_locked(app);
                finalize_band_scan_peaks(app);
                uint32_t best_f = TEA5767_BAND_MIN_KHZ + (uint32_t)app->scan_cursor * 100UL;
                fm_tune_clean_locked(app, best_f, true);
                fm_storage_save_settings(app);
            }
        } else if(app->job == BgJobAlign) {
            fm_refresh_status_once_locked(app);
            if(app->align_ticks_left > 0) app->align_ticks_left--;
            if(app->align_ticks_left == 0) {
                fm_stop_job_locked(app);
            }
        } else if(app->job == BgJobLegacyPoll) {
            fm_refresh_status_once_locked(app);
        } else {
            fm_stop_job_locked(app);
        }

        furi_mutex_release(app->mutex);
        fm_request_redraw(app);
        return true;
    }

    return false;
}

/* ---------------- Application Entry Point ---------------- */

int32_t fm_tuner_app(void* p) {
    UNUSED(p);

    FmTunerApp* app = malloc(sizeof(FmTunerApp));
    memset(app, 0, sizeof(FmTunerApp));
    app->naming_fav_idx = -1;
    app->active_inj = TeaInjHigh;

    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    fm_storage_load_all(app);

    app->power = furi_record_open(RECORD_POWER);
    app->initial_otg = power_is_otg_enabled(app->power);

    app->gui = furi_record_open(RECORD_GUI);
    app->vd = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->vd, app);
    view_dispatcher_set_custom_event_callback(app->vd, custom_event_cb);

    app->timer = furi_timer_alloc(timer_tick_isr, FuriTimerTypePeriodic, app);

    /* Initial hardware power & clean Silent-Bus tune */
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    fm_apply_power_locked(app);
    fm_tune_clean_locked(app, app->set.last_freq_khz, true);
    furi_mutex_release(app->mutex);

    /* Views */
    app->radio_view = alloc_app_view(app, draw_radio_cb, input_radio_cb, nav_exit_app);
    view_dispatcher_add_view(app->vd, ViewRadio, app->radio_view);

    app->menu = submenu_alloc();
    submenu_set_header(app->menu, "FM Tuner Menu");
    submenu_add_item(app->menu, "Favorites", EvCustomMenuFavs, submenu_cb, app);
    submenu_add_item(app->menu, "Enter Frequency", EvCustomMenuFreq, submenu_cb, app);
    submenu_add_item(app->menu, "Band Scanner (Spectrum)", EvCustomMenuScan, submenu_cb, app);
    submenu_add_item(app->menu, "Mute On/Off", EvCustomMenuMute, submenu_cb, app);
    submenu_add_item(app->menu, "Align Antenna (15s)", EvCustomMenuAlign, submenu_cb, app);
    submenu_add_item(app->menu, "Sound & Settings", EvCustomMenuSettings, submenu_cb, app);
    view_set_previous_callback(submenu_get_view(app->menu), nav_to_radio);
    view_dispatcher_add_view(app->vd, ViewMenu, submenu_get_view(app->menu));

    app->fav_view = alloc_app_view(app, draw_fav_cb, input_fav_cb, nav_to_radio);
    view_dispatcher_add_view(app->vd, ViewFavList, app->fav_view);

    app->freq_view = alloc_app_view(app, draw_freq_cb, input_freq_cb, nav_to_radio);
    view_dispatcher_add_view(app->vd, ViewFreqInput, app->freq_view);

    app->scan_view = alloc_app_view(app, draw_scan_cb, input_scan_cb, nav_to_radio);
    view_dispatcher_add_view(app->vd, ViewScan, app->scan_view);

    app->settings_list = variable_item_list_alloc();
    app->vi_audio = variable_item_list_add(app->settings_list, "Audio Mode", 3, cb_vi_audio, app);
    app->vi_hcc = variable_item_list_add(app->settings_list, "High Cut", 2, cb_vi_hcc, app);
    app->vi_snc = variable_item_list_add(app->settings_list, "Stereo-NC", 2, cb_vi_snc, app);
    app->vi_smute = variable_item_list_add(app->settings_list, "Soft-Mute", 2, cb_vi_smute, app);
    app->vi_inj = variable_item_list_add(app->settings_list, "Injection", 3, cb_vi_inj, app);
    app->vi_offset = variable_item_list_add(app->settings_list, "Fine Offset", 7, cb_vi_offset, app);
    app->vi_step = variable_item_list_add(app->settings_list, "Step Size", 2, cb_vi_step, app);
    app->vi_seek = variable_item_list_add(app->settings_list, "Seek Level", 7, cb_vi_seek, app);
    app->vi_deemph = variable_item_list_add(app->settings_list, "De-emphasis", 2, cb_vi_deemph, app);
    app->vi_power = variable_item_list_add(app->settings_list, "Power Pin", 2, cb_vi_power, app);
    app->vi_keep = variable_item_list_add(app->settings_list, "On Exit", 2, cb_vi_keep, app);
    sync_settings_ui(app);
    view_set_previous_callback(variable_item_list_get_view(app->settings_list), nav_to_radio);
    view_dispatcher_add_view(
        app->vd, ViewSettings, variable_item_list_get_view(app->settings_list));

    app->text_input = text_input_alloc();
    view_set_previous_callback(text_input_get_view(app->text_input), nav_from_text_input);
    view_dispatcher_add_view(app->vd, ViewTextInput, text_input_get_view(app->text_input));

    fm_cli_register(app);

    view_dispatcher_attach_to_gui(app->vd, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_switch_to_view(app->vd, ViewRadio);
    view_dispatcher_run(app->vd);

    /* Clean shutdown */
    fm_cli_unregister(app);

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    fm_stop_job_locked(app);
    fm_storage_save_settings(app);
    if(!app->set.keep_playing_on_exit && app->chip_present) {
        TeaHwConfig stby = {
            .freq_khz = app->set.last_freq_khz,
            .inj = app->active_inj,
            .mono = true,
            .audio_mute_lr = true,
            .hard_mute = true,
            .standby = true,
            .hcc = true,
            .snc = true,
        };
        tea5767_apply(&stby, NULL);
    }
    if(app->set.use_5v_pin1 && !app->initial_otg) {
        power_enable_otg(app->power, false);
    }
    furi_mutex_release(app->mutex);

    furi_timer_free(app->timer);

    view_dispatcher_remove_view(app->vd, ViewRadio);
    view_dispatcher_remove_view(app->vd, ViewMenu);
    view_dispatcher_remove_view(app->vd, ViewFavList);
    view_dispatcher_remove_view(app->vd, ViewFreqInput);
    view_dispatcher_remove_view(app->vd, ViewScan);
    view_dispatcher_remove_view(app->vd, ViewSettings);
    view_dispatcher_remove_view(app->vd, ViewTextInput);

    view_free(app->radio_view);
    submenu_free(app->menu);
    view_free(app->fav_view);
    view_free(app->freq_view);
    view_free(app->scan_view);
    variable_item_list_free(app->settings_list);
    text_input_free(app->text_input);

    view_dispatcher_free(app->vd);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_POWER);
    furi_mutex_free(app->mutex);
    free(app);

    return 0;
}
