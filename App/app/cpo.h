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

// Code practice (CPO) app interface

#ifndef APP_CPO_H
#define APP_CPO_H

#include <stdbool.h>
#include <stdint.h>
#include "driver/keyboard.h"

void CPO_Enter(void);
void CPO_Exit(void);
void CPO_Tick(void);
void CPO_ProcessKeys(KEY_Code_t Key, bool bKeyPressed, bool bKeyHeld);

// Every character the CW encoder decodes, and whether a word gap came before it:
// to the QSO drill when it runs, else the callsign drill
void CPO_OnChar(char ch, bool word_gap);

// Your keying closes a popup, as it does the CW popups, dropping a drill the picker
// hasn't switched to, and the settings menu
void CPO_OnKeying(void);

// A popup over the drill, in the CW popups' box. F's drill picker is the confirm kind:
// F or up/down step it, only MENU switches to it, and EXIT, any other key, keying or
// the menu's idle timeout drop it. * shows the backlight for 2 s. Up/down are always
// the speed otherwise, on line 6 with no popup.
#define CPO_POPUP_VALUE_SIZE 12   // 13 big-font characters fit the box
typedef struct {
	const char *title;
	char value[CPO_POPUP_VALUE_SIZE];
	char key;       // the key that changes it; the picker draws the step arrows instead
	bool confirm;   // the drill picker: a choice only MENU applies
} CPO_Popup_t;

bool CPO_GetPopup(CPO_Popup_t *popup);   // false while none is up

// MENU's settings menu, in the main menu's layout over the whole screen: up/down pick
// a row, MENU edits it, up/down change it there and then, and MENU keeps it while EXIT
// puts it back. EXIT, keying, any other key or the menu's idle timeout close it. Its
// last row lists the keys practice keeps.
#define CPO_MENU_VALUE_SIZE 10    // 9 big-font characters fit the value pane
typedef struct {
	const char *name, *prev, *next;   // this row's name and its neighbours', wrapping
	uint8_t index, count;             // this row, from 0, of so many
	bool editing;
	bool keys;                        // the key list row, with no value
	char value[CPO_MENU_VALUE_SIZE];
	const char *again;                // the key list: what 5 does in the drill in use
} CPO_Menu_t;

bool CPO_GetMenu(CPO_Menu_t *menu);   // false while it's closed

#ifdef ENABLE_FEAT_NR7Y_CPO_SYNTH
// Practice tones play on the DAC: under band noise, where the receiver plays on AF,
// and in the QSO drill, whose station plays there
bool CPO_SynthOn(void);

// A station at full strength, following the sidetone level
uint16_t CPO_StationGain(void);

// The local sidetone has gone on or off. It plays on the BK4819's tone generator, which
// takes AF from the band noise. Your sending breaks in like a transceiver: the stations
// and the noise drop out while you key and come back after the CW hang time. A cue, the
// error dit, is local: it only takes the noise's place while it sounds.
void CPO_Sidetone(bool down, bool cue);
#endif

extern bool gCW_CpoActive;
extern bool gCW_CpoBacklightOn;
#endif
