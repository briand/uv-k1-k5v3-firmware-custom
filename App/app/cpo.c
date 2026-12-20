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

// Code practice (CPO) app skeleton

#include <string.h>

#include "app/cpo.h"
#include "fw_assets.h"
#include "app/cpocall.h"
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
#include "app/cpoqso.h"
#endif
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
#include "app/cwsynth.h"
#ifdef ENABLE_FEAT_F4HWN_RXTX_LOG
#include "app/rxtx_log.h"
#endif
#endif
#include "external/printf/printf.h"
#include "audio.h"
#include "driver/backlight.h"
#include "driver/bk4819.h"
#include "driver/py25q16.h"
#include "driver/system.h"
#include "functions.h"
#include "misc.h"
#include "radio.h"
#include "settings.h"
#include "ui/ui.h"
#ifdef ENABLE_FLASHLIGHT
#include "driver/gpio.h"
#include "py32f071_ll_gpio.h"
#endif
#ifdef ENABLE_CW_MODULATOR
#include "app/cwkeyer.h"
#include "app/cwmacro.h"
#include "app/cwpopup.h"
#endif
#ifdef ENABLE_CW_SIDETONE_SWEEP
#include "app/cwsweep.h"
#endif

#ifdef ENABLE_CODE_PRACTICE

bool gCW_CpoActive = false;
bool gCW_CpoBacklightOn = false;
// The CW settings as they were on entry: CPO_Exit saves only if practice changed one
static uint8_t s_entry_settings[CW_SETTINGS_SIZE];
#ifdef ENABLE_FLASHLIGHT
static bool s_flashlight_sending = false;
#endif

#ifdef ENABLE_CW_MODULATOR
static ModulationMode_t s_saved_modulation = MODULATION_CW;
#endif
// A popup over the drill: see CPO_GetPopup
typedef enum {
	POPUP_NONE = 0,
	POPUP_DRILL,        // F: a drill to switch to, applied only on MENU
	POPUP_LIGHT,        // *
} CPO_PopupKind_t;

// The quiet before a save, which holds up the main loop, keying and all, while the
// flash erases and programs: around half a second
#define SAVE_QUIET_10MS 100

// Practice's state, in one struct so the code reaches it all off one address
static struct {
	bool needs_redraw;
	CPO_PopupKind_t popup;
	CPO_CallMode_t drill;   // the drill the picker shows
	uint16_t popup_10ms;    // idle time left, on the 10 ms tick like the CW popups'

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	bool synth;             // practice tones on the DAC
	bool noise;             // band noise: the receiver on AF under the tones
	bool noise_muted;       // ...turned down for your sending
	bool tx_down;           // the sidetone is keyed, as the synthesizer has been told
	bool tx_transmit;       // ...for your sending, not a local cue
#endif

	bool menu;              // the settings menu is up
	bool menu_edit;         // ...editing its row, which applies as it changes
	uint8_t row;            // its row, kept from one opening to the next
	uint8_t edit_from;      // the row's value when the edit began, for EXIT
	uint16_t menu_10ms;     // idle time left
	bool changed;           // a row has been set since the last save
	uint8_t quiet_10ms;     // how long a save could have gone ahead
} s;

static bool QsoDrill(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	return gCW_CpoCallMode == CPO_CALL_MODE_QSO;
#else
	return false;
#endif
}

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
// Sidetone level to DAC gain, out of 4096: as loud as the BK4819's sidetone at the
// same level up to where the DAC tops out at its full scale, just under level 9 on a
// UV-K1, and full scale above that. Full scale is fine for the sidetone alone: break-in
// silences the stations while it sounds.
static const uint16_t SIDETONE_DAC_GAIN[CW_SIDETONE_LEVEL_MAX + 1] = {
	0, 16, 32, 65, 130, 258, 516, 1029, 2053,
	4096, 4096, 4096, 4096, 4096, 4096, 4096,
};




