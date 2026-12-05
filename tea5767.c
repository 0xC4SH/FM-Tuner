#include "tea5767.h"

#include <furi.h>
#include <furi_hal.h>
#include <string.h>

#define TEA_I2C_TIMEOUT_MS 50U

/* Byte 1 */
#define W1_MUTE   0x80U
#define W1_SM     0x40U

/* Byte 3 */
#define W3_SUD    0x80U
#define W3_SSL_LO 0x20U
#define W3_HLSI   0x10U
#define W3_MS     0x08U
#define W3_MR     0x04U
#define W3_ML     0x02U

/* Byte 4 */
#define W4_STBY   0x40U
#define W4_BL     0x20U
#define W4_XTAL   0x10U
#define W4_SMUTE  0x08U
#define W4_HCC    0x04U
#define W4_SNC    0x02U

/* Byte 5 */
#define W5_PLLREF 0x80U
#define W5_DTC    0x40U

/* Read bits */
#define R1_RF     0x80U
#define R1_BLF    0x40U
#define R3_STEREO 0x80U

bool tea5767_is_present(void) {
    furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
    bool ok = furi_hal_i2c_is_device_ready(&furi_hal_i2c_handle_external, TEA5767_I2C_ADDR, 10);
    furi_hal_i2c_release(&furi_hal_i2c_handle_external);
    return ok;
}

uint16_t tea5767_calc_pll(uint32_t freq_khz, TeaInjection inj, int8_t offset) {
    uint32_t f_hz = freq_khz * 1000UL;
    uint32_t lo_hz = (inj == TeaInjHigh) ? (f_hz + TEA5767_IF_HZ) : (f_hz - TEA5767_IF_HZ);
    /* Exact nearest-integer rounding: round(f_LO / 8192) = (f_LO + 4096) >> 13 */
    int32_t n = (int32_t)((lo_hz + (TEA5767_PLL_STEP_HZ / 2UL)) >> 13);
    n += (int32_t)offset;
    if(n < 0) n = 0;
    if(n > 0x3FFF) n = 0x3FFF;
    return (uint16_t)n;
}

void tea5767_build_regs(const TeaHwConfig* cfg, uint8_t regs[5]) {
    uint16_t n = tea5767_calc_pll(cfg->freq_khz, cfg->inj, cfg->offset);

    regs[0] = (uint8_t)((n >> 8) & 0x3FU);
    if(cfg->hard_mute) regs[0] |= W1_MUTE;

    regs[1] = (uint8_t)(n & 0xFFU);

    regs[2] = W3_SUD | W3_SSL_LO;
    if(cfg->inj == TeaInjHigh) regs[2] |= W3_HLSI;
    if(cfg->mono) regs[2] |= W3_MS;
    if(cfg->audio_mute_lr) regs[2] |= (W3_ML | W3_MR);

    /* 32.768 kHz watch crystal: XTAL=1, PLLREF=0, Europe/US band (BL=0) */
    regs[3] = W4_XTAL;
    if(cfg->standby) regs[3] |= W4_STBY;
    if(cfg->smute) regs[3] |= W4_SMUTE;
    if(cfg->hcc) regs[3] |= W4_HCC;
    if(cfg->snc) regs[3] |= W4_SNC;

    regs[4] = cfg->deemph_75us ? W5_DTC : 0x00U;
}

bool tea5767_write_regs(const uint8_t regs[5]) {
    furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
    bool ok = furi_hal_i2c_tx(
        &furi_hal_i2c_handle_external, TEA5767_I2C_ADDR, regs, 5, TEA_I2C_TIMEOUT_MS);
    furi_hal_i2c_release(&furi_hal_i2c_handle_external);
    return ok;
}

bool tea5767_apply(const TeaHwConfig* cfg, uint8_t regs_out[5]) {
    uint8_t regs[5];
    tea5767_build_regs(cfg, regs);
    if(regs_out) memcpy(regs_out, regs, 5);
    return tea5767_write_regs(regs);
}

bool tea5767_read_status(TeaInjection active_inj, TeaStatus* out) {
    uint8_t b[5] = {0};
    furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
    bool ok =
        furi_hal_i2c_rx(&furi_hal_i2c_handle_external, TEA5767_I2C_ADDR, b, 5, TEA_I2C_TIMEOUT_MS);
    furi_hal_i2c_release(&furi_hal_i2c_handle_external);

    memset(out, 0, sizeof(TeaStatus));
    out->ok = ok;
    if(!ok) return false;

    out->ready = (b[0] & R1_RF) != 0;
    out->band_limit = (b[0] & R1_BLF) != 0;
    out->pll = (uint16_t)(((uint16_t)(b[0] & 0x3FU) << 8) | b[1]);
    out->stereo = (b[2] & R3_STEREO) != 0;
    out->if_count = b[2] & 0x7FU;
    out->level = (b[3] >> 4) & 0x0FU;

    uint32_t lo_hz = (uint32_t)out->pll * TEA5767_PLL_STEP_HZ;
    uint32_t f_hz = (active_inj == TeaInjHigh) ? (lo_hz - TEA5767_IF_HZ) : (lo_hz + TEA5767_IF_HZ);
    out->tuned_khz = (f_hz + 500UL) / 1000UL;
    return true;
}

bool tea5767_probe_channel(
    uint32_t freq_khz,
    TeaInjection inj,
    bool hcc,
    bool snc,
    uint32_t settle_ms,
    TeaStatus* out) {
    TeaHwConfig cfg = {
        .freq_khz = freq_khz,
        .inj = inj,
        .offset = 0,
        .mono = false,
        .audio_mute_lr = true, /* Mutes speaker clicks while keeping IF counter running! */
        .hard_mute = false,    /* MUST stay false so IF counter measures properly! */
        .standby = false,
        .hcc = hcc,
        .snc = snc,
        .smute = false,
        .deemph_75us = false,
    };
    if(!tea5767_apply(&cfg, NULL)) {
        memset(out, 0, sizeof(TeaStatus));
        return false;
    }
    furi_delay_ms(settle_ms);
    return tea5767_read_status(inj, out);
}

static int32_t score_inj_side(const TeaStatus* on_ch, const TeaStatus* img_ch) {
    /* Center IF count on TEA5767 is ~54..55. Closer to 54 = less adjacent-image pulling! */
    int32_t if_dist = (int32_t)on_ch->if_count - 54;
    if(if_dist < 0) if_dist = -if_dist;
    int32_t score = (int32_t)on_ch->level * 6 - (int32_t)img_ch->level * 4 - if_dist;
    if(on_ch->if_count >= 46U && on_ch->if_count <= 62U) score += 15;
    return score;
}

TeaInjection tea5767_pick_injection(uint32_t freq_khz, bool hcc, bool snc) {
    TeaStatus on_hi = {0}, on_lo = {0};
    TeaStatus im_hi = {0}, im_lo = {0};
    /* Measure both image interference (+-450 kHz) AND on-channel IF centering! */
    tea5767_probe_channel(freq_khz + 450UL, TeaInjHigh, hcc, snc, 24, &im_hi);
    tea5767_probe_channel(freq_khz - 450UL, TeaInjLow, hcc, snc, 24, &im_lo);
    tea5767_probe_channel(freq_khz, TeaInjHigh, hcc, snc, 30, &on_hi);
    tea5767_probe_channel(freq_khz, TeaInjLow, hcc, snc, 30, &on_lo);

    int32_t s_hi = score_inj_side(&on_hi, &im_hi);
    int32_t s_lo = score_inj_side(&on_lo, &im_lo);
    return (s_lo > s_hi) ? TeaInjLow : TeaInjHigh;
}
