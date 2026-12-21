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

// CW enunciation: menus and the display read out as Morse on the local
// sidetone (never RF), at the keyer speed, tone and sidetone volume. This radio
// has no voice chip, so everything is sent in CW.
//
// Automatic announcements (menu movement, mode changes, code practice, the CW
// speed popup) play only with the CWenun setting on. The CW READ ITEM action
// plays whatever the setting. A new message replaces one still playing, and
// each waits for the triggering key to be released before it starts.

#ifndef APP_CWENUNCIATE_H
#define APP_CWENUNCIATE_H

#include <stdbool.h>

#ifdef ENABLE_FEAT_NR7Y_CW_ENUNCIATE

// Automatic announcement of a fixed text (with CWenun on)
void CW_Enunciate(const char *pText);

// Automatic announcement of the menu position (with CWenun on): the category,
// the item name, or the item's value when editing it. Read when it starts, so
// it says what the redrawn menu shows.
void CW_EnunciateMenu(void);

// CW READ ITEM action: the menu position, or on the main screen the selected
// VFO's channel name, channel number or frequency, as the display shows it
void CW_EnunciateRead(void);

// Drive element timing; call every 1 ms from the main loop
void CW_EnunciateUpdate(void);

// Abort and give the audio path back to RX. Safe to call when idle.
void CW_EnunciateStop(void);

// A message is playing (not just waiting to start)
bool CW_EnunciateIsPlaying(void);

// The audio path is set up for a message (ALAM, sidetone gain): RX must not
// rebuild its demod until the message ends, which does it
bool CW_EnunciateOwnsAudio(void);

// A message is waiting or playing, or the audio path is still set up for one:
// hold off anything that would reconfigure the radio under it
bool CW_EnunciateIsBusy(void);

#endif

#endif // APP_CWENUNCIATE_H