static uint16_t SidetoneDacGain(void)
{
	return SIDETONE_DAC_GAIN[gEeprom.CW_SIDETONE_LEVEL];
}

// The drill's station follows the sidetone pitch and level, which the CW menu sets
static void SetStationVoice(void)
{
	CWSYNTH_SetVoice(CWSYNTH_STATION, gEeprom.CW_TONE_FREQUENCY * 10, CPO_StationGain());
}

// Tones go on the DAC under band noise, and always in the QSO drill, whose station
// can only be heard there; the sidetone joins it so the two balance
static void UpdateSynth(void)
{
	const bool want = s.noise || QsoDrill();

	if (want && !s.synth) {
		CWSYNTH_Start();
		CWSYNTH_SetHang(gEeprom.CW_HANG_10MS * 10u);
		SetStationVoice();
	} else if (!want && s.synth) {
		CWSYNTH_Stop();
		s.tx_down = false;
	}
	s.synth = want;
}

static void NoiseStart(void)
{
	// The receiver back on the air and on AF, on the VFO's frequency and through the
	// CW filter, both as CPO_Enter's chip setup left them. The squelch stays open:
	// practice doesn't service the BK4819's interrupts.
	BK4819_ToggleGpioOut(BK4819_GPIO0_PIN28_RX_ENABLE, true);
	RADIO_SetModulation(MODULATION_CW);
	BK4819_SetAfDacGain(gEeprom.CW_PRACTICE_NOISE_LEVEL);
	s.noise = true;
	s.noise_muted = false;
	UpdateSynth();
}

static void NoiseStop(void)
{
	s.noise = false;
	s.noise_muted = false;
	UpdateSynth();
	// Practice's quiet state, as CPO_Enter leaves it
	BK4819_ToggleGpioOut(BK4819_GPIO0_PIN28_RX_ENABLE, false);
	BK4819_SetAF(BK4819_AF_ALAM);
	BK4819_SetScrambleFrequencyControlWord(0);
}

// Heard at once while the noise plays, unless your sending has it turned down: the
// tick brings it back at the new level
static void SetNoiseLevel(uint8_t level)
{
	gEeprom.CW_PRACTICE_NOISE_LEVEL = level;
	if (s.noise && !s.noise_muted) {
		BK4819_SetAfDacGain(level);
	}
}

bool CPO_SynthOn(void)
{
	return s.synth;
}

uint16_t CPO_StationGain(void)
{
	// stations keep headroom: several can sound at once
	const uint16_t gain = SidetoneDacGain();
	return (gain < CWSYNTH_GAIN_MAX) ? gain : CWSYNTH_GAIN_MAX;
}

void CPO_Sidetone(bool down, bool cue)
{
	if (down) {
		CWSYNTH_SetVoice(CWSYNTH_SIDETONE, cue ? CW_ERROR_TONE_HZ : gEeprom.CW_TONE_FREQUENCY * 10,
			SidetoneDacGain());
		s.tx_transmit = !cue;
		// Your sending drops the band noise at once, under the sidetone's start, by its
		// AF DAC gain to the bottom, some 30 dB down. The BK4819 stays on receive audio:
		// leaving its tone generator clicks, and its mute pulls the DAC's sidetone down
		// with it. The tick puts the noise back once the hang time has run out.
		if (!cue && s.noise && !s.noise_muted) {
			s.noise_muted = true;
			BK4819_SetAfDacGain(0);
		}
	}
	s.tx_down = down;
	// The error dit is local, not sent: it breaks nothing in
	CWSYNTH_Key(CWSYNTH_SIDETONE, down, s.tx_transmit);
}

#endif

void CPO_OnChar(char ch, bool word_gap)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	if (QsoDrill()) {
		CPO_Qso_OnChar(ch, word_gap);
		return;
	}
#endif
	(void)word_gap;
	CPO_Call_OnChar(ch);
}

// ---- MENU's settings menu ----

