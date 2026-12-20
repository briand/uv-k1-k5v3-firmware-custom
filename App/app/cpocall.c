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

// Callsign drill for code practice

#include <string.h>

#include "app/cpo.h"
#include "app/cpocall.h"
#include "app/cwkeyer.h"
#include "app/cwmacro.h"
#include "driver/bk4819.h"
#include "driver/millis.h"
#include "external/printf/printf.h"
#include "fw_assets.h"
#include "misc.h"
#include "settings.h"
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
#include "app/cwsynth.h"
#endif
#ifdef ENABLE_FLASHLIGHT
#include "driver/gpio.h"
#include "py32f071_ll_gpio.h"
#endif

// How long OK/MISS stays up before the next attempt starts
#define CPO_CALL_RESULT_10MS 100
// Copy mode: pause after the operator's last character before answering "dit dit"
#define CPO_CALL_ACK_10MS 30
// Copy mode: how long a callsign revealed after the last allowed miss stays up
#define CPO_CALL_REVEAL_10MS 300
// Copy mode: misses allowed on one callsign before it is revealed
#define CPO_CALL_MAX_TRIES 3
// Keeps "999/999" inside the space the score gets on the WPM line
#define CPO_CALL_SCORE_MAX 999
// How long the line naming a step auto spacing took stays up
#define CPO_CALL_NOTICE_10MS 150
// Auto spacing: calls in a row copied on the first listen before the gaps narrow a step
#define CPO_CALL_AUTO_STREAK 5

// What the drill does next, once the operator stops keying and playback ends
typedef enum {
	CPO_STEP_NONE = 0,   // waiting on the operator
	CPO_STEP_RETRY,      // same callsign again (played in copy mode)
	CPO_STEP_NEXT,       // new callsign (played in copy mode)
	CPO_STEP_ACK,        // copy mode: "dit dit", then NEXT
} CPO_CallStep_t;

CPO_CallMode_t gCW_CpoCallMode = CPO_CALL_MODE_OFF;
char gCW_CpoCall[CPO_CALL_MAX_LEN + 1];
uint16_t gCW_CpoCallHits = 0;
uint16_t gCW_CpoCallMisses = 0;
CPO_CallResult_t gCW_CpoCallResult = CPO_CALL_RESULT_NONE;

// The drill's state, in one struct so the code reaches it all off one address
static struct {
	uint8_t pos;            // index in gCW_CpoCall of the next expected character
	uint8_t tries;          // misses on the current callsign
	uint8_t known;          // copy mode: leading characters confirmed by a partial + ?
	bool revealed;          // copy mode: the call may be shown in full
	CPO_CallStep_t step;
	bool paused;            // operator has paused since step was set
	bool clean;             // copy mode: no miss, ? or replay on this call yet
	uint8_t streak;         // copy mode: calls in a row copied clean
	uint8_t notice_10ms;    // counts down while the notice line is up
	uint16_t wait_10ms;     // counts down only while the operator is idle
	uint32_t rng_state;
} s;

// Common DX prefixes, two characters each (space-padded for one-letter prefixes)
static const char DX_PREFIXES[] FW_ASSET =
	"VEVAG M DLDKF I EAJAJHVKZLPYLUONPAOHSMLAOKSPHAYOUA9AS5EI";

static uint32_t Rand(void)
{
	// xorshift32: tiny and plenty random for picking callsign characters
	s.rng_state ^= s.rng_state << 13;
	s.rng_state ^= s.rng_state >> 17;
	s.rng_state ^= s.rng_state << 5;
	return s.rng_state;
}

uint32_t CPO_Call_Rand(void)
{
	return Rand();
}

static char RandLetter(uint8_t count)
{
	return 'A' + (char)(Rand() % count);
}

bool CPO_Call_IsDrill(void)
{
	return gCW_CpoCallMode == CPO_CALL_MODE_SEND || CPO_Call_IsCopyMode();
}

