/* Audio lab (ENABLE_CW_AUDIO_LAB, the CWlab preset): the bench sets the radio up and
 * keys it over serial. It transmits: dummy load only. Never in a release build. */
#ifndef APP_CWLAB_H
#define APP_CWLAB_H

#include <stdint.h>
#include "app/cwkeyer.h"

typedef struct __attribute__((packed)) {
    uint32_t frequency;  // 10 Hz units
    uint8_t  power;      // OUTPUT_POWER_*
    uint8_t  breakin;
    uint16_t hang10ms;
    uint8_t  level;      // CW sidetone level, 0-15
    uint8_t  tone10hz;   // 60 = 600 Hz
    uint8_t  monitor;
    uint8_t  variant;    // CW_LAB_* bits, what the hang's end does
    uint8_t  tone_gain;  // with dac_gain, replaces the level's gain pair; 0 = the table's
    uint8_t  dac_gain;
    uint8_t  settle_ms;  // after TX_DSP goes off (30 in the release code)
    uint8_t  fmc;        // 1 = FMC instead of CW
    uint8_t  cross;      // 1 = cross-band, receiving FM on the other VFO
    uint8_t  wpm;
} CW_LabSetup_t;

#define CW_LAB_AMP_OFF 0x01u  // speaker amp off before the DAC fade, on again with RX
#define CW_LAB_AF_MUTE 0x02u  // REG_47 to mute before the DAC fade
#define CW_LAB_NO_FADE 0x04u  // one DAC step to 0 at the hang's end instead of the fade

#define CW_LAB_RESET_DSP 0x08u  // key-up: pulse TX_DSP after freezing Tone1, which resets its level to 0
#define CW_LAB_RESET_31 0x10u  // key-up: the same with REG_31 bit 5

#define CW_LAB_RAMP_DOWN 0x20u  // key-up: DAC to 0 over ~5 ms while the tone still plays
#define CW_LAB_RAMP_UP   0x40u  // key-down: DAC up from 0 over ~5 ms as the tone starts
#define CW_LAB_RAMP_FAST 0x80u  // both in ~2.5 ms

// register write log, read from RAM over SWD; reg 0xFF marks a lab event
#define CW_LAB_TRACE_LEN 256u
#define CW_LAB_MARK      0xFFu
enum { CW_LAB_MARK_KEY_DOWN = 1, CW_LAB_MARK_KEY_UP, CW_LAB_MARK_FADE, CW_LAB_MARK_AMP_OFF,
       CW_LAB_MARK_SETTLE, CW_LAB_MARK_END_TX, CW_LAB_MARK_END_TX_DONE };
typedef struct {
    uint16_t ms;
    uint16_t reg;
    uint16_t value;
} CW_LabTrace_t;

extern uint8_t gCW_LabVariant;
extern uint8_t gCW_LabToneGain, gCW_LabDacGain, gCW_LabSettleMs;
void CW_Lab_RampDac(uint8_t to);
void CW_Lab_Trace(uint8_t reg, uint16_t value);

#define CW_LAB_MAX_ELEMENTS 48u

void        CW_Lab_Setup(const CW_LabSetup_t *setup);
// onoff holds (key down ms, key up ms) pairs; keying starts 200 ms from now
void        CW_Lab_Key(const uint16_t *onoff, uint8_t elements);
CW_Action_t CW_Lab_Poll(CW_Action_t keyer);
// hold the paddles (bit 0 dit, bit 1 dah) for ms, through the real keyer
void        CW_Lab_Paddle(uint8_t mask, uint16_t ms);
bool        CW_Lab_ReadPaddle(bool *dit, bool *dah);

#endif
