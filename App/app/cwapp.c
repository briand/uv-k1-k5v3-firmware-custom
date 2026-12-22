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

// CW application-level update loop and end-of-transmission handling
// Extracted from app.c to give CW its own independent PTT / EOT path.

#include <stdint.h>
#include <stdbool.h>

#include "app/cwapp.h"
#ifdef ENABLE_CW_AUDIO_LAB
#include "app/cwlab.h"
#endif
#include "app/cwkeyer.h"
#include "app/cwguard.h"
#include "app/cwmacro.h"
#include "app/cwpopup.h"
#include "app/cwrit.h"
#include "app/action.h"
#include "app/app.h"
#include "app/menu.h"
#include "audio.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "py32f071_ll_gpio.h"
#include "functions.h"
#include "misc.h"
#include "radio.h"
#include "settings.h"
#include "driver/backlight.h"
#include "driver/system.h"
#include "driver/millis.h"
#ifdef ENABLE_CODE_PRACTICE
#include "app/cpo.h"
#endif
#ifdef ENABLE_FLASHLIGHT
#include "app/flashlight.h"
#endif

// Local-only sidetone (no RF): ALAM and the sidetone's DAC gain keep the audio path
// through the gaps, and RX gets it back once the key has been up for the hang time,
// like break-in's suspend. Giving it back after every element swung the DAC gain
// between the sidetone's and RX's on each edge, which popped and let RX in between
// elements.
// Sidetone, FMC and RX-return state, in one zero-initialized struct so the
// tick reaches it from a single base address. Byte fields first: Thumb-1 byte
// loads only reach 31 bytes past the base.
static struct {
    bool     local_sidetone_held;  // ALAM and the sidetone gain own the audio path
    bool     local_keyed;          // tone on
#ifdef ENABLE_FEAT_NR7Y_FMC
    bool     fmc_wake;             // TX up for the wake press: keying isn't heard yet
    bool     fmc_tone;             // tone on
    bool     fmc_leadin;           // playback is waiting out its lead-in
    uint8_t  fmc_cue;              // 0 off, 1 first note, 2 second note
    bool     fmc_cue_falling;      // the end-of-TX cue, high note first
    bool     fmc_ending;           // hang ran out: TX drops when the falling cue is done
#endif
    bool     returningToRx;
    enum { RAMP_IDLE, RAMP_DOWN, RAMP_UP, RAMP_SETTLE } ramp;
    uint8_t  startGain;
    uint8_t  lastGain;
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
    uint8_t  noiseGain;
#endif
    uint32_t local_key_up_ms;      // when the tone last went off
#ifdef ENABLE_FEAT_NR7Y_FMC
    uint32_t fmc_up_ms;            // wake press: when its keys were last seen down
    uint32_t fmc_leadin_ms;        // when the lead-in started
    uint32_t fmc_cue_ms;           // when the current note started
#endif
    uint32_t rampStart;
} s_app;

// Holdoff to load when keying stops, from the CWdisp setting
static uint16_t TxDisplayHoldoff(void)
{
	switch (gEeprom.CW_DISPLAY_DURATION) {
		case CW_DISPLAY_5S:       return 5  * CW_DISPLAY_HOLDOFF_UNIT;
		case CW_DISPLAY_10S:      return 10 * CW_DISPLAY_HOLDOFF_UNIT;
		case CW_DISPLAY_INFINITE: return CW_TX_DISPLAY_HOLDOFF_INFINITE;
		default:                  return CW_DISPLAY_HOLDOFF_UNIT;
	}
}

static void LocalSidetoneRelease(void)
{
	s_app.local_sidetone_held = false;

	// Squelch closed: the sidetone turned the amp on by itself, and FM's squelch is
	// only the amp. It goes off before the AF returns to RX, or the noise comes through.
	if (!gEnableSpeaker) {
		AUDIO_AudioPathOff();
		SYSTEM_DelayMs(5);
	}
	// Tone1 off again for FM; in CW clearing REG_70 pops, so it stays on at 0 Hz
	if (gRxVfo->Modulation != MODULATION_CW)
		BK4819_WriteRegister(BK4819_REG_70, 0);

	RADIO_SetModulation(gRxVfo->Modulation);  // also puts RX's DAC gain (0xF) back
}

bool CW_LocalSidetoneHeld(void)
{
	return s_app.local_sidetone_held;
}

bool CW_LocalSidetoneKeyed(void)
{
	return s_app.local_keyed;
}

