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

// CW quick-settings popup on the main screen. Keyer mode and key input work like the
// menu: the action shows the current value, pressing it again or up/down steps it, and
// only MENU applies it. Speed changes live with up/down. Any key other than MENU, EXIT
// and up/down closes it and then does its usual job.

#ifndef APP_CWPOPUP_H
#define APP_CWPOPUP_H

#include <stdbool.h>
#include <stdint.h>

#include "driver/keyboard.h"

// How long a popup whose change is already made stays up after the last key press, 2 s.
// One that waits for MENU stays as long as the menu does.
#define CW_POPUP_SHOW_10MS 200

typedef enum {
	CW_POPUP_NONE = 0,
	CW_POPUP_KEYER_MODE,   // up/down or the action step a pending mode; only MENU applies it, the menu's idle timeout drops it
	CW_POPUP_SPEED,        // up/down change WPM live; the new speed stays however the popup closes
	CW_POPUP_KEY_INPUT,    // same as keyer mode, for the key input
	CW_POPUP_KEY_STUCK,    // the pending input failed the stuck-key check
	CW_POPUP_USB_HOST,     // the pending input is a USB port mode, but a host has the port
	CW_POPUP_TX_TIMEOUT,   // a stuck key tripped the transmit timeout
} CW_PopupKind_t;

void           CW_Popup_Show(CW_PopupKind_t kind);
void           CW_Popup_Dismiss(CW_PopupKind_t kind);  // close it if that kind is showing
CW_PopupKind_t CW_Popup_Kind(void);
uint8_t        CW_Popup_Pending(void);  // keyer mode or key input index the popup is showing

// Key actions
void CW_Popup_Speed(void);          // open speed adjust, or close it when already open
void CW_Popup_StepKeyerMode(void);  // first press shows the current mode, later presses step it
void CW_Popup_StepKeyInput(void);   // first press shows the current input, later presses step it

bool CW_Popup_ProcessKey(KEY_Code_t Key, bool bKeyPressed, bool bKeyHeld);  // true when the key was used
int8_t CW_Popup_KeyDirection(KEY_Code_t Key);  // up/down as +1/-1, flipped like the menu and dial when SetNav is off
void CW_Popup_OnAction(uint8_t action);  // a side key action is about to run
void CW_Popup_OnKeying(void);      // the keyer or playback just keyed an element
void CW_Popup_Tick10ms(void);

#endif