// Its rows, in the order it lists them: those for every drill, then the callsign
// drills', then the QSO drill's, then the keys practice keeps
typedef enum {
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	ROW_NOISE,
	ROW_LEVEL,
#endif
#ifdef ENABLE_FLASHLIGHT
	ROW_FLASH,
#endif
	ROW_CALL_LEN,
	ROW_SPACING,
	ROW_AUTO,
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	ROW_PILE,
	ROW_DIFFICULTY,
#endif
	ROW_KEYS,
	ROW_COUNT,
} CPO_MenuRow_t;

// Each row's name, as short as the main menu's, and range. On/off and the difficulties
// wrap around; numbers stop at their ends with the error dit.
typedef struct {
	char name[7];
	uint8_t lo, hi;
	bool wrap;
} CPO_MenuRowDef_t;

static const CPO_MenuRowDef_t ROWS[ROW_COUNT] = {
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	[ROW_NOISE]      = {"Noise",  0, 1, true},
	[ROW_LEVEL]      = {"NLevel", 0, CW_PRACTICE_NOISE_LEVEL_MAX, false},
#endif
#ifdef ENABLE_FLASHLIGHT
	[ROW_FLASH]      = {"Flash",  0, 1, true},
#endif
	[ROW_CALL_LEN]   = {"CallLn", CW_CALL_LEN_MIN, CW_CALL_LEN_MAX, false},
	[ROW_SPACING]    = {"Spacng", CW_FARNSWORTH_WPM_MIN, 0, false},   // up to the keyer speed, which is off
	[ROW_AUTO]       = {"AutoSp", 0, 1, true},
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	[ROW_PILE]       = {"Pileup", 1, CW_QSO_PILE_MAX, false},
	[ROW_DIFFICULTY] = {"Diffic", 0, CW_QSO_DIFFICULTIES - 1, true},
#endif
	[ROW_KEYS]       = {"Keys",   0, 0, false},
};


static uint8_t RowGet(uint8_t row)
{
	switch (row) {
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	case ROW_NOISE:
		return gEeprom.CW_PRACTICE_NOISE;
	case ROW_LEVEL:
		return gEeprom.CW_PRACTICE_NOISE_LEVEL;
#endif
#ifdef ENABLE_FLASHLIGHT
	case ROW_FLASH:
		return gCW_FlashlightSending;
#endif
	case ROW_CALL_LEN:
		return gEeprom.CW_CALL_LEN;
	case ROW_SPACING: {
		const uint8_t eff_wpm = CPO_Call_EffectiveWPM();
		return eff_wpm ? eff_wpm : gEeprom.CW_KEY_WPM;
	}
	case ROW_AUTO:
		return gEeprom.CW_FARNSWORTH_AUTO;
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	case ROW_PILE:
		return gEeprom.CW_QSO_PILE;
	case ROW_DIFFICULTY:
		return gEeprom.CW_QSO_DIFFICULTY;
#endif
	default:
		return 0;
	}
}

static void RowSet(uint8_t row, uint8_t value)
{
	s.changed = true;
	switch (row) {
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	case ROW_NOISE:
		gEeprom.CW_PRACTICE_NOISE = value;
		if (value) {
			NoiseStart();
		} else {
			NoiseStop();
		}
		break;
	case ROW_LEVEL:
		SetNoiseLevel(value);
		break;
#endif
#ifdef ENABLE_FLASHLIGHT
	case ROW_FLASH:
		gCW_FlashlightSending = value;
		s_flashlight_sending = value;
		break;
#endif
	case ROW_CALL_LEN:
		gEeprom.CW_CALL_LEN = value;
		break;
	case ROW_SPACING:
		CPO_Call_SetSpacing(value);
		break;
	case ROW_AUTO:
		CPO_Call_SetAutoSpacing(value);
		break;
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	case ROW_PILE:
		gEeprom.CW_QSO_PILE = value;
		break;
	case ROW_DIFFICULTY:
		gEeprom.CW_QSO_DIFFICULTY = value;
		break;
#endif
	default:
		break;
	}
}

