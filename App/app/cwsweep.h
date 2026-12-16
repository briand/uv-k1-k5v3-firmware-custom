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

// Sidetone calibration sweep (ENABLE_CW_SIDETONE_SWEEP, a test build only).
// In code practice, key 9 plays every Tone1 tuning gain x AF DAC gain pair of the
// grid in cwsweep.c, for recording and fitting the CWvol table in cwkeyer.c.
// Local audio only: practice never transmits.

#ifndef APP_CWSWEEP_H
#define APP_CWSWEEP_H

#include <stdbool.h>

#ifdef ENABLE_CW_SIDETONE_SWEEP
void CW_Sweep_Toggle(void);  // start, or stop a running sweep
bool CW_Sweep_Active(void);
void CW_Sweep_Tick10ms(void);
#else
static inline bool CW_Sweep_Active(void) { return false; }
#endif

#endif
