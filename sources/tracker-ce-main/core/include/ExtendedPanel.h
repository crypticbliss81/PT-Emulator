#pragma once
// The extended panel of the PT Emulator (CE with "_EP").
//
// The PT Emulator, a PC program that runs this firmware, can give the
// emulated Tracker a taller display. It tells so by a unique processor ID
// that no real chip has; a real Tracker always has the display of 800 x 480.
// The pattern editor then shows more rows in the extra height, and the other
// screens are drawn in the middle of it, as they are.
//
// The extra rows are limited by the display list of the FT812 (2048 words):
// with all tracks on screen filled, 15 rows take about 1500 words and each
// added row about 90.

#include <stdint.h>

namespace extendedPanel
{
// Rows of the pattern editor on a real Tracker, and the height each added
// row brings (the rows are 28 or 26 high, as the pattern info is shown or not)
constexpr uint8_t kRows = 15;
constexpr uint8_t kRowHeight = 28;
// An even number, so that the cursor row stays in the middle. 4 leaves room
// in the display list for a selection and popups over a full pattern; 6 would
// not (measured in the PT Emulator, about 2040 of the 2043 words).
constexpr uint8_t kMaxExtraRows = 4;
constexpr uint8_t kMaxRows = kRows + kMaxExtraRows;

// The height the emulator offers, 0 on a real Tracker (platform code)
uint16_t offeredHeight();

// Rows added to the pattern editor, and the height added to the display
uint8_t extraRows();
inline uint16_t extraHeight() { return extraRows() * kRowHeight; }
inline uint8_t rows() { return kRows + extraRows(); }
inline uint8_t middleRow() { return rows() / 2; }
inline uint16_t displayHeight() { return 480 + extraHeight(); }
} // namespace extendedPanel