// The row's value a step on; false at the end of a range that doesn't wrap
static bool StepRow(int8_t direction)
{
	const CPO_MenuRowDef_t *def = &ROWS[s.row];
	const uint8_t hi = (s.row == ROW_SPACING) ? gEeprom.CW_KEY_WPM : def->hi;
	uint8_t value = RowGet(s.row);

	if (direction > 0 ? value >= hi : value <= def->lo) {
		if (!def->wrap) {
			return false;
		}
		value = (direction > 0) ? def->lo : hi;
	} else {
		value += direction;
	}
	RowSet(s.row, value);
	return true;
}

static void CloseMenu(void)
{
	s.menu = false;
	s.menu_edit = false;
	gUpdateDisplay = true;
}

// The menu's keys while it's up; false for a key that closes it and goes on to do its
// usual job
static bool MenuKeys(KEY_Code_t Key, bool bKeyPressed, bool bKeyHeld)
{
	if (Key == KEY_UP || Key == KEY_DOWN) {
		// On the press and every repeat while held, as the main menu's. Up goes up the
		// list as there, and steps a value the way SetNav names the keys.
		if (!bKeyPressed) {
			return true;
		}
		if (!s.menu_edit) {
			s.row = (s.row + ((Key == KEY_UP) ? ROW_COUNT - 1 : 1)) % ROW_COUNT;
		} else if (!StepRow(CW_Popup_KeyDirection(Key))) {
			CW_ErrorBeep();
		}
	} else if (!bKeyPressed || bKeyHeld) {
		return true;
	} else if (Key == KEY_MENU) {
		// Edit the row, or keep the edit
		if (s.menu_edit) {
			s.menu_edit = false;
		} else if (s.row != ROW_KEYS) {
			s.menu_edit = true;
			s.edit_from = RowGet(s.row);
		}
	} else if (Key == KEY_EXIT) {
		// Put the edit back, or close
		if (!s.menu_edit) {
			CloseMenu();
			return true;
		}
		if (RowGet(s.row) != s.edit_from) {
			RowSet(s.row, s.edit_from);
		}
		s.menu_edit = false;
	} else {
		CloseMenu();
		return false;
	}
	s.menu_10ms = menu_timeout_500ms * 50u;
	gUpdateDisplay = true;
	return true;
}

bool CPO_GetMenu(CPO_Menu_t *menu)
{
	// What 5 does in each drill, for the key list
	static const char *const AGAIN[CPO_CALL_MODE_COUNT] = {
		"clear", "restart", "replay",
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
		"abandon",
#endif
	};
	char *value = menu->value;
	const uint8_t v = RowGet(s.row);

	if (!s.menu) {
		return false;
	}
	menu->name = ROWS[s.row].name;
	menu->prev = ROWS[(s.row + ROW_COUNT - 1) % ROW_COUNT].name;
	menu->next = ROWS[(s.row + 1) % ROW_COUNT].name;
	menu->index = s.row;
	menu->count = ROW_COUNT;
	menu->editing = s.menu_edit;
	menu->keys = s.row == ROW_KEYS;
	menu->again = AGAIN[gCW_CpoCallMode];
	value[0] = '\0';

	switch (s.row) {
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	case ROW_LEVEL:
		sprintf_(value, "%u", v + 1);   // shown 1-16
		break;
#endif
	case ROW_CALL_LEN:
		sprintf_(value, "UP TO %u", v);
		break;
	case ROW_SPACING:
		if (v < gEeprom.CW_KEY_WPM) {
			sprintf_(value, "%u WPM", v);
		} else {
			strcpy(value, "OFF");
		}
		break;
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	case ROW_PILE:
		sprintf_(value, "%u", v);
		break;
	case ROW_DIFFICULTY:
		strcpy(value, CPO_Qso_DifficultyName());
		for (char *c = value; *c; c++) {
			if (*c >= 'a') {
				*c -= 'a' - 'A';
			}
		}
		break;
#endif
	case ROW_KEYS:
		break;
	default:
		strcpy(value, v ? "ON" : "OFF");
		break;
	}
	return true;
}