bool CPO_Call_IsCopyMode(void)
{
	return gCW_CpoCallMode == CPO_CALL_MODE_COPY;
}

// A call of any length the drills use, 4 to 6 characters
static int Generate(char *out)
{
	char *p = out;
	unsigned suffix_len;
	int dx = -1;

	if (Rand() % 3 != 0) {
		// US: 1x2, 1x3, 2x1, 2x2 or 2x3
		static const char US_FIRST[] = "KNW";
		const unsigned format = Rand() % 5;

		if (format < 2) {
			*p++ = US_FIRST[Rand() % 3];
			suffix_len = 2 + format;
		} else {
			if (Rand() % 4 == 0) {
				*p++ = 'A';
				*p++ = RandLetter(12);   // AA-AL
			} else {
				*p++ = US_FIRST[Rand() % 3];
				*p++ = RandLetter(26);
			}
			suffix_len = format - 1;
		}
	} else {
		dx = Rand() % ((sizeof(DX_PREFIXES) - 1) / 2);
		FW_ASSETS_Read(DX_PREFIXES + 2 * dx, p, 2);
		p += (p[1] == ' ') ? 1 : 2;
		suffix_len = 2 + Rand() % 2;
	}

	*p++ = '0' + (char)(Rand() % 10);
	while (suffix_len--) {
		*p++ = RandLetter(26);
	}
	*p = '\0';
	return dx;
}

int8_t CPO_Call_Generate(char out[CPO_CALL_MAX_LEN + 1])
{
	const unsigned max = gEeprom.CW_CALL_LEN;
	int dx;

	// Fold in the time the operator finished the last call so the sequence
	// doesn't repeat from session to session. xorshift must never sit at zero.
	s.rng_state ^= millis();
	if (s.rng_state == 0) {
		s.rng_state = 0x2545F491;
	}

	// At the longest setting a quarter of the calls go portable, on a call short
	// enough to take it: a DX call /P, a US call / another call area
	const bool portable = max >= CPO_CALL_MAX_LEN && Rand() % 4 == 0;

	// Calls that don't fit are drawn again, so the mix of the ones that do stays as is
	do {
		dx = Generate(out);
	} while (strlen(out) > (portable ? max - 2u : max));
	if (portable) {
		char *end = out + strlen(out);
		*end++ = '/';
		if (dx < 0) {
			const char *home = out;   // the area digit, a US call's only one
			while (*home < '0' || *home > '9') {
				home++;
			}
			*end = '0' + (char)((*home - '0' + 1 + Rand() % 9) % 10);
		} else {
			*end = 'P';
		}
		end[1] = '\0';
	}
	return dx;
}

// With practice tones on the DAC (under band noise) the drill's station sends on its
// own voice there, apart from the sidetone, so the operator can key over it;
// otherwise the keyer plays it
static void Play(const char *text, uint8_t eff_wpm)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	if (CPO_SynthOn()) {
		CWSYNTH_Send(CWSYNTH_STATION, text, gEeprom.CW_KEY_WPM, eff_wpm);
		return;
	}
#endif
	CW_StartTextPlayback(text, false, eff_wpm);
}

bool CPO_Call_Playing(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	if (CWSYNTH_IsSending(CWSYNTH_STATION)) {
		return true;
	}
#endif
	return gCW_PlaybackActive;
}

static void StopPlayback(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CWSYNTH_Cancel(CWSYNTH_STATION);
#endif
	if (!gCW_PlaybackActive) {
		return;
	}
	// CW_StopPlayback leaves the sidetone (and flashlight) as they are, which is
	// on when it lands mid-element
	CW_StopPlayback();
	BK4819_SetScrambleFrequencyControlWord(0);
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CPO_Sidetone(false, false);   // and let the stations and noise back in
#endif
#ifdef ENABLE_FLASHLIGHT
	GPIO_ResetOutputPin(GPIO_PIN_FLASHLIGHT);
#endif
}

