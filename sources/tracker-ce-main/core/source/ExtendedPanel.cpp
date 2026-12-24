// The extended panel of the PT Emulator; see ExtendedPanel.h.
#include "ExtendedPanel.h"

namespace extendedPanel
{
uint8_t extraRows()
{
    static int16_t rows = -1; // the processor ID does not change, so it is read once
    if (rows < 0)
    {
        uint16_t offered = offeredHeight();
        int extra = offered > 480 ? (offered - 480) / kRowHeight : 0;
        extra -= extra & 1; // keep it even
        rows = (int16_t)(extra > kMaxExtraRows ? kMaxExtraRows : extra);
    }
    return (uint8_t)rows;
}
} // namespace extendedPanel