static void ShowPopup(CPO_PopupKind_t kind)
{
	s.popup = kind;
	// The picker waits for MENU as long as the menu does, as the keyer mode popup does
	s.popup_10ms = (kind == POPUP_DRILL) ? menu_timeout_500ms * 50u : CW_POPUP_SHOW_10MS;
	gUpdateDisplay = true;
}

static void SetDrill(CPO_CallMode_t mode)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	const bool was_qso = QsoDrill();
#endif
	CPO_Call_SetMode(mode);
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	if (was_qso) {
		CPO_Qso_Exit();
	}
	if (QsoDrill()) {
		CPO_Qso_Enter();
	}
	UpdateSynth();
#endif
}

// confirm is MENU, which switches to the picker's drill unless it's the one in use;
// anything else drops it. Every other popup's change is already made.
static void ClosePopup(bool confirm)
{
	if (confirm && s.popup == POPUP_DRILL && s.drill != gCW_CpoCallMode) {
		SetDrill(s.drill);
	}
	s.popup = POPUP_NONE;
	gUpdateDisplay = true;
}

// The picker's drill a step through F's list, wrapping
static void StepDrill(int8_t direction)
{
	s.drill = (CPO_CallMode_t)((s.drill + CPO_CALL_MODE_COUNT + direction) % CPO_CALL_MODE_COUNT);
	ShowPopup(POPUP_DRILL);
}

void CPO_OnKeying(void)
{
	if (s.popup != POPUP_NONE) {
		ClosePopup(false);
	}
	if (s.menu) {
		CloseMenu();
	}
}

bool CPO_GetPopup(CPO_Popup_t *popup)
{
	static const char DRILLS[CPO_CALL_MODE_COUNT][CPO_POPUP_VALUE_SIZE] FW_ASSET = {
		"OFF", "SEND CALLS", "COPY CALLS",
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
		"QSO",
#endif
	};

	if (s.popup == POPUP_NONE) {
		return false;
	}
	popup->confirm = s.popup == POPUP_DRILL;
	if (popup->confirm) {
		popup->title = "DRILL";
		FW_ASSETS_STRCPY(popup->value, DRILLS, s.drill);
	} else {
		popup->title = "BACKLIGHT";
		popup->key = '*';
		strcpy(popup->value, gCW_CpoBacklightOn ? "ON" : "OFF");
	}
	return true;
}

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
// The workspace, zeroed, with the synthesizer stopped: see cpowork.h. The log goes
// first, as it does for an overlay app: it writes out what it has open, through the cache.
static void TakeWork(void)
{
#ifdef ENABLE_FEAT_F4HWN_RXTX_LOG
	RXTX_LOG_Suspend();
#endif
	PY25Q16_LendCache(true);   // zeroed
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	CPO_Qso_WorkTaken();
#endif
}

static void GiveWork(void)
{
	PY25Q16_LendCache(false);
#ifdef ENABLE_FEAT_F4HWN_RXTX_LOG
	RXTX_LOG_Resume();
#endif
}
#endif

// Saves a change from the menu without leaving practice. The save needs the sector
// cache back, so the tones ramp down for it and start afresh.
static void Save(void)
{
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CWSYNTH_Stop();
	while (CWSYNTH_IsRunning()) {
		SYSTEM_DelayMs(1);
		CWSYNTH_Tick10ms();
	}
	s.synth = false;
	s.tx_down = false;
	GiveWork();
#endif
	SETTINGS_SaveSettings();
	memcpy(s_entry_settings, gEeprom.CW_SETTINGS, sizeof(s_entry_settings));
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	TakeWork();
	UpdateSynth();
#endif
}

