#ifndef DRIVER_CW_TIMER_H
#define DRIVER_CW_TIMER_H

#include <stdint.h>
#include "py32f0xx.h"

// Raised cosine sampled once per millisecond, scaled to 256.
// Interpolate register values, not measured RF power or acoustic amplitude.
enum { CW_EDGE_MS = 5 };
static inline uint8_t CW_EdgeValue(uint8_t from, uint8_t to, uint32_t ms)
{
    static const uint8_t weights[CW_EDGE_MS] = { 0, 24, 88, 168, 232 };
    if (ms >= CW_EDGE_MS)
        return to;
    const unsigned w = weights[ms];
    return ((256 - w) * from + w * to + 128) >> 8;
}

typedef enum { CW_TIMER_PA, CW_TIMER_TONE } CW_TimerChannel;

void CW_TimerInit(void);
void CW_TimerCancel(CW_TimerChannel channel);
void CW_TimerStart(CW_TimerChannel channel);

// Keep the bit-banged radio bus indivisible without masking USB or SysTick.
// Preserve the previous state for nested callers and early initialization.
static inline uint32_t CW_TimerLock(void)
{
    const uint32_t enabled = NVIC_GetEnableIRQ(TIM3_IRQn);
    NVIC_DisableIRQ(TIM3_IRQn);
    __DSB();
    __ISB();
    return enabled;
}

static inline void CW_TimerUnlock(uint32_t enabled)
{
    __DMB();
    if (enabled)
        NVIC_EnableIRQ(TIM3_IRQn);
}

#endif
