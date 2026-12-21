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

// CW enunciation engine, ported from the UV-K5 kf1ber firmware.
//
// While a message plays, the BK4819 AF output is in ALAM, which carries only
// generated tones, so RX audio is muted the way it is under local sidetone.
// Elements are gated by the tone frequency word, as cwapp's local sidetone
// path does. Nothing here goes near the RF path, so it can't key the radio.
//
// No power save handling: a key press leaves power save before it acts, and
// APP_Update doesn't start it while a message is busy (CW_EnunciateIsBusy).
//
// The audio setup is kept from one message to the next (s_owns_audio), so
// scrolling through the menu doesn't hand the audio back to RX, with its pop,
// between announcements. RX gets it back when a message ends with no other
// waiting.

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "app/app.h"
#include "app/cwapp.h"
#include "app/cwenunciate.h"
#include "app/cwkeyer.h"
#include "app/cwmacro.h"
#ifdef ENABLE_CODE_PRACTICE
#include "app/cpo.h"
#endif
#ifdef ENABLE_FMRADIO_EMBEDDED
#include "app/fm.h"
#include "driver/bk1080.h"
#endif
#include "audio.h"
#include "driver/bk4819.h"
#include "driver/bk4819-regs.h"
#include "driver/keyboard.h"
#include "driver/millis.h"
#include "driver/system.h"
#include "external/printf/printf.h"
#include "functions.h"
#include "misc.h"
#include "radio.h"
#include "settings.h"
#include "ui/menu.h"
#include "ui/ui.h"

// Longest message: a menu value or channel name with its gaps
#define TEXT_SIZE 40

typedef enum {
    SOURCE_TEXT,  // s_text already holds the message
    SOURCE_MENU,  // the menu position, read when the message starts
    SOURCE_MAIN,  // the main screen's selected VFO, read when the message starts
} Source_t;

static char     s_text[TEXT_SIZE];  // Morse-able chars, ' ' = word gap
static uint8_t  s_text_len;
static uint8_t  s_text_pos;
static Source_t s_source;

static bool     s_pending;          // a message waits to start
static bool     s_playing;
static bool     s_owns_audio;       // ALAM and the sidetone gain are set up for us
static uint16_t s_saved_reg71;      // REG_71 doubles as the scrambler setting

static bool     s_tone_on;
static uint32_t s_phase_start;      // millis when the current element or gap began
static uint16_t s_phase_ms;         // length of the current element or gap
static uint16_t s_dit_ms;
static uint8_t  s_pattern;          // current char's Morse pattern (LSB first, 1 = dah)
static uint8_t  s_len;              // number of elements in the current char
static uint8_t  s_elem;             // current element within the char

// Fold to upper case (the Morse table has none) and turn every run of chars
// Morse can't send (spaces, newlines, units symbols...) into one word gap, so
// display strings like "Mode\nA" can be passed straight in.
static void LoadText(const char *pText)
{
    bool gap = false;

    s_text_len = 0;

    for (; *pText && s_text_len < TEXT_SIZE; pText++)
    {
        uint8_t pattern, length;
        char    ch = *pText;

        if (ch >= 'a' && ch <= 'z')
            ch -= 'a' - 'A';

        if (!CW_GetMorseForChar(ch, &pattern, &length))
        {
            gap = s_text_len > 0;
            continue;
        }

        if (gap)
        {
            if (s_text_len + 1 >= TEXT_SIZE)
                break;
            s_text[s_text_len++] = ' ';
        }
        gap = false;
        s_text[s_text_len++] = ch;
    }
}

// Frequency in 10 Hz units: the MHz digits, a word gap, then the fraction with
// trailing zeros dropped, e.g. 146.520 -> "146 52", 446.00625 -> "446 00625".
// A whole MHz leaves a trailing space, which LoadText drops.
static void FormatFrequency(char *pText, uint32_t frequency)
{
    char *p = pText + sprintf(pText, "%u %05u", (unsigned)(frequency / 100000U),
                              (unsigned)(frequency % 100000U));

    while (*--p == '0')  // stops at the space at the latest
        ;
    p[1] = '\0';
}

