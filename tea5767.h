#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TEA5767_I2C_ADDR     0xC0U
#define TEA5767_BAND_MIN_KHZ 87500UL
#define TEA5767_BAND_MAX_KHZ 108000UL
#define TEA5767_IF_HZ        225000UL
#define TEA5767_PLL_STEP_HZ  8192UL

/* Valid IF counter window per Philips TEA5767 datasheet (0x31..0x3E = 49..62, center ~55) */
#define TEA5767_IF_MIN       48U
#define TEA5767_IF_MAX       63U

typedef enum {
    TeaInjLow = 0,
    TeaInjHigh = 1,
} TeaInjection;

typedef enum {
    TeaInjModeAuto = 0,
    TeaInjModeHigh = 1,
    TeaInjModeLow = 2,
} TeaInjMode;

typedef enum {
    TeaAudioAuto = 0,   /* Mono below stereo threshold, Stereo on strong clean signal */
    TeaAudioMono = 1,   /* Forced Mono: lowest hiss (~20 dB SNR improvement) */
    TeaAudioStereo = 2, /* Forced Stereo */
} TeaAudioMode;

typedef struct {
    uint32_t freq_khz;
    TeaInjection inj;
    int8_t offset;       /* Fine PLL step trim (-4 .. +4, each step = 8.192 kHz) */
    bool mono;           /* MS bit: true = force mono */
    bool audio_mute_lr;  /* ML+MR bits: mutes L/R audio while keeping IF counter active! */
    bool hard_mute;      /* W1_MUTE bit: full mute (note: disables IF counter) */
    bool standby;        /* W4_STBY bit */
    bool hcc;            /* High Cut Control */
    bool snc;            /* Stereo Noise Cancelling */
    bool smute;          /* Soft Mute */
    bool deemph_75us;    /* false = 50 us (Europe), true = 75 us (USA) */
} TeaHwConfig;

typedef struct {
    bool ok;
    bool ready;
    bool band_limit;
    bool stereo;
    uint8_t if_count;
    uint8_t level;
    uint16_t pll;
    uint32_t tuned_khz;
} TeaStatus;

bool tea5767_is_present(void);

uint16_t tea5767_calc_pll(uint32_t freq_khz, TeaInjection inj, int8_t offset);

void tea5767_build_regs(const TeaHwConfig* cfg, uint8_t regs[5]);

bool tea5767_write_regs(const uint8_t regs[5]);

bool tea5767_apply(const TeaHwConfig* cfg, uint8_t regs_out[5]);

bool tea5767_read_status(TeaInjection active_inj, TeaStatus* out);

/* Measures RSSI + IF counter silently using ML+MR audio mute (keeping W1_MUTE=0 so IF counter works!) */
bool tea5767_probe_channel(
    uint32_t freq_khz,
    TeaInjection inj,
    bool hcc,
    bool snc,
    uint32_t settle_ms,
    TeaStatus* out);

/* Philips AN10133 image rejection check: compares f+450 kHz vs f-450 kHz and picks quieter side */
TeaInjection tea5767_pick_injection(uint32_t freq_khz, bool hcc, bool snc);

static inline bool tea5767_if_is_valid(uint8_t if_count) {
    return (if_count >= TEA5767_IF_MIN) && (if_count <= TEA5767_IF_MAX);
}
