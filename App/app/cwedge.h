/* Copyright 2026 NR7Y
 * https://github.com/briand
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 *     Unless required by applicable law or agreed to in writing, software
 *     distributed under the License is distributed on an "AS IS" BASIS,
 *     WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *     See the License for the specific language governing permissions and
 *     limitations under the License.
 */

// Break-in sidetone edge sweep (ENABLE_CW_EDGE_SWEEP, a test build only).
// Long-press 9 on the main screen in CW with break-in on keys a fixed pattern
// through the real break-in TX path. Between elements TX_DSP and AF ALAM stay on,
// which keeps the sidetone edges clean, and key-up takes the RF down by clearing
// REG_30 PA_GAIN instead of TX_DSP (the issue #7 fix; leaving TX_DSP on alone
// brings the chirp back). TX_DSP is cleared once when the hang time ends. Tone1
// holds a level through the hang (REG_71 = 0 freezes it mid-cycle), and the DAC
// ramp down steps that level into ticks, one per DAC step, whatever the ramp's
// length (AF Rx Gain-2 doesn't reach the sidetone). The cells try turning Tone1
// off at key-up instead, so no level is held. It TRANSMITS: use
// a dummy load. Touching the key or paddle stops it. With the hang time at 1 s
// or more it plays a leak test of long gaps for the second receiver instead.
// Layouts in cwedge.c.

#ifndef APP_CWEDGE_H
#define APP_CWEDGE_H

#ifdef ENABLE_CW_EDGE_SWEEP

#include <stdbool.h>
#include <stdint.h>

#include "app/cwkeyer.h"

// Variant bits, read by RADIO_CW_Suspend and the return to RX in cwapp.c.
// 0 is today's sequence, which the operator's own keying always gets.
enum {
	CW_EDGE_KEEP     = 1u << 0,  // key-up: TX_DSP and ALAM stay; cleared at the hang's end
	CW_EDGE_PA_OFF   = 1u << 1,  // key-up: REG_36 = 0 (bias, PA-CTL output and PA gain off)
	CW_EDGE_PA_GAIN  = 1u << 2,  // key-up: REG_30 PA_GAIN cleared
	CW_EDGE_RAMP_120 = 1u << 3,  // hang end: the DAC ramp down takes 120 ms, not 5
	CW_EDGE_OVERLAP  = 1u << 4,  // the ramp runs in the hang's last part, not after it
	CW_EDGE_TONE1_OFF = 1u << 5, // key-up: Tone1 off (REG_70 = 0), not frozen (REG_71 = 0)
};

extern uint8_t gCW_EdgeVariant;

void        CW_Edge_Toggle(void);  // start, or stop a running sweep
bool        CW_Edge_Active(void);
// Replaces the keyer's action while the sweep runs; a key or paddle press stops it
CW_Action_t CW_Edge_Poll(CW_Action_t keyer);

#endif

#endif