// The effective speed in use, counting off as the keyer speed
static uint8_t SpacingWPM(void)
{
	const uint8_t eff_wpm = CPO_Call_EffectiveWPM();
	return eff_wpm ? eff_wpm : gEeprom.CW_KEY_WPM;
}

// Reaching the keyer speed is stored as off, so raising the keyer speed later doesn't
// bring the spacing back
void CPO_Call_SetSpacing(uint8_t eff_wpm)
{
	gEeprom.CW_FARNSWORTH_WPM = (eff_wpm >= gEeprom.CW_KEY_WPM) ? 0 : eff_wpm;
	s.streak = 0;
}

// A step auto spacing takes, named on the notice line
static void AutoStep(bool narrower)
{
	uint8_t eff_wpm = SpacingWPM();

	if (narrower) {
		eff_wpm++;
	} else if (eff_wpm > CW_FARNSWORTH_WPM_MIN) {
		eff_wpm--;
	}
	CPO_Call_SetSpacing(eff_wpm);
	s.notice_10ms = CPO_CALL_NOTICE_10MS;
	gUpdateDisplay = true;
}

// Copy mode, a call copied: a run of them copied on the first listen narrows the
// gaps a step under auto spacing
static void CountCopy(void)
{
	if (!s.clean) {
		s.streak = 0;
	} else if (++s.streak >= CPO_CALL_AUTO_STREAK) {
		s.streak = 0;
		if (gEeprom.CW_FARNSWORTH_AUTO && CPO_Call_EffectiveWPM() != 0) {
			AutoStep(true);
		}
	}
}

static void Schedule(CPO_CallStep_t step, uint16_t wait_10ms)
{
	s.step = step;
	s.wait_10ms = wait_10ms;
	s.paused = false;
}

// Start an attempt on a new callsign (NEXT) or the same one (RETRY). play is false
// when the operator is already keying, so playback doesn't talk over them.
static void Begin(CPO_CallStep_t step, bool play)
{
	s.step = CPO_STEP_NONE;
	if (step == CPO_STEP_NEXT) {
		CPO_Call_Generate(gCW_CpoCall);
		s.tries = 0;
		s.known = 0;
		s.revealed = false;
		s.clean = true;
	}
	gCW_CpoCallResult = CPO_CALL_RESULT_NONE;
	s.pos = 0;
	CW_ClearTxDisplay();
	if (play && CPO_Call_IsCopyMode()) {
		Play(gCW_CpoCall, CPO_Call_EffectiveWPM());
	}
	gUpdateDisplay = true;
}

void CPO_Call_SetMode(CPO_CallMode_t mode)
{
	StopPlayback();
	gCW_CpoCallMode = mode;
	gCW_CpoCallHits = 0;
	gCW_CpoCallMisses = 0;
	s.streak = 0;
	s.notice_10ms = 0;
	Begin(CPO_STEP_NEXT, false);
	if (CPO_Call_IsCopyMode()) {
		Schedule(CPO_STEP_RETRY, 0);   // first play, held until the keyer is idle
	}
}

void CPO_Call_Restart(void)
{
	// After a hit or a reveal the next callsign is already on its way
	if (!CPO_Call_IsDrill()
		|| s.step == CPO_STEP_NEXT || s.step == CPO_STEP_ACK) {
		return;
	}
	StopPlayback();
	s.clean = false;
	Schedule(CPO_STEP_RETRY, 0);
}

uint8_t CPO_Call_EffectiveWPM(void)
{
	const uint8_t eff_wpm = gEeprom.CW_FARNSWORTH_WPM;
	return (eff_wpm != 0 && eff_wpm < gEeprom.CW_KEY_WPM) ? eff_wpm : 0;
}

void CPO_Call_SetAutoSpacing(bool on)
{
	gEeprom.CW_FARNSWORTH_AUTO = on;
	s.streak = 0;
}

