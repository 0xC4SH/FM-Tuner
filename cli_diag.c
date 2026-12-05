#include "fm_tuner.h"

#include <toolbox/cli/cli_command.h>
#include <toolbox/args.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_state_locked(const FmTunerApp* app) {
    const TeaStatus* st = &app->status;
    printf(
        "freq=%lu tuned=%lu lev=%u if=%u ifok=%u st=%u mono=%u inj=%s "
        "hcc=%u snc=%u smute=%u pwr=%s job=%u regs=%02X%02X%02X%02X%02X\r\n",
        (unsigned long)app->set.last_freq_khz,
        (unsigned long)st->tuned_khz,
        (unsigned)st->level,
        (unsigned)st->if_count,
        tea5767_if_is_valid(st->if_count) ? 1U : 0U,
        st->stereo ? 1U : 0U,
        app->active_mono ? 1U : 0U,
        app->active_inj == TeaInjHigh ? "hi" : "lo",
        app->set.hcc ? 1U : 0U,
        app->set.snc ? 1U : 0U,
        app->set.smute ? 1U : 0U,
        app->set.use_5v_pin1 ? "5v" : "3v3",
        (unsigned)app->job,
        app->last_regs[0],
        app->last_regs[1],
        app->last_regs[2],
        app->last_regs[3],
        app->last_regs[4]);
}