// What the main screen shows for the selected VFO: the channel name if the
// display includes it, else the channel number or the frequency
static void MainText(char *pText)
{
    const uint8_t     vfo     = gEeprom.TX_VFO;
    const uint16_t    channel = gEeprom.ScreenChannel[vfo];
    const VFO_Info_t *pInfo   = &gEeprom.VfoInfo[vfo];

    if (IS_MR_CHANNEL(channel))
    {
        switch (gEeprom.CHANNEL_DISPLAY_MODE)
        {
            case MDF_NAME:
            case MDF_NAME_FREQ:
                SETTINGS_FetchChannelName(pText, channel);
                if (pText[0] != '\0')
                    return;
                // no name: the display shows the channel number instead
                // fall through
            case MDF_CHANNEL:
                sprintf(pText, "CH %u", channel + 1);
                return;

            default:
                break;
        }
    }

    FormatFrequency(pText, pInfo->pRX->Frequency);
}

// Turn the audio path over to the sidetone. Safe to repeat: a beep or a squelch
// change may have rewritten some of it since.
static void SetupAudio(void)
{
    if (!s_owns_audio)
    {
        s_saved_reg71 = BK4819_ReadRegister(BK4819_REG_71);

#ifdef ENABLE_FMRADIO_EMBEDDED
        if (gFmRadioMode)
            BK1080_Mute(true);
#endif

        s_owns_audio = true;
    }

    BK4819_SetScrambleFrequencyControlWord(0);
    // gain before ALAM, so the tone path never opens at RX's DAC gain
    CW_ApplySidetoneGain();
    BK4819_SetAF(BK4819_AF_ALAM);

    if (!AUDIO_IsAudioPathOn())
    {   // as AUDIO_PlayBeep: the AF and gain change settles before the amp comes up
        SYSTEM_DelayMs(20);
        AUDIO_AudioPathOn();
        SYSTEM_DelayMs(10);
    }

#ifdef ENABLE_VOX
    gVoxResumeCountdown = 2000;
#endif
}

// Give the audio path back to RX
static void ReleaseAudio(void)
{
    if (!s_owns_audio)
        return;

    s_owns_audio = false;

#ifdef ENABLE_FMRADIO_EMBEDDED
    if (gFmRadioMode)
        BK1080_Mute(false);
#endif

#ifdef ENABLE_CODE_PRACTICE
    if (gCW_CpoActive)
    {   // practice owns the audio path: leave it in its idle sidetone state (ALAM,
        // tone generator on, frequency word 0, speaker on), as CPO_Enter sets it
        BK4819_SetScrambleFrequencyControlWord(0);
    }
    else
#endif
    {
        // squelch closed (FM, FMC): the amp goes off before the AF and gain go back
        // to RX, as AUDIO_PlayBeep does, so the change isn't heard
        if (!gEnableSpeaker)
        {
            AUDIO_AudioPathOff();
            SYSTEM_DelayMs(5);
        }

        if (gRxVfo->Modulation == MODULATION_CW)
        {   // as cwapp's local sidetone release: clearing REG_70 in CW pops, so tone1
            // stays enabled with a zero frequency word
            BK4819_SetScrambleFrequencyControlWord(0);
        }
        else
        {
            BK4819_WriteRegister(BK4819_REG_70, 0);
            BK4819_WriteRegister(BK4819_REG_71, s_saved_reg71);
        }

        // also puts RX's DAC gain back over the sidetone's
        RADIO_SetModulation(gRxVfo->Modulation);
    }

#ifdef ENABLE_VOX
    gVoxResumeCountdown = 80;
#endif
}

static void ToneOff(void)
{
    BK4819_SetScrambleFrequencyControlWord(0);
    s_tone_on = false;
}

static void ToneOn(void)
{
    // re-assert the path: a squelch close or a beep may have turned some of it off
    SetupAudio();
    BK4819_SetScrambleFrequencyControlWord(gEeprom.CW_TONE_FREQUENCY * 10);
    s_tone_on = true;
}

// The keyer, macro playback or code practice keyed: they own the audio path now,
// and set it back up for RX themselves, so drop the message without touching it
static void Drop(void)
{
#ifdef ENABLE_FMRADIO_EMBEDDED
    if (s_owns_audio && gFmRadioMode)
        BK1080_Mute(false);
#endif
    s_owns_audio = false;
    s_pending    = false;
    s_playing    = false;
    s_tone_on    = false;
}

static bool KeyerBusy(void)
{
    return gCW_State != CW_INACTIVE || gCW_PlaybackActive || CW_LocalSidetoneKeyed();
}

static void Request(Source_t source)
{
    if (gEeprom.CW_KEY_WPM == 0 || gCurrentFunction == FUNCTION_TRANSMIT || KeyerBusy())
        return;

    // replaces one still playing; the audio setup stays for the new one
    if (s_tone_on)
        ToneOff();

    s_source  = source;
    s_playing = false;
    s_pending = true;
}

