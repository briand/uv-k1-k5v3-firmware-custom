# Sidetone clicks on the BK4829: cause and fix

The code is `CW_SidetoneOn` / `CW_SidetoneOff` in [cwkeyer.c](cwkeyer.c).

## Problem

Between the last element's sidetone and the return of receive audio there was a short buzz:
about 12 ticks, 10 ms apart. With break-in off the same thing was a single pop, up to
three quarters of the sidetone's own peak.

## Cause

The sidetone is the chip's Tone1 generator. Writing 0 to `REG_71` stops it but doesn't
silence it: the output freezes wherever the wave was, up to full amplitude, as a DC level.
You can't hear a constant level, but you hear every change to it. Each later step of the AF DAC
gain (`REG_48`), or the switch back to receive audio, moves the speaker by a share of it.
Fading the DAC out over 120 ms turned one pop into a dozen ticks.

No register shows the held level. Muting (`REG_47`), turning Tone1 off (`REG_70`) or
switching the speaker amp off steps it too, and the amp adds a louder pop of its own.

## Fix

**Setting `REG_31` bit 5 resets the tone generator to 0.** The bit is undocumented; it turned up
by flipping register bits one at a time while a level was held. It works in RX and TX.

- Key-up: step the DAC gain to 0 over 2.5 ms with the tone still playing, write 0 to `REG_71`,
  then set and clear `REG_31` bit 5.
- Key-down: DAC gain 0, AF to ALAM, start the tone, step the DAC gain up over 2.5 ms.

Nothing is left to fade, so the hang time ends straight into receive.

## Things to know

- **FMCW:** Tone1 also modulates the transmitter. After a reset the next element starts at about
  half its deviation, so the tone is only reset once the keying is over. The key-up ramp runs
  with the tone still on, so elements on the air are about 2.5 ms longer.
- **`REG_30` bit 1 (TX_DSP)** also resets the tone on its rising edge, but only in TX, and it
  drops an FM carrier for a moment.
- **Few DAC steps make a coarse ramp.** Sidetone levels 7-9 use gain pairs with a higher
  DAC gain and a lower tone gain for the same loudness.
- **What remains:** a small click as the receiver powers up (under the hiss that follows), and,
  with the squelch closed, the speaker amp switching on and off, as in FM.

## Measurements

Speaker output into an audio interface, 600 Hz, median peak relative to the sidetone's peak.
The noise floor is about 0.003 at level 10 and 0.008 at level 8. Edges are measured above 1.5 kHz.

| | before | after |
|---|---|---|
| End of the hang, level 10 | 0.077 | 0.003 |
| End of the hang, level 8 | 0.209 | 0.008 |
| End of the hang, break-in off, level 10 | 0.16-0.78 | none above the hiss |
| Key-down / key-up edge, level 10 | 0.101 / 0.070 | 0.035 / 0.037 |
| Key-down / key-up edge, level 8 | 0.098 / 0.063 | 0.054 / 0.055 |
| Key-down / key-up edge, level 15 | 0.240 / 0.242 | 0.229 / 0.238 |

In CW, element timing at 45 WPM and the RF between elements are unchanged.