static void fmt_cli_cb(PipeSide* pipe, FuriString* args, void* ctx) {
    FmTunerApp* app = ctx;
    if(app->exiting) return;
    __atomic_add_fetch(&app->cli_busy, 1, __ATOMIC_SEQ_CST);

    FuriString* cmd = furi_string_alloc();
    FuriString* arg1 = furi_string_alloc();

    if(!args_read_string_and_trim(args, cmd) || furi_string_cmp_str(cmd, "status") == 0) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        print_state_locked(app);
        furi_mutex_release(app->mutex);
    } else if(furi_string_cmp_str(cmd, "poll") == 0) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_refresh_status_once_locked(app);
        print_state_locked(app);
        furi_mutex_release(app->mutex);
        view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
    } else if(furi_string_cmp_str(cmd, "tune") == 0) {
        if(args_read_string_and_trim(args, arg1)) {
            uint32_t khz = fm_parse_freq_str(furi_string_get_cstr(arg1));
            if(khz > 0) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                fm_stop_job_locked(app);
                fm_tune_clean_locked(app, khz, true);
                fm_storage_save_settings(app);
                print_state_locked(app);
                furi_mutex_release(app->mutex);
                view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
            } else {
                printf("ERR invalid freq\r\n");
            }
        }
    } else if(furi_string_cmp_str(cmd, "mode") == 0) {
        if(args_read_string_and_trim(args, arg1)) {
            const char* m = furi_string_get_cstr(arg1);
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            if(strcmp(m, "auto") == 0) app->set.audio_mode = TeaAudioAuto;
            else if(strcmp(m, "mono") == 0) app->set.audio_mode = TeaAudioMono;
            else if(strcmp(m, "stereo") == 0) app->set.audio_mode = TeaAudioStereo;
            fm_tune_clean_locked(app, app->set.last_freq_khz, false);
            fm_storage_save_settings(app);
            print_state_locked(app);
            furi_mutex_release(app->mutex);
            view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
        }
    } else if(furi_string_cmp_str(cmd, "pwr") == 0) {
        if(args_read_string_and_trim(args, arg1)) {
            const char* p = furi_string_get_cstr(arg1);
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            app->set.use_5v_pin1 = (strcmp(p, "5v") == 0 || strcmp(p, "1") == 0);
            fm_apply_power_locked(app);
            fm_tune_clean_locked(app, app->set.last_freq_khz, true);
            fm_storage_save_settings(app);
            print_state_locked(app);
            furi_mutex_release(app->mutex);
            view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
        }
    } else if(furi_string_cmp_str(cmd, "scan") == 0) {
        uint32_t from = TEA5767_BAND_MIN_KHZ;
        uint32_t to = TEA5767_BAND_MAX_KHZ;
        uint32_t step = 100UL;
        uint32_t settle = 35UL;
        if(args_read_string_and_trim(args, arg1)) {
            uint32_t v = fm_parse_freq_str(furi_string_get_cstr(arg1));
            if(v > 0) from = v;
        }
        if(args_read_string_and_trim(args, arg1)) {
            uint32_t v = fm_parse_freq_str(furi_string_get_cstr(arg1));
            if(v > 0) to = v;
        }
        int iv = 0;
        if(args_read_int_and_trim(args, &iv) && iv >= 50 && iv <= 500) step = (uint32_t)iv;
        if(args_read_int_and_trim(args, &iv) && iv >= 15 && iv <= 200) settle = (uint32_t)iv;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_stop_job_locked(app);
        bool hcc = app->set.hcc;
        bool snc = app->set.snc;
        furi_mutex_release(app->mutex);

        for(uint32_t f = from; f <= to; f += step) {
            if(app->exiting || cli_is_pipe_broken_or_is_etx_next_char(pipe)) break;
            TeaStatus sh = {0};
            TeaStatus sl = {0};
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            tea5767_probe_channel(f, TeaInjHigh, hcc, snc, settle, &sh);
            tea5767_probe_channel(f, TeaInjLow, hcc, snc, settle, &sl);
            furi_mutex_release(app->mutex);
            printf(
                "S f=%lu lh=%u ih=%u sh=%u ll=%u il=%u sl=%u\r\n",
                (unsigned long)f,
                (unsigned)sh.level,
                (unsigned)sh.if_count,
                sh.stereo ? 1U : 0U,
                (unsigned)sl.level,
                (unsigned)sl.if_count,
                sl.stereo ? 1U : 0U);
        }

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_tune_clean_locked(app, app->set.last_freq_khz, true);
        furi_mutex_release(app->mutex);
        printf("END\r\n");
        view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
    } else if(furi_string_cmp_str(cmd, "add") == 0) {
        if(args_read_string_and_trim(args, arg1)) {
            uint32_t khz = fm_parse_freq_str(furi_string_get_cstr(arg1));
            furi_string_trim(args);
            const char* name = furi_string_get_cstr(args);
            if(khz > 0) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                fm_fav_upsert(app, khz, name);
                fm_storage_save_favs(app);
                furi_mutex_release(app->mutex);
                printf("OK added %lu|%s\r\n", (unsigned long)khz, name);
                view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
            }
        }
    } else if(furi_string_cmp_str(cmd, "favs") == 0) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        for(uint8_t i = 0; i < app->fav_count; i++) {
            printf("%u: %lu|%s\r\n", (unsigned)i, (unsigned long)app->favs[i].freq_khz, app->favs[i].name);
        }
        printf("END (%u)\r\n", (unsigned)app->fav_count);
        furi_mutex_release(app->mutex);
    } else if(furi_string_cmp_str(cmd, "raw") == 0) {
        if(args_read_string_and_trim(args, arg1) && furi_string_size(arg1) == 10) {
            const char* hs = furi_string_get_cstr(arg1);
            uint8_t r[5] = {0};
            for(int i = 0; i < 5; i++) {
                char byte_s[3] = {hs[i * 2], hs[i * 2 + 1], 0};
                r[i] = (uint8_t)strtoul(byte_s, NULL, 16);
            }
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            fm_stop_job_locked(app);
            bool w_ok = tea5767_write_regs(r);
            memcpy(app->last_regs, r, 5);
            furi_delay_ms(60);
            uint8_t rx[5] = {0};
            furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
            bool r_ok = furi_hal_i2c_rx(&furi_hal_i2c_handle_external, TEA5767_I2C_ADDR, rx, 5, 50);
            furi_hal_i2c_release(&furi_hal_i2c_handle_external);
            furi_mutex_release(app->mutex);
            printf("TX=%d (%02X%02X%02X%02X%02X) RX=%d (%02X%02X%02X%02X%02X) rf=%u blf=%u pll=%u st=%u if=%u lev=%u ci=%u\r\n",
                   w_ok ? 1 : 0, r[0], r[1], r[2], r[3], r[4],
                   r_ok ? 1 : 0, rx[0], rx[1], rx[2], rx[3], rx[4],
                   (rx[0] >> 7) & 1, (rx[0] >> 6) & 1, ((rx[0] & 0x3F) << 8) | rx[1],
                   (rx[2] >> 7) & 1, rx[2] & 0x7F, (rx[3] >> 4) & 0x0F, (rx[3] >> 1) & 0x07);
        }
    } else if(furi_string_cmp_str(cmd, "legacy_poll") == 0) {
        int on = 0;
        args_read_int_and_trim(args, &on);
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        fm_stop_job_locked(app);
        if(on) {
            app->job = BgJobLegacyPoll;
            furi_timer_start(app->timer, furi_ms_to_ticks(70));
            printf("OK legacy 70ms poll ON\r\n");
        } else {
            printf("OK silent-bus ON (0 Hz poll)\r\n");
        }
        furi_mutex_release(app->mutex);
        view_dispatcher_send_custom_event(app->vd, EvCustomCliRefresh);
    } else {
        printf("Usage: fmt [status|poll|tune <f>|mode <auto|mono|stereo>|pwr <3v3|5v>|scan|add <f> <name>|favs|legacy_poll <0|1>]\r\n");
    }

    furi_string_free(arg1);
    furi_string_free(cmd);
    __atomic_sub_fetch(&app->cli_busy, 1, __ATOMIC_SEQ_CST);
}

void fm_cli_register(FmTunerApp* app) {
    app->cli = furi_record_open(RECORD_CLI);
    cli_registry_add_command_ex(
        app->cli, "fmt", CliCommandFlagParallelSafe, fmt_cli_cb, app, 4096);
}

void fm_cli_unregister(FmTunerApp* app) {
    app->exiting = true;
    cli_registry_delete_command(app->cli, "fmt");
    furi_delay_ms(20);
    while(__atomic_load_n(&app->cli_busy, __ATOMIC_SEQ_CST) > 0) {
        furi_delay_ms(10);
    }
    furi_record_close(RECORD_CLI);
}
