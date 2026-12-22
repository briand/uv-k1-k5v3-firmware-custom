/* Audio lab: see cwlab.h. RAM only, nothing is saved. */
#include <string.h>

#include "app/action.h"
#include "app/cwlab.h"
#include "driver/bk4819.h"
#include "driver/millis.h"
#include "driver/systick.h"
#include "functions.h"
#include "misc.h"
#include "radio.h"
#include "settings.h"

#define START_MS 200u

uint8_t gCW_LabVariant;
uint8_t gCW_LabToneGain, gCW_LabDacGain, gCW_LabSettleMs = 30;

__attribute__((used)) CW_LabTrace_t gCW_LabTrace[CW_LAB_TRACE_LEN];
__attribute__((used)) uint16_t      gCW_LabTraceCount;  // writes logged; the ring keeps the last ones

void CW_Lab_Trace(uint8_t reg, uint16_t value)
{
    gCW_LabTrace[gCW_LabTraceCount % CW_LAB_TRACE_LEN] = (CW_LabTrace_t){ (uint16_t)millis(), reg, value };
    gCW_LabTraceCount++;
}

static uint16_t s_pairs[CW_LAB_MAX_ELEMENTS * 2u];
static uint8_t  s_elements;
static uint8_t  s_element;
static bool     s_keyed;
static uint32_t s_since;  // when the current wait began
static uint32_t s_wait;

// Blocking, one DAC code at a time from the current one
void CW_Lab_RampDac(uint8_t to)
{
    uint8_t       gain  = BK4819_ReadRegister(BK4819_REG_48) & 0xF;
    const uint8_t steps = gain > to ? gain - to : to - gain;
    const uint32_t us   = (gCW_LabVariant & CW_LAB_RAMP_FAST) ? 2500u : 5000u;
    while (gain != to) {
        gain += gain < to ? 1 : -1;
        BK4819_SetAfDacGain(gain);
        SYSTICK_DelayUs(us / steps);
    }
}

void CW_Lab_Setup(const CW_LabSetup_t *setup)
{
    gCW_LabVariant              = setup->variant;
    gCW_LabToneGain             = setup->tone_gain;
    gCW_LabDacGain              = setup->dac_gain;
    gCW_LabSettleMs             = setup->settle_ms;
    gEeprom.DUAL_WATCH          = DUAL_WATCH_OFF;
    gEeprom.CROSS_BAND_RX_TX    = CROSS_BAND_OFF;
    gEeprom.CW_BREAKIN_ENABLE   = setup->breakin;
    gEeprom.CW_HANG_10MS        = setup->hang10ms;
    gEeprom.CW_SIDETONE_LEVEL   = setup->level;
    gEeprom.CW_TONE_FREQUENCY   = setup->tone10hz;

    gEeprom.CW_KEY_WPM          = setup->wpm;
    gEeprom.FMC_HANG_10MS       = setup->hang10ms;
    gEeprom.CW_KEY_INPUT        = CW_KEY_FLAG_SIDE1;  // paddles, for CW_Lab_Paddle
    gEeprom.CW_KEYER_MODE       = CW_IAMBIC_MODE_B;

    if (setup->cross) {
        VFO_Info_t *rx = &gEeprom.VfoInfo[!gEeprom.TX_VFO];
        gEeprom.CROSS_BAND_RX_TX      = 1;
        rx->Modulation                = MODULATION_FM;
        rx->freq_config_RX.Frequency  = 44600000;
        rx->freq_config_TX.Frequency  = 44600000;
        RADIO_ConfigureSquelchAndOutputPower(rx);
    }

    VFO_Info_t *vfo = &gEeprom.VfoInfo[gEeprom.TX_VFO];
    vfo->Modulation                = setup->fmc ? MODULATION_FMC : MODULATION_CW;
    vfo->OUTPUT_POWER              = setup->power;
    vfo->freq_config_RX.Frequency  = setup->frequency;
    vfo->freq_config_TX.Frequency  = setup->frequency;
    vfo->TX_OFFSET_FREQUENCY_DIRECTION = TX_OFFSET_FREQUENCY_DIRECTION_OFF;
    RADIO_ApplyOffset(vfo);
    RADIO_ConfigureSquelchAndOutputPower(vfo);
    RADIO_SelectVfos();
    RADIO_SetupRegisters(true);
    CW_KeyerReconfigure(true);

    // RX is in FOREGROUND now. CW's squelch opens by default: open it, then close it again
    if (setup->monitor || !setup->fmc)
        ACTION_Monitor();
    if (!setup->monitor && !setup->fmc)
        ACTION_Monitor();
    gUpdateDisplay = true;
    gUpdateStatus  = true;
}

void CW_Lab_Key(const uint16_t *onoff, uint8_t elements)
{
    if (elements > CW_LAB_MAX_ELEMENTS)
        elements = CW_LAB_MAX_ELEMENTS;
    memcpy(s_pairs, onoff, elements * 2u * sizeof(s_pairs[0]));
    s_elements = elements;
    s_element  = 0;
    gCW_LabTraceCount = 0;
    s_since    = millis();
    s_wait     = START_MS;
}

static uint8_t  s_paddle;
static uint32_t s_paddle_start, s_paddle_ms;

void CW_Lab_Paddle(uint8_t mask, uint16_t ms)
{
    s_paddle       = mask;
    s_paddle_start = millis();
    s_paddle_ms    = ms + START_MS;
}

bool CW_Lab_ReadPaddle(bool *dit, bool *dah)
{
    if (!s_paddle)
        return false;
    const uint32_t ms = millis_since(s_paddle_start);
    if (ms >= s_paddle_ms)
        s_paddle = 0;
    *dit = ms >= START_MS && (s_paddle & 1);
    *dah = ms >= START_MS && (s_paddle & 2);
    return true;
}

// Stands in for the keyer while a pattern runs. Times run from each edge's own
// deadline, so a late poll doesn't stretch the pattern.
CW_Action_t CW_Lab_Poll(CW_Action_t keyer)
{
    if (s_element >= s_elements)
        return keyer;

    if (millis_since(s_since) < s_wait)
        return s_keyed ? CW_ACTION_CARRIER_HOLD_ON : CW_ACTION_NONE;

    s_since += s_wait;
    if (!s_keyed) {
        s_keyed = true;
        s_wait  = s_pairs[s_element * 2u];
        CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_KEY_DOWN);
        return CW_ACTION_CARRIER_ON;
    }
    s_keyed = false;
    s_wait  = s_pairs[s_element * 2u + 1u];
    s_element++;
    CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_KEY_UP);
    return CW_ACTION_CARRIER_OFF;
}