// Once the menu has closed on a change and all is quiet. A QSO is let finish first;
// CPO_Exit saves whatever is still waiting.
static void SaveWhenQuiet(void)
{
	if (!s.changed || s.menu || !CW_KeyerIsIdle() || CPO_Call_Playing()
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
		|| (QsoDrill() && !CPO_Qso_IsQuiet())
#endif
	) {
		s.quiet_10ms = 0;
	} else if (++s.quiet_10ms >= SAVE_QUIET_10MS) {
		s.changed = false;
		if (memcmp(s_entry_settings, gEeprom.CW_SETTINGS, sizeof(s_entry_settings))) {
			Save();
		}
	}
}

void CPO_Enter(void)
{
	if (gCW_CpoActive) {
		return;
	}

#ifdef ENABLE_CW_MODULATOR
	// A reconfigure would only hand the paddle and PTT inputs to the keyer while
	// the VFO reads as CW, so borrow CW modulation for the session and put the real
	// one back in CPO_Exit. This is what lets practice work from FM/AM/USB. The
	// borrowed value cannot reach EEPROM: only gRequestSaveChannel persists
	// Modulation, and ProcessKey routes every key to CPO_ProcessKeys while active.
	s_saved_modulation = gTxVfo->Modulation;
	gTxVfo->Modulation = MODULATION_CW;
#endif

	// Set this before touching the radio: CheckRadioInterrupts bails out on it, so
	// squelch and RX events stop being serviced from here on.
	gCW_CpoActive = true;
	CW_KeyerReconfigure(true);

	s.needs_redraw = true;
	gRequestDisplayScreen = DISPLAY_CPO;
	gUpdateDisplay = true;
	gUpdateStatus = true;   // drop the BK indicator and RX timer from the status bar
	memcpy(s_entry_settings, gEeprom.CW_SETTINGS, sizeof(s_entry_settings));
#ifdef ENABLE_FLASHLIGHT
	gCW_FlashlightSending = s_flashlight_sending;
#endif

	// Park the radio for the session rather than asking for a VFO reconfigure --
	// a reconfigure ends in RADIO_SetupRegisters/ACTION_Monitor, which would put
	// the demodulator back on the audio path after we set ALAM below, leaving
	// over-the-air audio until the first element muted it again.
	//
	// FUNCTION_MONITOR is the quiet state to park in: its HandleFunction entry is
	// a no-op, and the 10ms scheduler only runs power save from FUNCTION_FOREGROUND
	// and dual watch outside FUNCTION_MONITOR. Power save in particular would call
	// BK4819_Sleep and switch the screen away mid-practice. FUNCTION_Select does
	// not touch the audio path for this state, so it is safe to call here.
	if (gCurrentFunction != FUNCTION_MONITOR) {
		FUNCTION_Select(FUNCTION_MONITOR);
	}
	gMonitor = false;   // parked, not actually monitoring

	// Go straight to the state practice settles into after the first element: the
	// alarm tone generator owns the audio path instead of the demodulator, so
	// nothing off the air is audible, and a zero control word keeps it silent until
	// the keyer speaks.
#ifdef ENABLE_CW_MODULATOR
	// From FM or AM the chip is still set up for that mode, and the alarm tone
	// generator's output carries the RX audio chain's hiss with it there (filters,
	// compander and the rest), even with the receiver off. Set the chip up exactly
	// as for CW, as CW and USB already are when practice starts; with dual watch or
	// cross band the RX VFO is another one, so it borrows CW for this call too.
	// Called directly, not through a VFO reconfigure: that would end in
	// ACTION_Monitor. The parking below then mutes everything it turned on.
	{
		const ModulationMode_t rx_modulation = gRxVfo->Modulation;
		gRxVfo->Modulation = MODULATION_CW;
		RADIO_SetupRegisters(false);
		gRxVfo->Modulation = rx_modulation;
	}
#endif
	BK4819_ToggleGpioOut(BK4819_GPIO6_PIN2_GREEN, false);
	BK4819_WriteRegister(BK4819_REG_3F, 0x0000);        // Disable interrupts
	// And take the receiver off the air altogether: practice is RF-muted, with no
	// squelch to break. Band noise turns it back on while it plays, and CPO_Exit's
	// VFO reconfigure (RADIO_SetupRegisters) does on the way out.
	BK4819_ToggleGpioOut(BK4819_GPIO0_PIN28_RX_ENABLE, false);
	BK4819_SetAF(BK4819_AF_ALAM);
	BK4819_SetScrambleFrequencyControlWord(0);
	AUDIO_AudioPathOn();
	gEnableSpeaker = true;
    CW_ClearTxDisplay();

	s.menu = false;
	s.menu_edit = false;
	s.row = 0;
	s.popup = POPUP_NONE;
	s.changed = false;
}

