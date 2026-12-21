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

// Code practice's workspace. The synthesizer and the QSO drill need over 1.5 KB, only
// while practice is open, so it shares the flash driver's sector cache, the buffer the
// overlay apps run in. The linker script lays what is marked CPO_WORKSPACE over the
// cache, so the code uses it as the plain statics it is. cpo.c takes the cache on
// practice's first tick, zeroing this, and gives it back on exit, and for a moment to
// save settings: see PY25Q16_LendCache.
//
// Nothing marked may be touched while practice doesn't have the cache, nor start as
// anything but zero.

#ifndef APP_CPOWORK_H
#define APP_CPOWORK_H

#define CPO_WORKSPACE __attribute__((section(".bss.cpo_workspace")))

#endif