void CW_Enunciate(const char *pText)
{
    if (!gEeprom.CW_ENUNCIATE)
        return;

    LoadText(pText);
    Request(SOURCE_TEXT);
}

void CW_EnunciateMenu(void)
{
    if (gEeprom.CW_ENUNCIATE)
        Request(SOURCE_MENU);
}

void CW_EnunciateRead(void)
{
    if (gScreenToDisplay == DISPLAY_MENU)
        Request(SOURCE_MENU);
    else if (gScreenToDisplay == DISPLAY_MAIN)
        Request(SOURCE_MAIN);
    else
        gBeepToPlay = BEEP_500HZ_60MS_DOUBLE_BEEP_OPTIONAL;
}

void CW_EnunciateStop(void)
{
    s_pending = false;
    s_playing = false;
    s_tone_on = false;
    ReleaseAudio();
}

bool CW_EnunciateIsPlaying(void)
{
    return s_playing;
}

bool CW_EnunciateOwnsAudio(void)
{
    return s_owns_audio;
}

bool CW_EnunciateIsBusy(void)
{
    return s_pending || s_playing || s_owns_audio;
}

// Whether anything the key press set off is still to happen. Each of these
// reconfigures or redraws, and the message should start after it: a reconfigure
// would clobber the tone setup, and a menu message reads the redrawn menu.
static bool KeyWorkPending(void)
{
    return gKeyReading1 != KEY_INVALID      // released only after its ProcessKey() returned
        || gFlagReconfigureVfos
        || gRequestSaveChannel
        || gRequestSaveVFO
        || gRequestDisplayScreen != DISPLAY_INVALID
        || (s_source == SOURCE_MENU && gUpdateDisplay)
        || CW_LocalSidetoneHeld()           // the keyer's hang time still holds the path
        || APP_BootMonitorPending();        // CW/SSB at power on: the monitor opening
                                            // under a message pops (blind boot's RRR)
}

static bool BeginPlayback(void)
{
    char text[TEXT_SIZE];

    switch (s_source)
    {
        case SOURCE_MENU:
            if (gScreenToDisplay != DISPLAY_MENU)
                return false;
            UI_MENU_GetReadText(text, sizeof(text));
            LoadText(text);
            break;

        case SOURCE_MAIN:
            if (gScreenToDisplay != DISPLAY_MAIN)
                return false;
            MainText(text);
            LoadText(text);
            break;

        default:
            break;
    }

    if (s_text_len == 0)
        return false;

    SetupAudio();

    s_dit_ms      = 1200U / gEeprom.CW_KEY_WPM;  // PARIS: 50 dits per word
    s_text_pos    = 0;
    s_tone_on     = false;
    s_len         = 0;
    s_elem        = 0;
    // a short lead-in, so the first element isn't clipped as the amp comes up
    s_phase_ms    = s_dit_ms;
    s_phase_start = millis();
    return true;
}

void CW_EnunciateUpdate(void)
{
    if (!s_pending && !s_playing)
        return;

    if (gCurrentFunction == FUNCTION_TRANSMIT || gPttIsPressed)
    {
        CW_EnunciateStop();
        return;
    }

    if (KeyerBusy())
    {
        Drop();
        return;
    }

    if (s_pending)
    {
        if (KeyWorkPending())
            return;

        s_pending = false;

        if (!BeginPlayback())
        {
            CW_EnunciateStop();
            return;
        }

        s_playing = true;
    }

    if (millis_since(s_phase_start) < s_phase_ms)
        return;

    s_phase_start = millis();

    if (s_tone_on)
    {   // element done: 1 dit gap within a char, 3 after its last element
        ToneOff();
        s_phase_ms = (++s_elem < s_len) ? s_dit_ms : 3U * s_dit_ms;
        return;
    }

    if (s_elem >= s_len)
    {   // between chars: fetch the next one
        if (s_text_pos >= s_text_len)
        {
            CW_EnunciateStop();
            return;
        }

        const char ch = s_text[s_text_pos++];
        s_elem = 0;
        s_len  = 0;

        if (ch == ' ')
        {   // word gap: 7 dits including the char gap already spent
            s_phase_ms = 4U * s_dit_ms;
            return;
        }

        if (!CW_GetMorseForChar(ch, &s_pattern, &s_len) || s_len == 0)
        {
            s_len      = 0;
            s_phase_ms = 0;
            return;
        }
    }

    ToneOn();
    // elements past bit 7 are dits (CW_GetMorseForChar)
    const bool dah = s_elem < 8 && ((s_pattern >> s_elem) & 1U);
    s_phase_ms = dah ? 3U * s_dit_ms : s_dit_ms;
}
