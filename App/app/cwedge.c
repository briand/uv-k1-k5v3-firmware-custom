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

// Break-in sidetone edge sweep, see cwedge.h.
//
// Recording layout, all from the first sync element's onset:
//   sync:   3 elements of 200 ms, 200 ms apart, today's sequence
//   cells:  from 3000 ms, one every CELL_MS, CELLS of them, the variants of
//           s_cell in turn, twice over:
//           12 elements alternating dit and dah at 20 WPM, 60 ms apart,
//           then 4 dahs 200 ms apart, gaps long enough to hear a leak on
//           another receiver (the hang time must be at least 300 ms),
//           then silence through the return to RX
//   sync:   the same 3 elements again, then a wait through its return to RX
// Fixed timing, so cells are found by position. The variant is taken at each
// key-down; its key-up and the return to RX use the same one.
//
// Leak test: with the hang time 1 s or more, the sweep plays this instead, for a
// second receiver to measure any carrier between elements over long gaps:
//   sync as above, then from 3000 ms LEAK_BLOCKS blocks alternating today's
//   sequence (even) and the PA_GAIN key-up (odd): LEAK_ELEMS elements of
//   LEAK_ON_MS, (hang - LEAK_ON_MS) apart, then the hang plus 1500 ms so the
//   transmission ends; then the end sync.
//
// Earlier sweeps and their results are in the working document, not the repo.

#ifdef ENABLE_CW_EDGE_SWEEP

#include <stdint.h>

#include "app/cwedge.h"

#include "app/cwkeyer.h"
#include "driver/millis.h"
#include "misc.h"
#include "settings.h"

#define SYNC_ELEMS     3u
#define SYNC_ON_MS     200u
#define SYNC_OFF_MS    200u
#define SYNC_MS        (SYNC_ELEMS * (SYNC_ON_MS + SYNC_OFF_MS))
#define CELLS_AT_MS    3000u
#define CELLS          8u
#define CELL_MS        6000u
#define FAST_ELEMS     12u
#define SLOW_ELEMS     4u
#define DIT_MS         60u
#define DAH_MS         180u
#define GAP_MS         60u
#define SLOW_GAP_MS    200u
#define END_SYNC_AT_MS (CELLS_AT_MS + CELLS * CELL_MS)
#define END_MS         (END_SYNC_AT_MS + SYNC_MS + 2500u)  // through the last return to RX
#define LEAK_MIN_HANG  1000u
#define LEAK_BLOCKS    6u
#define LEAK_ELEMS     5u
#define LEAK_ON_MS     300u

// today's sequence as the control, then the PA_GAIN key-up with the ramp in the
// hang's last part: Tone1 frozen and a 120 ms DAC ramp (sweep 6's overlap), and
// Tone1 off at key-up with a 120 ms ramp and with a 5 ms one
static const uint8_t s_cell[] = {
	0,
	CW_EDGE_KEEP | CW_EDGE_PA_GAIN | CW_EDGE_OVERLAP | CW_EDGE_RAMP_120,
	CW_EDGE_KEEP | CW_EDGE_PA_GAIN | CW_EDGE_OVERLAP | CW_EDGE_RAMP_120 | CW_EDGE_TONE1_OFF,
	CW_EDGE_KEEP | CW_EDGE_PA_GAIN | CW_EDGE_OVERLAP | CW_EDGE_TONE1_OFF,
};

uint8_t gCW_EdgeVariant;

static bool     s_running;
static bool     s_keyed;
static uint32_t s_start;
static uint32_t s_leakGap;    // 0 for the cells, else the leak test's gap
static uint32_t s_leakBlock;  // one leak test block, ms
static uint32_t s_end;

void CW_Edge_Toggle(void)
{
	if (s_running) {
		s_running = false;  // the next poll keys up if an element is on
		return;
	}
	const uint32_t hang = gEeprom.CW_HANG_10MS * 10u;
	if (hang >= LEAK_MIN_HANG) {
		s_leakGap   = hang - LEAK_ON_MS;
		s_leakBlock = LEAK_ELEMS * LEAK_ON_MS + (LEAK_ELEMS - 1u) * s_leakGap + hang + 1500u;
		s_end       = CELLS_AT_MS + LEAK_BLOCKS * s_leakBlock + SYNC_MS + hang + 1500u;
	} else {
		s_leakGap = 0;
		s_end     = END_MS;
	}
	s_running = true;
	s_start = millis();
}

bool CW_Edge_Active(void)
{
	return s_running || s_keyed;
}

static bool SyncKeyed(uint32_t ms)
{
	return ms < SYNC_MS && ms % (SYNC_ON_MS + SYNC_OFF_MS) < SYNC_ON_MS;
}

static bool LeakKeyed(uint32_t ms, uint8_t *variant)
{
	ms -= CELLS_AT_MS;
	const uint32_t b = ms / s_leakBlock;
	if (b >= LEAK_BLOCKS)
		return SyncKeyed(ms - LEAK_BLOCKS * s_leakBlock);
	if (b & 1u)
		*variant = CW_EDGE_KEEP | CW_EDGE_PA_GAIN | CW_EDGE_OVERLAP | CW_EDGE_RAMP_120;
	ms %= s_leakBlock;
	const uint32_t period = LEAK_ON_MS + s_leakGap;
	return ms / period < LEAK_ELEMS && ms % period < LEAK_ON_MS;
}

// Whether the pattern has the key down at ms, and under which variant
static bool Keyed(uint32_t ms, uint8_t *variant)
{
	*variant = 0;
	if (ms < CELLS_AT_MS)
		return SyncKeyed(ms);
	if (s_leakGap)
		return LeakKeyed(ms, variant);
	if (ms >= END_SYNC_AT_MS)
		return SyncKeyed(ms - END_SYNC_AT_MS);

	ms -= CELLS_AT_MS;
	*variant = s_cell[(ms / CELL_MS) % ARRAY_SIZE(s_cell)];
	ms %= CELL_MS;
	for (uint8_t i = 0; i < FAST_ELEMS + SLOW_ELEMS; i++) {
		const bool     fast = i < FAST_ELEMS;
		const uint32_t len  = (!fast || (i & 1u)) ? DAH_MS : DIT_MS;
		const uint32_t gap  = fast ? GAP_MS : SLOW_GAP_MS;
		if (ms < len)
			return true;
		if (ms < len + gap)
			return false;
		ms -= len + gap;
	}
	return false;
}

CW_Action_t CW_Edge_Poll(CW_Action_t keyer)
{
	if (s_running && (keyer == CW_ACTION_CARRIER_ON || keyer == CW_ACTION_CARRIER_HOLD_ON))
		s_running = false;  // the operator's keying takes over
	if (s_running && millis_since(s_start) >= s_end)
		s_running = false;

	if (!s_running) {
		gCW_EdgeVariant = 0;  // the operator's keying gets today's sequence
		if (!s_keyed)
			return keyer;
		s_keyed = false;
		return CW_ACTION_CARRIER_OFF;
	}

	uint8_t variant;
	const bool want = Keyed(millis_since(s_start), &variant);
	if (want && !s_keyed) {
		s_keyed = true;
		gCW_EdgeVariant = variant;
		return CW_ACTION_CARRIER_ON;
	}
	if (want)
		return CW_ACTION_CARRIER_HOLD_ON;
	if (s_keyed) {
		s_keyed = false;
		return CW_ACTION_CARRIER_OFF;
	}
	return CW_ACTION_NONE;
}

#endif