void CPO_Exit(void)
{
	// Paired with the guard in CPO_Enter: without this an unmatched exit would
	// write a stale s_saved_modulation over the live VFO.
	if (!gCW_CpoActive) {
		return;
	}

#ifdef ENABLE_FLASHLIGHT
	gCW_FlashlightSending = false;
	GPIO_ResetOutputPin(GPIO_PIN_FLASHLIGHT);
#endif
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	if (QsoDrill()) {
		CPO_Qso_Exit();
	}
#endif
	CPO_Call_SetMode(CPO_CALL_MODE_OFF);
#ifdef ENABLE_CW_SIDETONE_SWEEP
	if (CW_Sweep_Active())
		CW_Sweep_Toggle();  // stop it, and restore the CWvol sidetone
#endif
	s.popup = POPUP_NONE;
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	s.noise = false;
	s.synth = false;
	CWSYNTH_StopNow();
	GiveWork();
#endif
	gCW_CpoActive = false;
	gRequestDisplayScreen = DISPLAY_MAIN;
	gUpdateDisplay = true;
	gUpdateStatus = true;
#ifdef ENABLE_CW_MODULATOR
	// Hand back the modulation CPO_Enter borrowed; the reconfigure below applies it
	// and drops the keyer's claim on PTT if we are no longer in CW.
	gTxVfo->Modulation = s_saved_modulation;
#endif
	// Leave the monitor state CPO_Enter parked in. The reconfigure below ends with
	// `if (gMonitor) ACTION_Monitor()`, and ACTION_Monitor toggles: called while
	// gCurrentFunction is still FUNCTION_MONITOR it would turn monitor off and
	// close the squelch instead of re-establishing normal RX for the restored mode.
	FUNCTION_Select(FUNCTION_FOREGROUND);

	// Reconfigure radio/UI back to normal path, but do not force a keyer deinit here.
	// This avoids a brief window where generic PTT can race before CW keyer resumes ownership.
	gFlagReconfigureVfos = true;
	CW_KeyerResetRuntime();
	if (memcmp(s_entry_settings, gEeprom.CW_SETTINGS, sizeof(s_entry_settings))) {
		gRequestSaveSettings = true;
	}
}

void CPO_Tick(void)
{
	if (!gCW_CpoActive) {
		return;
	}

	if (gCW_CpoBacklightOn) {
		gBacklightCountdown_500ms = 2;
	}

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	// On the first tick, not in CPO_Enter: the key that opened practice may still have
	// a save of its own to make after that returns
	if (!PY25Q16_CacheLent()) {
		TakeWork();
		if (gEeprom.CW_PRACTICE_NOISE) {
			NoiseStart();
		}
	}
#endif

	CPO_Call_Tick10ms();
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
	if (QsoDrill()) {
		CPO_Qso_Tick10ms();
	}
#endif
#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
	CWSYNTH_Tick10ms();
	// The QSO drill sets its own station's pitch and level
	if (s.synth && !QsoDrill()) {
		SetStationVoice();
	}
	// Break-in follows the CW hang time, which the menu can change. Once it has run
	// out after your last element, the band noise comes back at its level.
	if (s.synth) {
		CWSYNTH_SetHang(gEeprom.CW_HANG_10MS * 10u);
		if (s.noise_muted && !s.tx_down && !CWSYNTH_Transmitting()) {
			s.noise_muted = false;
			BK4819_SetAfDacGain(gEeprom.CW_PRACTICE_NOISE_LEVEL);
		}
	}
#endif
	if (s.popup != POPUP_NONE && --s.popup_10ms == 0) {
		ClosePopup(false);
	}
	if (s.menu && --s.menu_10ms == 0) {
		CloseMenu();   // keeping an edit, which has already applied
	}
	SaveWhenQuiet();
#ifdef ENABLE_CW_SIDETONE_SWEEP
	CW_Sweep_Tick10ms();
#endif

	if (s.needs_redraw | gCW_TX_DisplayUpdated) {
		s.needs_redraw = false;
		gRequestDisplayScreen = DISPLAY_CPO;
		gUpdateDisplay = true;
	}
}