// The local sidetone's tone, always on the BK4819's tone generator. Practice hears of
// it too, to drop its stations and band noise out from under your sending.
static void LocalToneOn(bool cue)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CPO_Sidetone(true, cue);
#endif
	// gain before ALAM, so the tone path never opens at RX's DAC gain
	CW_ApplySidetoneGain();
	BK4819_SetAF(BK4819_AF_ALAM);
	BK4819_SetScrambleFrequencyControlWord(cue ? CW_ERROR_TONE_HZ : gEeprom.CW_TONE_FREQUENCY * 10);
}

static void LocalToneOff(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CPO_Sidetone(false, false);
#endif
	// ALAM and the sidetone gain stay until the hang time passes (CPO keeps them)
	BK4819_SetScrambleFrequencyControlWord(0);
}

#ifdef ENABLE_FEAT_NR7Y_FMC
// FMC keying. The transmitter is FM's, carrier and PA up for the whole transmission;
// keying only moves Tone1 between the CW pitch and 0 Hz. FM receivers and repeaters
// miss the first fraction of a second of audio, so a transmission opens silent: the
// first key press (the wake key-up) only keys TX up, and playback, which has no
// wake press, waits out FMC_LEADIN_MS of silent carrier before its first element.
#define FMC_LEADIN_MS  400
#define FMC_WAKE_RELEASE_MS  20   // keys up this long ends the wake press (contact bounce)

// TX cues: a short rising two-note "ba-doop" on the wake press, telling the operator
// TX is up but nothing is being sent yet, and the same notes falling once the hang
// time runs out, just before TX drops. They play on the sidetone's tone generator,
// which in FMC also drives the modulator, so the TX audio is muted while they play.
// An experiment: the notes and lengths are constants to tune by ear.
bool gFMC_TxCues = true;

#define FMC_CUE_NOTE1_MS     100
#define FMC_CUE_NOTE2_MS     100
#define FMC_CUE_TX_START_MS  40     // added to the rising cue's first note, whose start
                                    // is lost while the audio comes up after TX starts
#define FMC_CUE_LOW_HZ       350
#define FMC_CUE_RATIO_NUM    3      // high note a fifth above the low one;
#define FMC_CUE_RATIO_DEN    2      // 126/100 is a major third (2^(1/3))
#define FMC_CUE_HIGH_HZ      (FMC_CUE_LOW_HZ * FMC_CUE_RATIO_NUM / FMC_CUE_RATIO_DEN)

static void FmcCueStop(void)
{
	if (!s_app.fmc_cue)
		return;
	s_app.fmc_cue = 0;
	BK4819_SetScrambleFrequencyControlWord(0);  // silent before the TX audio opens again
	BK4819_ExitTxMute();
}

static void FmcCueStart(bool falling)
{
	if (!gFMC_TxCues || gEeprom.CW_SIDETONE_LEVEL == 0)  // level 0 mutes the sidetone too
		return;
	BK4819_EnterTxMute();
	BK4819_SetScrambleFrequencyControlWord(falling ? FMC_CUE_HIGH_HZ : FMC_CUE_LOW_HZ);
	s_app.fmc_cue_falling = falling;
	s_app.fmc_cue = 1;
	s_app.fmc_cue_ms = millis();
}

static void FmcCueTick(void)
{
	const uint32_t note1_ms = FMC_CUE_NOTE1_MS + (s_app.fmc_cue_falling ? 0 : FMC_CUE_TX_START_MS);

	if (s_app.fmc_cue == 1 && millis_since(s_app.fmc_cue_ms) >= note1_ms) {
		BK4819_SetScrambleFrequencyControlWord(
			s_app.fmc_cue_falling ? FMC_CUE_LOW_HZ : FMC_CUE_HIGH_HZ);
		s_app.fmc_cue = 2;
		s_app.fmc_cue_ms = millis();
	}
	else if (s_app.fmc_cue == 2 && millis_since(s_app.fmc_cue_ms) >= FMC_CUE_NOTE2_MS) {
		FmcCueStop();
	}
}

static void FmcReset(void)
{
	FmcCueStop();
	s_app.fmc_wake = false;
	s_app.fmc_tone = false;
	s_app.fmc_leadin = false;
	s_app.fmc_ending = false;
}

