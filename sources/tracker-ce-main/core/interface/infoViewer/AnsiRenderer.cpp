#include "AnsiRenderer.h"

#include <cstring>

namespace AnsiRenderer
{
namespace
{
// Standard 16-color IBM VGA palette in RGB565 (ANSI SGR index order:
// 0=Black, 1=Red, 2=Green, 3=Brown, 4=Blue, 5=Magenta, 6=Cyan, 7=LightGray,
// 8=DarkGray, 9=BrightRed, 10=BrightGreen, 11=Yellow, 12=BrightBlue,
// 13=BrightMagenta, 14=BrightCyan, 15=White).
static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static constexpr uint8_t kVgaRgb[16][3] = {
    { 0x00, 0x00, 0x00 }, // 0  Black
    { 0xAA, 0x00, 0x00 }, // 1  Red
    { 0x00, 0xAA, 0x00 }, // 2  Green
    { 0xAA, 0x55, 0x00 }, // 3  Brown / Dark Yellow
    { 0x00, 0x00, 0xAA }, // 4  Blue
    { 0xAA, 0x00, 0xAA }, // 5  Magenta
    { 0x00, 0xAA, 0xAA }, // 6  Cyan
    { 0xAA, 0xAA, 0xAA }, // 7  Light Gray
    { 0x55, 0x55, 0x55 }, // 8  Dark Gray
    { 0xFF, 0x55, 0x55 }, // 9  Bright Red
    { 0x55, 0xFF, 0x55 }, // 10 Bright Green
    { 0xFF, 0xFF, 0x55 }, // 11 Bright Yellow
    { 0x55, 0x55, 0xFF }, // 12 Bright Blue
    { 0xFF, 0x55, 0xFF }, // 13 Bright Magenta
    { 0x55, 0xFF, 0xFF }, // 14 Bright Cyan
    { 0xFF, 0xFF, 0xFF }, // 15 White
};

static constexpr uint16_t kVgaPalette[16] = {
    rgb565(0x00, 0x00, 0x00), rgb565(0xAA, 0x00, 0x00), rgb565(0x00, 0xAA, 0x00),
    rgb565(0xAA, 0x55, 0x00), rgb565(0x00, 0x00, 0xAA), rgb565(0xAA, 0x00, 0xAA),
    rgb565(0x00, 0xAA, 0xAA), rgb565(0xAA, 0xAA, 0xAA), rgb565(0x55, 0x55, 0x55),
    rgb565(0xFF, 0x55, 0x55), rgb565(0x55, 0xFF, 0x55), rgb565(0xFF, 0xFF, 0x55),
    rgb565(0x55, 0x55, 0xFF), rgb565(0xFF, 0x55, 0xFF), rgb565(0x55, 0xFF, 0xFF),
    rgb565(0xFF, 0xFF, 0xFF),
};

static uint8_t nearestVgaColor(int r, int g, int b)
{
    uint8_t best = 0;
    int bestDist = 0x7FFFFFFF;
    for (uint8_t i = 0; i < 16; ++i)
    {
        int dr = r - static_cast<int>(kVgaRgb[i][0]);
        int dg = g - static_cast<int>(kVgaRgb[i][1]);
        int db = b - static_cast<int>(kVgaRgb[i][2]);
        int d = dr * dr + dg * dg + db * db;
        if (d < bestDist)
        {
            bestDist = d;
            best = i;
        }
    }
    return best;
}

static bool containsCaseInsensitive(const char* haystack, const char* needle)
{
    if (haystack == nullptr || needle == nullptr || needle[0] == '\0')
    {
        return false;
    }
    for (const char* h = haystack; *h != '\0'; ++h)
    {
        const char* p = h;
        const char* q = needle;
        while (*p != '\0' && *q != '\0')
        {
            char a = *p;
            char b = *q;
            if (a >= 'A' && a <= 'Z')
            {
                a = static_cast<char>(a + ('a' - 'A'));
            }
            if (b >= 'A' && b <= 'Z')
            {
                b = static_cast<char>(b + ('a' - 'A'));
            }
            if (a != b)
            {
                break;
            }
            ++p;
            ++q;
        }
        if (*q == '\0')
        {
            return true;
        }
    }
    return false;
}

static inline int clampInt(int v, int lo, int hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}
} // namespace

size_t parseSauce(const uint8_t* data, size_t len, SauceInfo& outSauce)
{
    outSauce = SauceInfo{};
    if (data == nullptr || len == 0)
    {
        return 0;
    }

    size_t bodyLen = len;
    if (len >= 128 && memcmp(data + len - 128, "SAUCE00", 7) == 0)
    {
        const uint8_t* s = data + len - 128;
        outSauce.present = true;
        outSauce.width = static_cast<uint16_t>(s[96] | (static_cast<uint16_t>(s[97]) << 8));
        outSauce.height = static_cast<uint16_t>(s[98] | (static_cast<uint16_t>(s[99]) << 8));
        outSauce.iceColors = (s[105] & 0x01u) != 0;

        memcpy(outSauce.fontName, s + 106, 22);
        outSauce.fontName[22] = '\0';
        for (int i = 21; i >= 0; --i)
        {
            if (outSauce.fontName[i] == '\0' || outSauce.fontName[i] == ' ')
            {
                outSauce.fontName[i] = '\0';
            }
            else
            {
                break;
            }
        }

        bodyLen = len - 128;
        const uint8_t comments = s[104];
        if (comments > 0)
        {
            const size_t commentBlock = 5u + static_cast<size_t>(comments) * 64u;
            if (bodyLen >= commentBlock &&
                memcmp(data + bodyLen - commentBlock, "COMNT", 5) == 0)
            {
                bodyLen -= commentBlock;
            }
        }
        if (bodyLen > 0 && data[bodyLen - 1] == 0x1Au)
        {
            --bodyLen;
        }
    }

    return bodyLen;
}

bool looksLikeAnsiOrArt(const uint8_t* data, size_t len)
{
    if (data == nullptr || len == 0)
    {
        return false;
    }
    for (size_t i = 0; i < len; ++i)
    {
        const uint8_t b = data[i];
        if (b == 0x1Au)
        {
            break;
        }
        if (b >= 0x80u)
        {
            return true;
        }
        if (b == 0x1Bu && i + 1 < len && data[i + 1] == '[')
        {
            return true;
        }
    }
    return false;
}

static int measureMaxVisibleLineWidth(const uint8_t* data, size_t bodyLen)
{
    int maxW = 0;
    int curW = 0;
    size_t i = 0;
    while (i < bodyLen)
    {
        const uint8_t ch = data[i++];
        if (ch == 0x1Au)
        {
            break;
        }
        if (ch == '\r')
        {
            if (curW > maxW)
            {
                maxW = curW;
            }
            curW = 0;
            continue;
        }
        if (ch == '\n')
        {
            if (curW > maxW)
            {
                maxW = curW;
            }
            curW = 0;
            continue;
        }
        if (ch == '\t')
        {
            curW = (curW + 8) & ~7;
            continue;
        }
        if (ch == 0x1Bu && i < bodyLen && data[i] == '[')
        {
            ++i;
            while (i < bodyLen)
            {
                uint8_t c = data[i++];
                if (c >= 0x40u && c <= 0x7Eu)
                {
                    break;
                }
            }
            continue;
        }
        if (ch == 0x00u || ch == 0x07u || ch == 0x08u)
        {
            continue;
        }
        ++curW;
    }
    if (curW > maxW)
    {
        maxW = curW;
    }
    return maxW;
}

ParseResult parse(const uint8_t* data, size_t len, Cell* grid, size_t gridCapacity)
{
    ParseResult result{};
    if (data == nullptr || grid == nullptr || gridCapacity == 0)
    {
        return result;
    }

    const size_t bodyLen = parseSauce(data, len, result.sauce);

    int cols = kDefaultCols;
    if (result.sauce.present && result.sauce.width > 0)
    {
        cols = clampInt(static_cast<int>(result.sauce.width), 1, kMaxCols);
    }
    else
    {
        int measured = measureMaxVisibleLineWidth(data, bodyLen);
        if (measured > kDefaultCols)
        {
            cols = clampInt(measured, kDefaultCols, kMaxCols);
        }
    }
    int maxRows = static_cast<int>(gridCapacity / static_cast<size_t>(cols));
    if (maxRows > kMaxRows)
    {
        maxRows = kMaxRows;
    }
    if (maxRows < 1)
    {
        return result;
    }

    result.cols = cols;

    int clearedRows = 0;
    auto ensureRowsCleared = [&](int upToRow) {
        int target = clampInt(upToRow + 1, 0, maxRows);
        while (clearedRows < target)
        {
            Cell* row = grid + clearedRows * cols;
            for (int c = 0; c < cols; ++c)
            {
                row[c].ch = ' ';
                row[c].attr = 0x07u;
            }
            ++clearedRows;
        }
    };
    ensureRowsCleared(0);

    int cx = 0;
    int cy = 0;
    int savedX = 0;
    int savedY = 0;
    int maxRowUsed = 0;

    uint8_t baseFg = 7;
    uint8_t baseBg = 0;
    bool bold = false;
    bool blink = false;
    bool reverse = false;
    int8_t fgOverride = -1;
    int8_t bgOverride = -1;

    auto currentAttr = [&]() -> uint8_t {
        uint8_t fg = (fgOverride >= 0) ? static_cast<uint8_t>(fgOverride)
                                       : static_cast<uint8_t>(baseFg | (bold ? 8u : 0u));
        uint8_t bg = (bgOverride >= 0)
                       ? static_cast<uint8_t>(bgOverride)
                       : static_cast<uint8_t>(baseBg | ((blink && result.sauce.iceColors) ? 8u : 0u));
        if (reverse)
        {
            uint8_t tmp = fg;
            fg = bg;
            bg = tmp;
        }
        return static_cast<uint8_t>((fg & 0x0Fu) | ((bg & 0x0Fu) << 4));
    };

    size_t i = 0;
    while (i < bodyLen)
    {
        const uint8_t ch = data[i++];
        if (ch == 0x1Au)
        {
            break; // CP/M / DOS / SAUCE EOF marker
        }
        if (ch == '\r')
        {
            cx = 0;
            continue;
        }
        if (ch == '\n')
        {
            cx = 0;
            if (cy + 1 < maxRows)
            {
                ++cy;
            }
            continue;
        }
        if (ch == '\t')
        {
            int nextTab = (cx + 8) & ~7;
            if (nextTab >= cols)
            {
                cx = 0;
                if (cy + 1 < maxRows)
                {
                    ++cy;
                }
            }
            else
            {
                cx = nextTab;
            }
            continue;
        }
        if (ch == 0x1Bu && i < bodyLen && data[i] == '[')
        {
            ++i; // skip '['
            int params[8]{};
            int paramCount = 0;
            int curVal = 0;
            bool hasDigits = false;

            // Skip optional private mode prefix ('?' or '=')
            if (i < bodyLen && (data[i] == '?' || data[i] == '='))
            {
                ++i;
            }

            uint8_t cmd = 0;
            while (i < bodyLen)
            {
                uint8_t c = data[i++];
                if (c >= '0' && c <= '9')
                {
                    curVal = curVal * 10 + (c - '0');
                    hasDigits = true;
                }
                else if (c == ';')
                {
                    if (paramCount < 8)
                    {
                        params[paramCount++] = hasDigits ? curVal : 0;
                    }
                    curVal = 0;
                    hasDigits = false;
                }
                else if (c >= 0x40u && c <= 0x7Eu)
                {
                    if (hasDigits || paramCount > 0)
                    {
                        if (paramCount < 8)
                        {
                            params[paramCount++] = hasDigits ? curVal : 0;
                        }
                    }
                    cmd = c;
                    break;
                }
            }

            const int p0 = (paramCount >= 1) ? params[0] : 0;
            const int p1 = (paramCount >= 2) ? params[1] : 0;

            switch (cmd)
            {
                case 'm':
                    if (paramCount == 0)
                    {
                        baseFg = 7;
                        baseBg = 0;
                        bold = false;
                        blink = false;
                        reverse = false;
                        fgOverride = -1;
                        bgOverride = -1;
                    }
                    else
                    {
                        for (int p = 0; p < paramCount; ++p)
                        {
                            int code = params[p];
                            if (code == 0)
                            {
                                baseFg = 7;
                                baseBg = 0;
                                bold = false;
                                blink = false;
                                reverse = false;
                                fgOverride = -1;
                                bgOverride = -1;
                            }
                            else if (code == 1)
                            {
                                bold = true;
                            }
                            else if (code == 2 || code == 22)
                            {
                                bold = false;
                            }
                            else if (code == 5 || code == 6)
                            {
                                blink = true;
                            }
                            else if (code == 25)
                            {
                                blink = false;
                            }
                            else if (code == 7)
                            {
                                reverse = true;
                            }
                            else if (code == 27)
                            {
                                reverse = false;
                            }
                            else if (code >= 30 && code <= 37)
                            {
                                baseFg = static_cast<uint8_t>(code - 30);
                                fgOverride = -1;
                            }
                            else if (code == 39)
                            {
                                baseFg = 7;
                                fgOverride = -1;
                            }
                            else if (code >= 40 && code <= 47)
                            {
                                baseBg = static_cast<uint8_t>(code - 40);
                                bgOverride = -1;
                            }
                            else if (code == 49)
                            {
                                baseBg = 0;
                                bgOverride = -1;
                            }
                            else if (code >= 90 && code <= 97)
                            {
                                fgOverride = static_cast<int8_t>(8 + (code - 90));
                            }
                            else if (code >= 100 && code <= 107)
                            {
                                bgOverride = static_cast<int8_t>(8 + (code - 100));
                            }
                            else if ((code == 38 || code == 48) && p + 4 < paramCount &&
                                     params[p + 1] == 2)
                            {
                                uint8_t idx =
                                  nearestVgaColor(params[p + 2], params[p + 3], params[p + 4]);
                                if (code == 38)
                                {
                                    fgOverride = static_cast<int8_t>(idx);
                                }
                                else
                                {
                                    bgOverride = static_cast<int8_t>(idx);
                                }
                                p += 4;
                            }
                        }
                    }
                    break;

                case 't':
                    // PabloDraw / Moebius 24-bit color: ESC[1;r;g;bt (fg) or ESC[0;r;g;bt (bg)
                    if (paramCount >= 4)
                    {
                        uint8_t idx = nearestVgaColor(params[1], params[2], params[3]);
                        if (params[0] == 1)
                        {
                            fgOverride = static_cast<int8_t>(idx);
                        }
                        else if (params[0] == 0)
                        {
                            bgOverride = static_cast<int8_t>(idx);
                        }
                    }
                    break;

                case 'A':
                    cy = clampInt(cy - (p0 > 0 ? p0 : 1), 0, maxRows - 1);
                    break;
                case 'B':
                    cy = clampInt(cy + (p0 > 0 ? p0 : 1), 0, maxRows - 1);
                    break;
                case 'C':
                    cx = clampInt(cx + (p0 > 0 ? p0 : 1), 0, cols - 1);
                    break;
                case 'D':
                    cx = clampInt(cx - (p0 > 0 ? p0 : 1), 0, cols - 1);
                    break;
                case 'H':
                case 'f':
                    cy = clampInt((p0 > 0 ? p0 : 1) - 1, 0, maxRows - 1);
                    cx = clampInt((p1 > 0 ? p1 : 1) - 1, 0, cols - 1);
                    break;
                case 's':
                    savedX = cx;
                    savedY = cy;
                    break;
                case 'u':
                    cx = clampInt(savedX, 0, cols - 1);
                    cy = clampInt(savedY, 0, maxRows - 1);
                    break;
                case 'J':
                    if (p0 == 2)
                    {
                        const uint8_t attr = currentAttr();
                        const int clearRows =
                          (maxRowUsed + 1 < kVisibleRows) ? kVisibleRows : (maxRowUsed + 1);
                        const int capped = clampInt(clearRows, 1, maxRows);
                        for (int r = 0; r < capped; ++r)
                        {
                            for (int c = 0; c < cols; ++c)
                            {
                                grid[r * cols + c] = { ' ', attr };
                            }
                        }
                        cx = 0;
                        cy = 0;
                    }
                    break;
                case 'K':
                    if (p0 == 0 && cy < maxRows)
                    {
                        ensureRowsCleared(cy);
                        const uint8_t attr = currentAttr();
                        for (int c = cx; c < cols; ++c)
                        {
                            grid[cy * cols + c] = { ' ', attr };
                        }
                    }
                    break;
                default:
                    break;
            }
            continue;
        }

        if (ch == 0x00u || ch == 0x07u || ch == 0x08u)
        {
            continue;
        }

        // Deferred wrap: only wrap when a printable character is actually written past the last col.
        if (cx >= cols)
        {
            cx = 0;
            if (cy + 1 < maxRows)
            {
                ++cy;
            }
            else
            {
                break;
            }
        }

        ensureRowsCleared(cy);
        grid[cy * cols + cx] = { ch, currentAttr() };
        if (cy > maxRowUsed)
        {
            maxRowUsed = cy;
        }
        ++cx;
    }

    result.rows = maxRowUsed + 1;
    if (result.sauce.present && result.sauce.height > 0)
    {
        const int sauceRows = clampInt(static_cast<int>(result.sauce.height), 1, maxRows);
        if (sauceRows > result.rows)
        {
            result.rows = sauceRows;
        }
    }
    ensureRowsCleared(result.rows - 1);
    return result;
}

void renderRowRgb565(const Cell* grid,
                     int cols,
                     int totalRows,
                     int rowIdx,
                     const uint8_t* font4k,
                     uint16_t* outPixels)
{
    if (outPixels == nullptr || font4k == nullptr)
    {
        return;
    }

    const int clampedCols = clampInt(cols, 1, kMaxCols);
    const int contentPx = clampedCols * kGlyphWidth;
    const int leftPadPx = (kViewportWidth - contentPx) / 2;
    const int rightPadStart = leftPadPx + contentPx;
    const bool validRow = (grid != nullptr && rowIdx >= 0 && rowIdx < totalRows);

    for (int py = 0; py < kGlyphHeight; ++py)
    {
        uint16_t* line = outPixels + py * kViewportWidth;

        for (int x = 0; x < leftPadPx; ++x)
        {
            line[x] = 0x0000u;
        }

        if (validRow)
        {
            const Cell* rowCells = grid + rowIdx * clampedCols;
            uint16_t* dst = line + leftPadPx;
            for (int c = 0; c < clampedCols; ++c)
            {
                const Cell cell = rowCells[c];
                const uint16_t fg = kVgaPalette[cell.attr & 0x0Fu];
                const uint16_t bg = kVgaPalette[(cell.attr >> 4) & 0x0Fu];
                const uint8_t bits = font4k[static_cast<size_t>(cell.ch) * kGlyphHeight + py];

                dst[0] = (bits & 0x80u) ? fg : bg;
                dst[1] = (bits & 0x40u) ? fg : bg;
                dst[2] = (bits & 0x20u) ? fg : bg;
                dst[3] = (bits & 0x10u) ? fg : bg;
                dst[4] = (bits & 0x08u) ? fg : bg;
                dst[5] = (bits & 0x04u) ? fg : bg;
                dst[6] = (bits & 0x02u) ? fg : bg;
                dst[7] = (bits & 0x01u) ? fg : bg;
                dst += 8;
            }
        }
        else
        {
            for (int x = leftPadPx; x < rightPadStart; ++x)
            {
                line[x] = 0x0000u;
            }
        }

        for (int x = rightPadStart; x < kViewportWidth; ++x)
        {
            line[x] = 0x0000u;
        }
    }
}

const char* preferredFontFilename(const char* sauceFontName)
{
    if (sauceFontName == nullptr || sauceFontName[0] == '\0')
    {
        return "amiga_topaz2plus.fnt";
    }
    if (containsCaseInsensitive(sauceFontName, "topaz"))
    {
        return "amiga_topaz2plus.fnt";
    }
    if (containsCaseInsensitive(sauceFontName, "noodle") ||
        containsCaseInsensitive(sauceFontName, "p0t"))
    {
        return "amiga_potnoodle.fnt";
    }
    if (containsCaseInsensitive(sauceFontName, "knight"))
    {
        return "amiga_microknightplus.fnt";
    }
    if (containsCaseInsensitive(sauceFontName, "mosoul"))
    {
        return "amiga_mosoul.fnt";
    }
    if (containsCaseInsensitive(sauceFontName, "ibm") ||
        containsCaseInsensitive(sauceFontName, "vga") ||
        containsCaseInsensitive(sauceFontName, "cp437"))
    {
        return "ibm_vga.fnt";
    }
    return "amiga_topaz2plus.fnt";
}

} // namespace AnsiRenderer
