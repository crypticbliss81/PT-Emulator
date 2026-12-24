// The PT Emulator marks the extended panel by the unique ID of the processor
// (see ExtendedPanel.h): "PTEM" "ULAT" "OR" version 1, then the height it offers.
#include "ExtendedPanel.h"

#include "kinetis.h"

namespace extendedPanel
{
uint16_t offeredHeight()
{
    if (SIM_UIDH != 0x5054454D || SIM_UIDMH != 0x554C4154 || SIM_UIDML != 0x4F520001)
    {
        return 0; // a real Tracker
    }
    uint32_t height = SIM_UIDL;
    return height > 2000 ? 2000 : (uint16_t)height;
}
} // namespace extendedPanel
