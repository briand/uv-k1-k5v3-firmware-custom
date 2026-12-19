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

// Sidetone calibration sweep, see cwsweep.h.
//
// Recording layout, all from the first sync beep's onset:
//   sync:  3 beeps at tone gain 127 / DAC 15, 200 ms on, 200 ms off
//   gap:   1000 ms of silence
//   grid:  for DAC 0..15 (outer), for each tone gain in s_tone (inner):
//          CELL_ON_10MS of tone, then CELL_OFF_10MS of silence
//   sync:  the same 3 beeps again, then the sidetone goes back to CWvol
// Fixed timing, so cells are found by position even where a quiet one is
// lost in the noise.

#ifdef ENABLE_CW_SIDETONE_SWEEP

#include <stdint.h>

#include "app/cwsweep.h"

#include "app/cwkeyer.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "misc.h"
#include "settings.h"

#define SYNC_BEEPS      3u
#define SYNC_ON_10MS    20u
#define SYNC_OFF_10MS   20u
#define LEAD_GAP_10MS   100u
#define CELL_ON_10MS    80u
#define CELL_OFF_10MS   20u
#define DAC_STEPS       16u

static const uint8_t s_tone[] = { 4, 8, 16, 24, 32, 48, 64, 96, 127 };

typedef enum {
	SWEEP_OFF = 0,
	SWEEP_SYNC_IN,
	SWEEP_LEAD_GAP,
	SWEEP_GRID,
	SWEEP_SYNC_OUT,
} SweepPhase_t;

static SweepPhase_t s_phase;
static uint16_t     s_step;   // beep or cell index within the phase
static uint16_t     s_10ms;   // ticks into the current beep or cell

static void Play(uint8_t tone_gain, uint8_t dac_gain)
{
	BK4819_WriteRegister(BK4819_REG_70, BK4819_REG_70_TONE1_VALUE(tone_gain));
	BK4819_SetAfDacGain(dac_gain);
	BK4819_SetScrambleFrequencyControlWord(gEeprom.CW_TONE_FREQUENCY * 10);
}

static void Silence(void)
{
	BK4819_SetScrambleFrequencyControlWord(0);
}

static void Stop(void)
{
	Silence();
	CW_ApplySidetoneGain();  // back to the CWvol level
	s_phase = SWEEP_OFF;
}

void CW_Sweep_Toggle(void)
{
	if (s_phase != SWEEP_OFF) {
		Stop();
		return;
	}
	s_phase = SWEEP_SYNC_IN;
	s_step  = 0;
	s_10ms  = 0;
}

bool CW_Sweep_Active(void)
{
	return s_phase != SWEEP_OFF;
}

// One beep of the sync mark; true when all of them are done
static bool SyncTick(void)
{
	if (s_10ms == 0)
		Play(127, 15);
	else if (s_10ms == SYNC_ON_10MS)
		Silence();

	if (++s_10ms < SYNC_ON_10MS + SYNC_OFF_10MS)
		return false;
	s_10ms = 0;
	return ++s_step >= SYNC_BEEPS;
}

void CW_Sweep_Tick10ms(void)
{
	switch (s_phase) {
	case SWEEP_SYNC_IN:
		if (SyncTick()) {
			s_phase = SWEEP_LEAD_GAP;
			s_step  = 0;
		}
		break;

	case SWEEP_LEAD_GAP:
		if (++s_10ms >= LEAD_GAP_10MS) {
			s_phase = SWEEP_GRID;
			s_10ms  = 0;
		}
		break;

	case SWEEP_GRID:
		if (s_10ms == 0)
			Play(s_tone[s_step % ARRAY_SIZE(s_tone)], (uint8_t)(s_step / ARRAY_SIZE(s_tone)));
		else if (s_10ms == CELL_ON_10MS)
			Silence();

		if (++s_10ms >= CELL_ON_10MS + CELL_OFF_10MS) {
			s_10ms = 0;
			if (++s_step >= DAC_STEPS * ARRAY_SIZE(s_tone)) {
				s_phase = SWEEP_SYNC_OUT;
				s_step  = 0;
			}
		}
		break;

	case SWEEP_SYNC_OUT:
		if (SyncTick())
			Stop();
		break;

	default:
		break;
	}
}

#endif
