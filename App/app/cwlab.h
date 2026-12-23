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
    uint8_t  input;      // 0 iambic paddles, 1 straight key, 2 bug
    uint8_t  unused[3];
    uint8_t  fmc;        // 1 = FMC instead of CW
    uint8_t  cross;      // 1 = cross-band, receiving FM on the other VFO
    uint8_t  wpm;
} CW_LabSetup_t;

// register write log, read from RAM over SWD; reg 0xFF marks a lab event
#define CW_LAB_TRACE_LEN 256u
#define CW_LAB_MARK      0xFFu
enum { CW_LAB_MARK_KEY_DOWN = 1, CW_LAB_MARK_KEY_UP };
typedef struct {
    uint16_t ms;
    uint16_t reg;
    uint16_t value;
} CW_LabTrace_t;

void CW_Lab_Trace(uint8_t reg, uint16_t value);

#define CW_LAB_MAX_ELEMENTS 48u

void        CW_Lab_Setup(const CW_LabSetup_t *setup);
// onoff holds (key down ms, key up ms) pairs; keying starts 200 ms from now
void        CW_Lab_Key(const uint16_t *onoff, uint8_t elements);
CW_Action_t CW_Lab_Poll(CW_Action_t keyer);
// hold the paddles (bit 0 dit, bit 1 dah) for ms, through the real keyer. Bits 4-7: how
// many times, ms apart (0 = once). Bit 2: each release bounces, closed again from 3 to 8 ms
void        CW_Lab_Paddle(uint8_t mask, uint16_t ms);
bool        CW_Lab_ReadPaddle(bool *dit, bool *dah);

#endif
