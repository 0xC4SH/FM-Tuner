#pragma once

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/text_input.h>
#include <gui/modules/variable_item_list.h>
#include <power/power_service/power.h>
#include <cli/cli.h>
#include <toolbox/cli/cli_registry.h>

#include "tea5767.h"

#define FMT_DATA_DIR       "/ext/apps_data/fm_tuner"
#define FMT_FAV_PATH       FMT_DATA_DIR "/favorites.txt"
#define FMT_SETTINGS_PATH  FMT_DATA_DIR "/settings.txt"
#define FMT_LAST_PATH      FMT_DATA_DIR "/last.txt"
#define FMT_PLUS_STATIONS  "/ext/apps_data/fm_radio_plus/stations.txt"

#define FMT_MAX_FAVS       50U
#define FMT_NAME_LEN       24U
#define FMT_SCAN_POINTS    206U /* 87.5 .. 108.0 MHz in 100 kHz steps */

typedef enum {
    ViewRadio = 0,
    ViewMenu = 1,
    ViewFavList = 2,
    ViewFreqInput = 3,
    ViewScan = 4,
    ViewSettings = 5,
    ViewTextInput = 6,
} FmViewId;

typedef enum {
    EvCustomNameDone = 1,
    EvCustomMenuFavs = 10,
    EvCustomMenuFreq = 11,
    EvCustomMenuScan = 12,
    EvCustomMenuMute = 13,
    EvCustomMenuAlign = 14,
    EvCustomMenuSettings = 15,
    EvCustomCliRefresh = 20,
    EvCustomTimerTick = 21,
} FmCustomEvent;

typedef enum {
    BgJobNone = 0,
    BgJobSeek = 1,
    BgJobScan = 2,
    BgJobAlign = 3,
    BgJobLegacyPoll = 4, /* Only used if triggered via CLI for A/B noise testing */
} FmBgJob;

typedef struct {
    uint32_t freq_khz;
    char name[FMT_NAME_LEN];
} FmStation;

typedef struct {
    uint32_t last_freq_khz;
    uint32_t step_khz;         /* 50 or 100 kHz */
    TeaAudioMode audio_mode;   /* Auto-Mono (default), Mono, Stereo */
    TeaInjMode inj_mode;       /* Auto (default), High, Low */
    bool hcc;                  /* High Cut Control: true (default) */
    bool snc;                  /* Stereo Noise Cancelling: true (default) */
    bool smute;                /* Soft-Mute: false (default on indoor whip antenna) */
    bool deemph_75us;          /* false = 50 us EU (default) */
    int8_t offset;             /* -3 .. +3 PLL steps */
    uint8_t seek_threshold;    /* Default 6 */
    uint8_t stereo_threshold;  /* Auto-Mono switches to Stereo at >= 10 */
    bool use_5v_pin1;          /* false = Pin 9 3V3 (default, clean RF!), true = Pin 1 5V */
    bool keep_playing_on_exit; /* false (default) */
} FmSettings;

typedef struct {
    Gui* gui;
    Power* power;
    CliRegistry* cli;
    bool initial_otg;

    ViewDispatcher* vd;
    View* radio_view;
    View* fav_view;
    View* freq_view;
    View* scan_view;
    Submenu* menu;
    VariableItemList* settings_list;
    TextInput* text_input;

    VariableItem* vi_audio;
    VariableItem* vi_hcc;
    VariableItem* vi_snc;
    VariableItem* vi_smute;
    VariableItem* vi_inj;
    VariableItem* vi_offset;
    VariableItem* vi_step;
    VariableItem* vi_seek;
    VariableItem* vi_deemph;
    VariableItem* vi_power;
    VariableItem* vi_keep;

    FuriMutex* mutex;
    FuriTimer* timer;

    FmSettings set;
    FmStation favs[FMT_MAX_FAVS];
    uint8_t fav_count;
    uint8_t fav_sel;
    uint8_t fav_scroll;

    /* Current active hardware & cached status (NO idle polling!) */
    bool chip_present;
    bool user_muted;
    bool active_mono;
    TeaInjection active_inj;
    uint8_t last_regs[5];
    TeaStatus status;

    /* Background job state (timer only runs when job != BgJobNone) */
    FmBgJob job;
    int8_t seek_dir;           /* +1 up, -1 down */
    uint32_t seek_start_khz;
    uint32_t seek_cur_khz;
    uint32_t seek_peak_khz;
    uint8_t seek_peak_lvl;
    uint8_t seek_steps;
    bool no_station_notice;
    uint8_t align_ticks_left;  /* 15s antenna alignment countdown */

    /* Band scanner state */
    uint16_t scan_pos;
    uint16_t scan_cursor;
    uint8_t scan_rssi[FMT_SCAN_POINTS];
    uint8_t scan_valid[FMT_SCAN_POINTS];

    /* Direct frequency input state (5 digits: e.g. 1 0 1 . 1 0) */
    uint32_t edit_freq_khz;
    uint8_t edit_digit_idx; /* 0=10s MHz, 1=1s MHz, 2=100s kHz, 3=50/10s kHz */

    /* Naming state */
    int16_t naming_fav_idx;
    uint8_t return_view;
    char name_buf[FMT_NAME_LEN];

    /* CLI synchronization */
    volatile bool exiting;
    volatile uint32_t cli_busy;
} FmTunerApp;

/* Core tuning & power control (caller must hold app->mutex) */
void fm_apply_power_locked(FmTunerApp* app);
bool fm_tune_clean_locked(FmTunerApp* app, uint32_t freq_khz, bool probe_inj);
bool fm_refresh_status_once_locked(FmTunerApp* app);
void fm_stop_job_locked(FmTunerApp* app);
void fm_request_redraw(FmTunerApp* app);

/* Favorites & settings persistence */
uint32_t fm_clamp_freq(uint32_t khz);
uint32_t fm_parse_freq_str(const char* s);
void fm_format_freq_mhz(uint32_t khz, char* out, size_t out_size);
int fm_fav_find(const FmTunerApp* app, uint32_t khz, uint32_t tol_khz);
int fm_fav_upsert(FmTunerApp* app, uint32_t khz, const char* name);
void fm_fav_delete(FmTunerApp* app, uint8_t idx);
void fm_favs_sort(FmTunerApp* app);

void fm_settings_defaults(FmSettings* s);
void fm_storage_load_all(FmTunerApp* app);
void fm_storage_save_settings(const FmTunerApp* app);
void fm_storage_save_favs(const FmTunerApp* app);

/* USB CLI diagnostic command ("fmt") */
void fm_cli_register(FmTunerApp* app);
void fm_cli_unregister(FmTunerApp* app);