// Key FM TX up silently. False if TX was refused (TX DISABLE, BAT LOW, ...).
static bool FmcStartTx(void)
{
	FmcReset();
	gPttIsPressed = true;
	// Keyed from the start, so the TX screen FUNCTION_Transmit draws already leaves
	// out the mic bar (there's no mic, and it reads Tone1 as very loud)
	gCW_State = CW_TRANSMITTING;
	RADIO_PrepareTX();  // FUNCTION_Transmit: FM TX, sub-audio, power, red LED
	if (gCurrentFunction != FUNCTION_TRANSMIT) {
		// nothing will clear PTT later, and a held PTT stops the VFO state from
		// timing back to the frequency
		gPttIsPressed = false;
		gCW_State = CW_INACTIVE;
		// RADIO_PrepareTX's refusal beep, which keyed FMC held back (AUDIO_PlayBeep)
		AUDIO_PlayBeep(BEEP_500HZ_60MS_DOUBLE_BEEP_OPTIONAL);
		return false;
	}
	RADIO_FMC_BeginTx();
	gCW_SuspendCounter_1ms = millis();
	return true;
}

// Silence the sidetone before TX teardown. Tone1 is left enabled at 0 Hz: clearing
// REG_70 pops on the speaker (see BK4819_SetupSquelch, which CW avoids the same way).
// For an FM RX VFO the teardown clears it in BK4819_SetupSquelch, after
// RADIO_SetupRegisters has switched the speaker amp off, where the pop isn't heard.
static void FmcSilence(void)
{
	FmcReset();
	BK4819_SetAF(BK4819_AF_MUTE);
}

// End keyed FMC the way FM's PTT release does: the CTCSS/DCS tail, then RTTE
static void FmcEndTx(void)
{
	FmcSilence();
	gPttIsPressed = false;
	APP_HandleEndTransmission();             // gCW_State still set: no roger beep
	gCW_State = CW_INACTIVE;
#ifdef ENABLE_VOX
	gVOX_NoiseDetected = false;
#endif
	RADIO_SetVfoState(VFO_STATE_NORMAL);  // only variables
	RADIO_SelectVfos();                   // only variables
}

// While the wake press is held the keyer isn't polled; the raw contacts stand in for
// it, held keys as HOLD_ON so the stuck-key guard still times them. Once they've
// been up FMC_WAKE_RELEASE_MS the keyer starts again from a clean state.
static CW_Action_t FmcWakePoll(void)
{
	if (CW_KeyerAnyKeyDown()) {
		s_app.fmc_up_ms = millis();
		return CW_ACTION_CARRIER_HOLD_ON;
	}
	if (millis_since(s_app.fmc_up_ms) >= FMC_WAKE_RELEASE_MS) {
		s_app.fmc_wake = false;
		CW_KeyerResetRuntime();
		gCW_SuspendCounter_1ms = millis();  // the hang counts from the release
	}
	return CW_ACTION_NONE;
}

// The keyer's action, applied to FMC's transmitter
static void FmcKeying(CW_Action_t action)
{
	switch (action) {
		case CW_ACTION_CARRIER_ON:
		case CW_ACTION_CARRIER_HOLD_ON:
			gTxTimerCountdown_500ms = 0;
			gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			if (gCW_State == CW_INACTIVE) {
				if (!FmcStartTx())
					return;
				// this press only keys TX up: the keyer forgets it (no element, no
				// decode, no paddle memory) and sits out until it's released
				s_app.fmc_wake = true;
				s_app.fmc_up_ms = millis();
				CW_KeyerResetRuntime();
				FmcCueStart(false);
			}
			if (s_app.fmc_wake || s_app.fmc_tone)
				return;
			FmcCueStop();  // keying cuts either cue short
			s_app.fmc_ending = false;  // and during the falling one, keeps TX up
			RADIO_FMC_Tone(true);
			s_app.fmc_tone = true;
			break;

		case CW_ACTION_CARRIER_OFF:
		case CW_ACTION_NONE:
		default:
			if (s_app.fmc_tone) {
				RADIO_FMC_Tone(false);
				s_app.fmc_tone = false;
				gCW_SuspendCounter_1ms = millis();  // the hang counts from the last key-up
				gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			}
			break;
	}
}
#endif

// Keep the amp biased and hold REG_48 at minimum while both RX setup
// and monitor startup would otherwise change gain several times.

bool CW_ReturningToRx(void)
{
    return s_app.returningToRx;
}

