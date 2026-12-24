// What both front ends share: key matrix positions and image files.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

constexpr int kPadCount = 48;

// Buttons are numbered like interfaceButton0..32 in the firmware: 0-7 below
// the screen, 8-32 the 5 x 5 block. The results are TCA8418 key numbers.
inline uint8_t buttonKeyNumber(int button)
{
    if (button < 8)
        return (uint8_t)(78 - button);
    int i = button - 8;
    return (uint8_t)((i / 5) * 10 + i % 5 + 1);
}

// Pads 0-47, four rows of twelve. The last two columns sit on extra rows of
// the matrix.
inline uint8_t padKeyNumber(int pad)
{
    int row = pad / 12, column = pad % 12;
    if (column < 10)
        return (uint8_t)(row * 10 + column + 1);
    return (uint8_t)(row * 10 + (column == 11 ? 49 : 50));
}

inline bool writeBmp(const std::string& path, const std::vector<uint32_t>& pixels, int w, int h)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f)
        return false;
    uint32_t size = (uint32_t)w * h * 4;
    uint32_t header[13] = { size + 54, 0, 54, 40, (uint32_t)w, (uint32_t)-h, 32u << 16 | 1, 0, size, 2835, 2835, 0, 0 };
    fwrite("BM", 1, 2, f);
    fwrite(header, 4, 13, f);
    fwrite(pixels.data(), 4, pixels.size(), f);
    return fclose(f) == 0;
}
