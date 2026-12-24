#include "MK66F18.h"
#include "core_cm4.h"

static volatile uint32_t s_audioIrqDisableCount = 0;

void enableAudioInterrupt()
{
    if (s_audioIrqDisableCount > 0)
    {
        --s_audioIrqDisableCount;
    }
    if (s_audioIrqDisableCount == 0)
    {
        NVIC_EnableIRQ(IRQn_Type::DMA1_DMA17_IRQn);
    }
}

void disableAudioInterrupt()
{
    NVIC_DisableIRQ(IRQn_Type::DMA1_DMA17_IRQn);
    __DSB();
    __ISB();
    ++s_audioIrqDisableCount;
}
