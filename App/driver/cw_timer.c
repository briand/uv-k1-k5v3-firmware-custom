// Independent compare deadlines for the two CW envelopes. No periodic idle IRQ.
#include "driver/cw_timer.h"
#include "py32f071_ll_bus.h"
#include "app/cwkeyer.h"
#include "radio.h"

enum { TICKS_PER_MS = 10 };
static volatile uint16_t start[2];

void CW_TimerInit(void)
{
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_TIM3);
    LL_APB1_GRP1_ForceReset(LL_APB1_GRP1_PERIPH_TIM3);
    LL_APB1_GRP1_ReleaseReset(LL_APB1_GRP1_PERIPH_TIM3);
    // Reset mode is output compare, frozen, no GPIO output or CCR preload.
    TIM3->PSC = SystemCoreClock / (1000u * TICKS_PER_MS) - 1u;
    TIM3->ARR = UINT16_MAX;
    TIM3->EGR = TIM_EGR_UG;
    TIM3->SR = 0;
    TIM3->CR1 = TIM_CR1_CEN;
    NVIC_ClearPendingIRQ(TIM3_IRQn);
    NVIC_SetPriority(TIM3_IRQn, 2);
    NVIC_EnableIRQ(TIM3_IRQn);
}

static uint32_t ChannelMask(CW_TimerChannel channel)
{
    return channel == CW_TIMER_PA ? TIM_DIER_CC1IE : TIM_DIER_CC2IE;
}

static void CompareAt(CW_TimerChannel channel, uint16_t deadline)
{
    if (channel == CW_TIMER_PA)
        TIM3->CCR1 = deadline;
    else
        TIM3->CCR2 = deadline;
}

void CW_TimerCancel(CW_TimerChannel channel)
{
    const uint32_t irq = CW_TimerLock();
    const uint32_t mask = ChannelMask(channel);
    TIM3->DIER &= ~mask;
    TIM3->SR = ~mask;
    CW_TimerUnlock(irq);
}

void CW_TimerStart(CW_TimerChannel channel)
{
    // Only the timer configuration is atomic. Never wait for the edge here.
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    const uint32_t mask = ChannelMask(channel);
    start[channel] = TIM3->CNT;
    CompareAt(channel, start[channel] + TICKS_PER_MS);
    TIM3->SR = ~mask;
    TIM3->DIER |= mask;
    __set_PRIMASK(primask);
}

static void ServiceEdge(CW_TimerChannel channel)
{
    const uint32_t mask = ChannelMask(channel);
    if (!(TIM3->DIER & TIM3->SR & mask))
        return;

    // Arm the next absolute deadline before touching the radio. A delayed
    // interrupt skips expired samples and retains the original end time.
    const uint16_t base = start[channel];
    unsigned ms;
    do {
        TIM3->SR = ~mask;
        ms = (uint16_t)(TIM3->CNT - base) / TICKS_PER_MS;
        if (ms >= CW_EDGE_MS) {
            TIM3->DIER &= ~mask;
            break;
        }
        CompareAt(channel, base + (ms + 1) * TICKS_PER_MS);
    } while ((uint16_t)(TIM3->CNT - base) >= (ms + 1) * TICKS_PER_MS);

    if (channel == CW_TIMER_PA)
        RADIO_CW_PaTick(ms);
    else
        CW_SidetoneTick(ms);
}

void TIM3_IRQHandler(void)
{
    ServiceEdge(CW_TIMER_PA);
    ServiceEdge(CW_TIMER_TONE);
    __DSB();
}