void CPO_Call_OnChar(char ch)
{
	if (!CPO_Call_IsDrill()) {
		return;
	}

	if (s.step != CPO_STEP_NONE) {
		// Only a retry can be cut short, and only by a fresh attempt after a pause.
		// Characters that finish off the word that missed are ignored.
		if (s.step != CPO_STEP_RETRY || !s.paused) {
			return;
		}
		Begin(CPO_STEP_RETRY, false);
		CW_AddToTxDisplay(ch, false);   // the encoder put it on the old line
	}

	if (ch == '?' && CPO_Call_IsCopyMode()) {
		// Asking for a repeat, as on the air: no penalty. Everything keyed before
		// the ? has already matched, so it goes on the notes (which only grow).
		if (s.pos > s.known) {
			s.known = s.pos;
		}
		s.clean = false;
		Schedule(CPO_STEP_RETRY, 0);
		gUpdateDisplay = true;
		return;
	}

	if (ch != gCW_CpoCall[s.pos]) {
		if (gCW_CpoCallMisses < CPO_CALL_SCORE_MAX) {
			gCW_CpoCallMisses++;
		}
		gCW_CpoCallResult = CPO_CALL_RESULT_MISS;
		s.clean = false;
		if (CPO_Call_IsCopyMode() && ++s.tries >= CPO_CALL_MAX_TRIES) {
			s.revealed = true;
			Schedule(CPO_STEP_NEXT, CPO_CALL_REVEAL_10MS);
			s.streak = 0;
			if (gEeprom.CW_FARNSWORTH_AUTO) {
				AutoStep(false);
			}
		} else {
			Schedule(CPO_STEP_RETRY, CPO_CALL_RESULT_10MS);
		}
	} else if (gCW_CpoCall[++s.pos] == '\0') {
		if (gCW_CpoCallHits < CPO_CALL_SCORE_MAX) {
			gCW_CpoCallHits++;
		}
		gCW_CpoCallResult = CPO_CALL_RESULT_HIT;
		if (CPO_Call_IsCopyMode()) {
			s.revealed = true;
			Schedule(CPO_STEP_ACK, CPO_CALL_ACK_10MS);
			CountCopy();
		} else {
			Schedule(CPO_STEP_NEXT, CPO_CALL_RESULT_10MS);
		}
	}
	gUpdateDisplay = true;
}

void CPO_Call_Tick10ms(void)
{
	if (s.notice_10ms > 0 && --s.notice_10ms == 0) {
		gUpdateDisplay = true;
	}

	// Steps wait for the operator to stop keying and for playback to finish, so
	// the drill never plays over them or scores the tail of a missed word
	if (s.step == CPO_STEP_NONE || CPO_Call_Playing() || !CW_KeyerIsIdle()) {
		return;
	}
	s.paused = true;
	if (s.wait_10ms > 0) {
		s.wait_10ms--;
		return;
	}
	if (s.step == CPO_STEP_ACK) {
		Play("EE", 0);
		Schedule(CPO_STEP_NEXT, CPO_CALL_RESULT_10MS);
		return;
	}
	Begin(s.step, true);
}

void CPO_Call_GetCallLine(char out[CPO_CALL_LINE_SIZE])
{
	if (gCW_CpoCallMode == CPO_CALL_MODE_SEND || s.revealed) {
		strcpy(out, gCW_CpoCall);
		return;
	}
	// s.known stops short of the full call: keying the last character is a hit
	memcpy(out, gCW_CpoCall, s.known);
	out[s.known] = '?';
	out[s.known + 1] = '\0';
}

bool CPO_Call_GetNotice(char out[CPO_CALL_NOTICE_SIZE])
{
	if (s.notice_10ms == 0) {
		return false;
	}
	if (CPO_Call_EffectiveWPM() != 0) {
		sprintf_(out, "Spacing %u WPM", CPO_Call_EffectiveWPM());
	} else {
		strcpy(out, "Farnsworth off");
	}
	return true;
}