// TIM2 runs at 1 kHz. Keep all BK4829 writes on the main loop, never
// in an interrupt. Compute gain from elapsed time so a late poll skips
// missed steps instead of stretching the rest of the ramp.
enum { CW_RAMP_MS = 5, CW_SETTLE_MS = 2, CW_RX_GAIN = 15 };
// At the hang's end: the DAC fade, which ends with the hang, and the settle after
// TX_DSP is cleared at DAC gain 0
enum { CW_FADE_MS = 120, CW_TXDSP_SETTLE_MS = 30 };

static void SetRampGain(uint8_t gain)
{
    if (gain != s_app.lastGain) {
        BK4819_SetAfDacGain(gain);
        s_app.lastGain = gain;
    }
}

static bool CanRamp(void)
{
    // Match RADIO_SelectVfos: only pure cross-band returns to the other
    // VFO. Keep the common path for forced stops and any VFO change.
    const bool returnsToMain = gEeprom.CROSS_BAND_RX_TX == CROSS_BAND_OFF ||
                               gEeprom.DUAL_WATCH != DUAL_WATCH_OFF;
    return returnsToMain &&
        gRxVfo == gTxVfo && gTxVfo == &gEeprom.VfoInfo[gEeprom.TX_VFO] &&
        gRxVfo->Modulation == MODULATION_CW;
}

static void EndTx(bool quietReturn)
{
    s_app.ramp = RAMP_IDLE;

#ifdef ENABLE_FEAT_NR7Y_FMC
	if (RADIO_IsFmc(gTxVfo->Modulation) && gCW_State != CW_INACTIVE)
		FmcSilence();
	else
		FmcReset();
#endif

    if (quietReturn) {
        s_app.returningToRx = true;
        // We restore monitor below. APP_EndTransmission would also queue
        // another VFO setup with the speaker already back on.
        RADIO_SendEndOfTransmission();
    } else {
        // Call the common end-of-transmission (sends tail, resets TX regs). Its
        // RADIO_SetupRegisters also puts RX's DAC gain back over the sidetone's.
        APP_EndTransmission();
    }

    // Clear CW state when ending transmission entirely. Only now, so keyed FMC
    // skips the roger beep above.
    gCW_State = CW_INACTIVE;

	// Go straight to FOREGROUND
	FUNCTION_Select(FUNCTION_FOREGROUND);

	gFlagEndTransmission = false;

#ifdef ENABLE_VOX
	gVOX_NoiseDetected = false;
#endif

	RADIO_SetVfoState(VFO_STATE_NORMAL);  // only variables
    RADIO_SelectVfos();                   // only variables
    if (gMonitor) {
        if (quietReturn) {
            BK4819_ToggleGpioOut(BK4819_GPIO6_PIN2_GREEN, true);
        }
        APP_StartListening(FUNCTION_MONITOR);
    }
    if (quietReturn) {
        s_app.returningToRx = false;
        s_app.rampStart = millis();
        s_app.ramp = RAMP_UP;
    }
}

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
// Practice's way back from the sidetone to its band noise: the same ramps, with the
// switch to receive audio at the bottom, up to the noise's own level

void CW_RampToNoise(uint8_t gain)
{
    s_app.noiseGain = gain;
    s_app.startGain = BK4819_ReadRegister(BK4819_REG_48) & 0xF;
    s_app.lastGain = s_app.startGain;
    s_app.rampStart = millis();
    s_app.ramp = RAMP_DOWN;
}

void CW_RampStop(void)
{
    s_app.ramp = RAMP_IDLE;
}

static void UpdateNoiseReturn(void)
{
    const uint32_t ms = millis_since(s_app.rampStart);

    if (s_app.ramp == RAMP_DOWN) {
        if (ms < CW_RAMP_MS) {
            SetRampGain((s_app.startGain * (CW_RAMP_MS - ms) + CW_RAMP_MS / 2) / CW_RAMP_MS);
            return;
        }
        SetRampGain(0);
        BK4819_SetAF(BK4819_AF_BASEBAND2);
        s_app.rampStart = millis();
        s_app.ramp = RAMP_UP;
    } else if (s_app.ramp == RAMP_UP) {
        if (ms >= CW_SETTLE_MS + CW_RAMP_MS) {
            SetRampGain(s_app.noiseGain);
            s_app.ramp = RAMP_IDLE;
        } else if (ms > CW_SETTLE_MS) {
            SetRampGain(s_app.noiseGain * (ms - CW_SETTLE_MS) / CW_RAMP_MS);
        }
    }
}
#endif