// Speed a step up or down, the way the CW speed popup goes (it follows SetNav), with
// the error dit at either end
static void StepWpm(int8_t direction)
{
	const int wpm = gEeprom.CW_KEY_WPM + direction;

	if (wpm < CW_KEY_WPM_MIN || wpm > CW_KEY_WPM_MAX) {
		CW_ErrorBeep();
		return;
	}
	gEeprom.CW_KEY_WPM = wpm;
	CW_UpdateWPM();
	gUpdateDisplay = true;
}

void CPO_ProcessKeys(KEY_Code_t Key, bool bKeyPressed, bool bKeyHeld)
{
	if (s.menu && MenuKeys(Key, bKeyPressed, bKeyHeld)) {
		return;
	}

	// Up/down step on the press and on every repeat while held, as the CW popups' do:
	// the drill in the picker, else the speed, which line 6 shows clear of any popup
	if ((Key == KEY_UP || Key == KEY_DOWN) && bKeyPressed) {
		const int8_t direction = CW_Popup_KeyDirection(Key);
		if (s.popup == POPUP_DRILL) {
			StepDrill(direction);
		} else {
			ClosePopup(false);
			StepWpm(direction);
		}
		return;
	}

	if (!bKeyPressed || bKeyHeld) {
		return;
	}

	if (s.popup != POPUP_NONE) {
		// MENU switches to the picker's drill and EXIT drops it; either only closes it
		if (Key == KEY_MENU || Key == KEY_EXIT) {
			ClosePopup(Key == KEY_MENU);
			return;
		}
		if (Key == KEY_F && s.popup == POPUP_DRILL) {
			StepDrill(1);
			return;
		}
		// Any other key closes it, dropping a pending drill, and then does its usual job
		ClosePopup(false);
	}

	// The settings menu has the rest; practice keeps F, 5, * and the speed keys
	switch (Key) {

	case KEY_EXIT:
		CPO_Exit();
		break;

	case KEY_MENU:
		s.menu = true;
		s.menu_edit = false;
		s.menu_10ms = menu_timeout_500ms * 50u;
		gUpdateDisplay = true;
		break;

	case KEY_STAR:
		gCW_CpoBacklightOn = !gCW_CpoBacklightOn;
		if (gCW_CpoBacklightOn) {
			BACKLIGHT_TurnOn();
			gBacklightCountdown_500ms = 2;
		} else {
			BACKLIGHT_TurnOff();
		}
		ShowPopup(POPUP_LIGHT);
		break;

	case KEY_5:
#ifdef ENABLE_FEAT_NR7Y_CPO_QSO
		if (QsoDrill()) {
			CPO_Qso_Restart();
			break;
		}
#endif
		CW_ClearTxDisplay();
		CPO_Call_Restart();
		gUpdateDisplay = true;
		break;

	case KEY_F:
		// The picker opens on the drill in use
		s.drill = gCW_CpoCallMode;
		ShowPopup(POPUP_DRILL);
		break;

#ifdef ENABLE_CW_SIDETONE_SWEEP
	case KEY_9:  // sidetone calibration sweep, test builds only
		CW_Sweep_Toggle();
		break;
#endif

	default:
		break;
	}
}

#endif