static void UpdateRxReturn(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
    if (gCW_CpoActive) {
        UpdateNoiseReturn();
        return;
    }
#endif
    if (gCW_State == CW_SUSPENDED) {
        // Key-up froze Tone1 at whatever level it was at, with TX_DSP and ALAM still
        // on. Any step in the DAC gain moves that level, a click, so on every return,
        // whichever path follows, the DAC fades out in the hang's last part. Then
        // TX_DSP is cleared at gain 0 and given time to settle. A key-down in the
        // fade or the settle resets s_app.ramp and resumes (RADIO_CW_BeginResume).
        const uint32_t hang = gEeprom.CW_HANG_10MS * 10u;
        const uint32_t fade = hang < CW_FADE_MS ? hang : CW_FADE_MS;
        const uint32_t ms   = millis_since(gCW_SuspendCounter_1ms);

        if (s_app.ramp != RAMP_SETTLE) {
            if (ms < hang - fade)
                return;
#ifdef ENABLE_CW_AUDIO_LAB
            if (s_app.ramp != RAMP_DOWN) {
                CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_FADE);
                if (gCW_LabVariant & CW_LAB_AMP_OFF) {
                    AUDIO_AudioPathOff();
                    CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_AMP_OFF);
                }
                if (gCW_LabVariant & CW_LAB_AF_MUTE)
                    BK4819_WriteRegister(BK4819_REG_47, 0x6042);
            }
            if ((gCW_LabVariant & CW_LAB_NO_FADE) && ms < hang) {
                if (s_app.ramp != RAMP_DOWN)
                    s_app.ramp = RAMP_DOWN;
                return;
            }
#endif
            if (s_app.ramp != RAMP_DOWN) {
                s_app.startGain = BK4819_ReadRegister(BK4819_REG_48) & 0xF;
                s_app.lastGain = s_app.startGain;
                s_app.ramp = RAMP_DOWN;
            }
            if (ms < hang) {
                // linear, from the time left, so a late poll skips steps
                SetRampGain((s_app.startGain * (hang - ms) + fade / 2) / fade);
                return;
            }
            SetRampGain(0);
            BK4819_StopTxTone();
            s_app.rampStart = millis();
            s_app.ramp = RAMP_SETTLE;
#ifdef ENABLE_CW_AUDIO_LAB
            CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_SETTLE);
#endif
            return;
        }
#ifdef ENABLE_CW_AUDIO_LAB
        if (millis_since(s_app.rampStart) < gCW_LabSettleMs)
#else
        if (millis_since(s_app.rampStart) < CW_TXDSP_SETTLE_MS)
#endif
            return;

        const bool quiet = CanRamp();
        gCW_SuspendCounter_1ms = 0;
        gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
        gPttIsPressed = false;
#ifdef ENABLE_CW_AUDIO_LAB
        CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_END_TX);
#endif
        EndTx(quiet);
#ifdef ENABLE_CW_AUDIO_LAB
        CW_Lab_Trace(CW_LAB_MARK, CW_LAB_MARK_END_TX_DONE);
#endif
    } else if (s_app.ramp == RAMP_UP) {
        if (gCW_State != CW_INACTIVE || !CanRamp() || !gMonitor || s_app.local_sidetone_held) {
            s_app.ramp = RAMP_IDLE;
            return;
        }
        const uint32_t ms = millis_since(s_app.rampStart);
        if (ms >= CW_SETTLE_MS + CW_RAMP_MS) {
            SetRampGain(CW_RX_GAIN);
            s_app.ramp = RAMP_IDLE;
        } else if (ms > CW_SETTLE_MS) {
            SetRampGain(CW_RX_GAIN * (ms - CW_SETTLE_MS) / CW_RAMP_MS);
        }
    }
}

// ---------------------------------------------------------------------------
// CW_EndTxNow  –  end CW transmission immediately and return to monitor
// ---------------------------------------------------------------------------
void CW_EndTxNow(void)
{
    // CW's TX_DSP stays on through the hang (RADIO_CW_Suspend): silence the DAC
    // before clearing it, without the hang's fade
#ifdef ENABLE_FEAT_NR7Y_FMC
    if (gCW_State != CW_INACTIVE && !RADIO_IsFmc(gTxVfo->Modulation))
#else
    if (gCW_State != CW_INACTIVE)
#endif
    {
        BK4819_SetAfDacGain(0);
        BK4819_StopTxTone();
    }
    EndTx(false);
}

void CW_SetBreakIn(bool on)
{
	gEeprom.CW_BREAKIN_ENABLE = on;
	gRequestSaveSettings = true;
	gUpdateStatus        = true;
#ifdef ENABLE_FEAT_NR7Y_FMC
	// in CW break-in only picks the TX path; in FMC it starts or stops the keyer
	if (RADIO_IsFmc(gTxVfo->Modulation))
		CW_KeyerReconfigure(on);
#endif
}

void CW_OverlayEnter(void)
{
    s_app.ramp = RAMP_IDLE;
	CW_StopPlayback();
	if (gCW_State != CW_INACTIVE) {
		gPttIsPressed = false;
		CW_EndTxNow();
	}
	if (s_app.local_sidetone_held)
		LocalSidetoneRelease();
	CW_KeyerReconfigure(false);
}

void CW_OverlayExit(void)
{
	RADIO_SelectVfos();
	RADIO_SetupRegisters(true);

	// RADIO_SetupRegisters mutes AF (or closes the audio path) and drops to
	// FUNCTION_FOREGROUND, so nothing would reopen it and we'd show MONI with
	// no audio. ACTION_Monitor reopens it and relights the green RX LED.
	if (gMonitor)
		ACTION_Monitor();
}

// ---------------------------------------------------------------------------
// CW_AppUpdate  –  called from main.c at approx 1ms cadence (sometimes a little longer)
// ---------------------------------------------------------------------------
void CW_AppUpdate(void)
{
	if (!(CW_KeyerWanted()
#ifdef ENABLE_CODE_PRACTICE
		|| gCW_CpoActive
#endif
	))
	{
		// Not in CW mode – paranoid check to end CW TX (and FMC's, when break-in
		// goes off mid-transmission)
		if (gCW_State != CW_INACTIVE)
		{
			CW_EndTxNow();
		}
		if (s_app.local_sidetone_held)
		{
			LocalSidetoneRelease();
		}
        s_app.ramp = RAMP_IDLE;
        return;  // not in CW mode, nothing else to do
	}

#ifdef ENABLE_FEAT_NR7Y_FMC
	const bool fmc = RADIO_IsFmc(gTxVfo->Modulation)
	#ifdef ENABLE_CODE_PRACTICE
		&& !gCW_CpoActive
	#endif
		;
	if (fmc) {
		// a voice transmission from the PTT (FMC's USB Port modes), or its RTTE
		// tail, has the transmitter: the keyer waits
		if (gCW_State == CW_INACTIVE && gCurrentFunction == FUNCTION_TRANSMIT)
			return;

		// playback has no wake press: it keys TX up silently and waits out a lead-in
		if (gCW_PlaybackActive && !gCW_Recording) {
			if (gCW_State == CW_INACTIVE) {
				if (!FmcStartTx()) {
					CW_StopPlayback();
					return;
				}
				s_app.fmc_leadin = true;
				s_app.fmc_leadin_ms = millis();
			}
			if (s_app.fmc_leadin) {
				if (millis_since(s_app.fmc_leadin_ms) < FMC_LEADIN_MS)
					return;
				s_app.fmc_leadin = false;
			}
		}
	}
#endif

	// ---- poll the keyer / playback engine for the next action ----
	CW_Action_t action;
	const bool fromPlayback = gCW_PlaybackActive;
	const bool cue          = CW_PlaybackIsCue();  // before polling: a paddle can stop it mid-element
#ifdef ENABLE_FEAT_NR7Y_FMC
	if (fmc && s_app.fmc_wake)
		action = FmcWakePoll();
	else
#endif
	if (fromPlayback)
		action = CW_PlaybackHandleState();
	else
		action = CW_HandleState();
#ifdef ENABLE_CW_AUDIO_LAB
	action = CW_Lab_Poll(action);
#endif

	// ---- transmit timeout: a stuck key or paddle drops TX and locks keying out ----
	CW_GuardEvent_t guard;
	action = CW_Guard_Filter(action, millis(), &guard);
	if (guard == CW_GUARD_TRIPPED) {
		CW_StopPlayback();
		CW_Popup_Show(CW_POPUP_TX_TIMEOUT);
	}
	else if (guard == CW_GUARD_RELEASED) {
		CW_Popup_Dismiss(CW_POPUP_TX_TIMEOUT);
	}
	else if (guard == CW_GUARD_LOCKED && CW_Popup_Kind() == CW_POPUP_NONE) {
		CW_Popup_Show(CW_POPUP_TX_TIMEOUT);  // keep saying so until the key is released
	}

	// keying closes a settings popup, dropping an unconfirmed choice, or RIT/XIT adjust
	// (break-in off never enters TX). An error-beep dit answers a key press in them, so
	// it leaves them up.
	if (action == CW_ACTION_CARRIER_ON && !cue) {
		CW_Popup_OnKeying();
		CW_RIT_OnKeying();
#ifdef ENABLE_CODE_PRACTICE
		// a practice popup closes for your keying, not the copy drill playing its call
		if (!fromPlayback)
			CPO_OnKeying();
#endif
	}

	// Playback started timing this element before the TX/sidetone setup below ran;
	// whatever that setup takes is added back so the element isn't clipped. Paddle
	// keying is left alone so the keyer stays in step with the operator's squeezes.
	const bool     playbackKeyed = fromPlayback && action == CW_ACTION_CARRIER_ON;
	const uint32_t setupStartMs  = millis();

	// Test: a proper roger lights the LED amber (red and green together) while it keys.
	// Worked out here because the local-only path below clears the action.
	const bool rogerLit = fromPlayback && CW_PlaybackIsProperRoger()
		&& (action == CW_ACTION_CARRIER_ON || action == CW_ACTION_CARRIER_HOLD_ON);

    // A new element owns the DAC immediately. If TX is refused, finish
    // restoring RX gain instead of leaving a partially faded monitor.
    const bool interruptedRx = s_app.ramp == RAMP_UP && action == CW_ACTION_CARRIER_ON;
    if (action == CW_ACTION_CARRIER_ON || action == CW_ACTION_CARRIER_HOLD_ON) {
        s_app.ramp = RAMP_IDLE;
    }

	// ---- local-only sidetone path (no RF) ----
	// Used when recording a macro, reading ADC, breakin disabled, code practice, or an error-beep dit
	if (gCW_Recording || !gEeprom.CW_BREAKIN_ENABLE || cue
#ifdef ENABLE_CODE_PRACTICE
		|| gCW_CpoActive
#endif
		) {
		switch (action)
		{
			case CW_ACTION_CARRIER_ON:
				if (gCW_State == CW_INACTIVE && !AUDIO_IsAudioPathOn()) {
					// squelch closed: off RX's AF before the amp comes on, or its
					// noise is heard until the tone starts
					BK4819_SetScrambleFrequencyControlWord(0);
					CW_ApplySidetoneGain();
					BK4819_SetAF(BK4819_AF_ALAM);
					AUDIO_AudioPathOn();
					SYSTEM_DelayMs(10);
				}
				BACKLIGHT_TurnOn();
				LocalToneOn(cue);
				#ifdef ENABLE_FLASHLIGHT
				if (gCW_FlashlightSending) {
					GPIO_SetOutputPin(GPIO_PIN_FLASHLIGHT);
				}
				#endif
				s_app.local_sidetone_held = true;
				s_app.local_keyed = true;
				gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			break;

			case CW_ACTION_NONE:
				// same as the RF path's suspend on NONE, e.g. a paddle stopping playback mid-element
				if (!s_app.local_keyed)
					break;
				// fall through
			case CW_ACTION_CARRIER_OFF:
				LocalToneOff();
				#ifdef ENABLE_FLASHLIGHT
				if (gCW_FlashlightSending) {
					GPIO_ResetOutputPin(GPIO_PIN_FLASHLIGHT);
				}
				#endif
				s_app.local_keyed = false;
				s_app.local_key_up_ms = millis();
				gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			break;

			default:
			break;
		}
		// don't let RF happen
		action = CW_ACTION_NONE;
	}

	// ---- RF transmit path ----
#ifdef ENABLE_FEAT_NR7Y_FMC
	if (fmc) {
		FmcCueTick();
		FmcKeying(action);
	}
	else
#endif
	switch (action)
	{
		case CW_ACTION_CARRIER_ON:
			gTxTimerCountdown_500ms = 0;
			gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			gPttIsPressed = true;

			if (gCW_State == CW_INACTIVE)
			{
				if (!AUDIO_IsAudioPathOn()) {
					AUDIO_AudioPathOn();
					SYSTEM_DelayMs(20);
				}
				RADIO_PrepareTX();
				// refused (TX DISABLE, BAT LOW, ...): nothing will clear PTT later, and
				// a held PTT stops the VFO state from timing back to the frequency
				if (gCW_State == CW_INACTIVE) {
					gPttIsPressed = false;
					if (interruptedRx)
						BK4819_SetAfDacGain(CW_RX_GAIN);
				}
			}
			else if (gCW_State == CW_SUSPENDED) {
				RADIO_CW_BeginResume();
                gCW_SuspendCounter_1ms = 0;
			}
			// if already CW_TRANSMITTING: no-op
		break;

		case CW_ACTION_CARRIER_OFF:
			// only suspend once, from active TX
			if (gCW_State == CW_TRANSMITTING) {
				RADIO_CW_Suspend();
				gCW_SuspendCounter_1ms = millis();
			}
			gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
		break;

		case CW_ACTION_CARRIER_HOLD_ON:
			gPttIsPressed = true;
			gTxTimerCountdown_500ms = 0;
			gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();

			// if hold arrives while suspended (shouldn't happen), resume once
			if (gCW_State == CW_SUSPENDED) {
				RADIO_CW_BeginResume();
			}
			gCW_SuspendCounter_1ms = millis();
		break;

		case CW_ACTION_NONE:
			if(gCW_State == CW_TRANSMITTING) {
				// if we've been transmitting but now have no carrier, suspend
				RADIO_CW_Suspend();
				gCW_SuspendCounter_1ms = millis();
			}
		default:
		break;
	}

	if (playbackKeyed)
		CW_PlaybackExtendElement(millis_since(setupStartMs));

	// After the RF path, which turns green off when TX starts and red off on suspend.
	// Only on a change, so a held element doesn't rewrite the register every poll.
	static bool s_rogerLit;
	if (rogerLit != s_rogerLit) {
		s_rogerLit = rogerLit;
		BK4819_ToggleGpioOut(BK4819_GPIO6_PIN2_GREEN, rogerLit);
		BK4819_ToggleGpioOut(BK4819_GPIO5_PIN1_RED, rogerLit);
	}

	// a timeout drops TX now instead of waiting out the hang time
	if (guard == CW_GUARD_TRIPPED && gCW_State != CW_INACTIVE) {
		gPttIsPressed = false;
		CW_EndTxNow();
	}

	// ---- local sidetone hang timeout → back to RX ----
	if (s_app.local_sidetone_held)
	{
		if (gCW_State != CW_INACTIVE
#ifdef ENABLE_CODE_PRACTICE
			|| gCW_CpoActive
#endif
			) {
			s_app.local_sidetone_held = false;  // TX or CPO owns the audio path now
		}
		// recording a message keeps it through the pauses: RX is back when it ends
		else if (!gCW_Recording && !s_app.local_keyed
			&& millis_since(s_app.local_key_up_ms) >= gEeprom.CW_HANG_10MS * 10u) {
			LocalSidetoneRelease();
		}
	}

#ifdef ENABLE_FEAT_NR7Y_FMC
	// ---- FMC hang → end TX. Never mid-playback: its gaps can outlast a short hang. ----
	if (fmc && gCW_State == CW_TRANSMITTING && !s_app.fmc_wake && !s_app.fmc_tone && !gCW_PlaybackActive
		&& millis_since(gCW_SuspendCounter_1ms) >= gEeprom.FMC_HANG_10MS * 10u) {
		// with a very short hang the wake press's cue may still be playing: it finishes first
		if (!s_app.fmc_cue && !s_app.fmc_ending) {
			s_app.fmc_ending = true;
			FmcCueStart(true);
		}
		if (!s_app.fmc_cue) {  // done, or cues are off
			gCW_TxDisplayHoldoff_10ms = TxDisplayHoldoff();
			FmcEndTx();
		}
	}
#endif

	// ---- CW suspend timeout → end TX, with the DAC gain ramps ----
    UpdateRxReturn();
}

// Perform CW-derived 10ms timeslice work previously located in app.c
void CW_TimeSlice10ms(void)
{
	// Handle CW macro recording updates
	if (gCW_Recording && gCW_RecordNewChar) {
		gCW_RecordNewChar = false;
		gUpdateDisplay = true;
	}

	// Update playback indicator
	CW_PlaybackIndicatorDeadline();

	// Decrement TX display holdoff timer (runs every 10ms tick regardless of TX state)
	if (gCW_TxDisplayHoldoff_10ms > 0 && gCW_TxDisplayHoldoff_10ms != CW_TX_DISPLAY_HOLDOFF_INFINITE) {
		if (--gCW_TxDisplayHoldoff_10ms == 0)
			gUpdateDisplay = true;  // Trigger screen refresh to switch away from CW display
	}

	// idle timeouts, here rather than on the 500 ms tick so a key press just before
	// that tick doesn't cut them short
	CW_Popup_Tick10ms();
	CW_RIT_Tick10ms();
}
