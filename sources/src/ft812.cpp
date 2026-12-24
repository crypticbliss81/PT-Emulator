// FT812 display controller: SPI protocol, coprocessor front end and display
// list renderer. Geometry is in 1/16 pixel like on the chip.
#include "cpu.h"
#include "devices.h"
#include "romfont.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>

Ft812::Ft812()
{
    reset();
}

void Ft812::reset()
{
    std::fill(mem.begin(), mem.end(), 0);
    std::fill(activeList.begin(), activeList.end(), 0);
    listWords = listPeak = 0;
    put32(kRegs + 0x00, 0x7C);     // REG_ID
    put32(kRegs + 0x0C, 60000000); // REG_FREQUENCY
    // 256-step ramp in the ROM, used by CMD_GRADIENT: it starts 128 pixels in.
    for (int i = 0; i < 512; i++)
        mem[0x200065 + i] = (uint8_t)std::clamp(i - 128, 0, 255);
    for (Bitmap& b : bitmaps)
        b = Bitmap{};
    loadRomFonts();
    coprocessorReset();
}

// The fonts in the ROM of the real chip are not free. These are scaled from
// Roboto Mono and have the cell heights of the originals, but not their widths.
void Ft812::loadRomFonts()
{
    constexpr uint32_t kTable = 0x201EE0;
    static const uint8_t kHeights[16] = { 8, 8, 16, 16, 13, 17, 20, 22, 29, 38, 16, 20, 25, 28, 36, 49 };
    auto source = [](int c, int x, int y) {
        if (x < 0 || y < 0 || x >= kRomFontWidth || y >= kRomFontHeight)
            return 0;
        uint8_t pair = kRomFontGlyphs[c - 32][y * kRomFontStride + x / 2];
        return x & 1 ? pair & 15 : pair >> 4;
    };
    put32(0x2FFFFC, kTable);
    uint32_t data = kTable + 19 * 148;
    for (int font = 0; font < 16; font++)
    {
        int h = kHeights[font], w = std::max(4, (h * kRomFontWidth + kRomFontHeight / 2) / kRomFontHeight);
        int stride = (w + 1) / 2;
        uint32_t block = kTable + font * 148;
        for (int c = 32; c < 127; c++)
        {
            mem[block + c] = (uint8_t)w;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    // Sample positions in 1/256 of a source pixel
                    int sx = ((2 * x + 1) * kRomFontWidth * 128) / w - 128;
                    int sy = ((2 * y + 1) * kRomFontHeight * 128) / h - 128;
                    int ix = sx >> 8, iy = sy >> 8, fx = sx & 255, fy = sy & 255;
                    int v = (source(c, ix, iy) * (256 - fx) + source(c, ix + 1, iy) * fx) * (256 - fy) +
                            (source(c, ix, iy + 1) * (256 - fx) + source(c, ix + 1, iy + 1) * fx) * fy;
                    mem[data + (c * h + y) * stride + x / 2] |= (uint8_t)(((v + 32768) >> 16) << (x & 1 ? 0 : 4));
                }
        }
        put32(block + 128, 2); // L4
        put32(block + 132, stride);
        put32(block + 136, w);
        put32(block + 140, h);
        put32(block + 144, data);
        Bitmap& b = bitmaps[16 + font];
        b.source = data;
        b.format = 2;
        b.stride = stride;
        b.layoutHeight = b.height = h;
        b.width = w;
        data += 128 * h * stride;
    }
}

void Ft812::copyPicture(const Ft812& from)
{
    memcpy(&mem[0], &from.mem[0], 0x100000);
    memcpy(&mem[kRegs], &from.mem[kRegs], 0x1000);
    activeList = from.activeList;
    std::copy(std::begin(from.bitmaps), std::end(from.bitmaps), bitmaps);
}

//---------------------------------------------------------------- SPI
uint8_t Ft812::transfer(uint8_t v)
{
    if (!selected)
        return 0;
    int n = count;
    if (count < 4)
        count++;
    if (n == 0)
    {
        writing = (v & 0xC0) == 0x80;
        hostCommand = (v & 0xC0) == 0x40;
        address = (uint32_t)(v & 0x3F) << 16;
        return 0;
    }
    if (hostCommand)
        return 0;
    if (n == 1)
    {
        address |= (uint32_t)v << 8;
        return 0;
    }
    if (n == 2)
    {
        address |= v;
        return 0;
    }
    uint8_t out = 0;
    if (writing)
    {
        mem[address & 0x3FFFFF] = v;
        bytesWritten++;
        afterWrite(address);
    }
    else if (n == 3)
        return 0; // dummy byte
    else
        out = mem[address & 0x3FFFFF];
    // Bursts into the command FIFO wrap around inside of it.
    if (address >= kRamCmd && address < kRamCmd + 0x1000)
        address = kRamCmd + ((address + 1) & 0xFFF);
    else
        address++;
    return out;
}

void Ft812::afterWrite(uint32_t a)
{
    constexpr uint32_t kCmdRead = kRegs + 0xF8, kCmdWrite = kRegs + 0xFC;
    if (a == kDlSwap && mem[a] && mem[kPclk] == 0)
        swapLists(); // nothing is being scanned out, so there is no frame to wait for
    else if (a == kCmdWrite + 1)
        coprocessorFeed(get32(kCmdRead) & 0xFFC, get32(kCmdWrite) & 0xFFC);
}

// Runs the active list without drawing, for what it leaves behind in the handles.
static void trackState(Ft812& chip);

void Ft812::swapLists()
{
    for (uint32_t i = 0; i < 2048; i++)
    {
        uint32_t w = get32(kRamDl + i * 4);
        put32(kRamDl + i * 4, activeList[i]);
        activeList[i] = w;
    }
    mem[kDlSwap] = 0;
    swaps++;
    // The list ends with DISPLAY, which is the word 0.
    auto end = std::find(activeList.begin(), activeList.end(), 0u);
    listWords = (uint32_t)(end - activeList.begin()) + (end != activeList.end());
    listPeak = std::max(listPeak, listWords);
    trackState(*this);
}

void Ft812::frameTick()
{
    frames++;
    if (mem[kDlSwap])
        swapLists();
}

//---------------------------------------------------------------- renderer

namespace
{
struct Rgba
{
    int r, g, b, a;
};

using Bitmap = Ft812::Bitmap;

struct Context
{
    int r = 255, g = 255, b = 255, a = 255;
    int clearR = 0, clearG = 0, clearB = 0, clearA = 0;
    int scissorX = 0, scissorY = 0, scissorW = 2048, scissorH = 2048;
    int pointSize = 16, lineWidth = 16;
    int handle = 0, cell = 0;
    int32_t ta = 256, tb = 0, tc = 0, td = 0, te = 256, tf = 0;
    int blendSrc = 2, blendDst = 4;
    int colorMask = 15;
    int alphaFunc = 7, alphaRef = 0;
    int translateX = 0, translateY = 0;
    int vertexFormat = 4;
    uint32_t palette = 0;
};

int32_t signExtend(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }
int mul255(int a, int b) { return (a * b + 127) / 255; }
} // namespace

struct Renderer
{
    Ft812& chip;
    bool drawing; // false: only follow the state changes
    const float scale; // output pixels per display pixel
    const int W, H;    // output size
    std::vector<Rgba> rows[2]; // for scaled bitmaps
    int bandTop = 0, bandBottom = 0; // the rows this renderer draws, inclusive
    Bitmap bitmaps[32];              // handle setup, written back by trackState
    mutable uint64_t unsupported = 0;
    Context c;
    std::vector<Context> saved;
    int primitive = 0;
    bool havePrevious = false;
    int px = 0, py = 0;

    Renderer(Ft812& chip, bool drawing, float scale = 1)
        : chip(chip), drawing(drawing), scale(scale), W(Ft812::scaled(chip.width(), scale)),
          H(Ft812::scaled(chip.height(), scale))
    {
        bandBottom = H - 1;
        std::copy(std::begin(chip.bitmaps), std::end(chip.bitmaps), bitmaps);
    }
    // Draws rows top to bottom into a shared frame buffer.
    void drawBand(uint8_t* frame, int top, int bottom)
    {
        bandTop = top;
        bandBottom = bottom;
        target = frame;
        run();
    }
    uint8_t* target = nullptr;

    int factor(int f, int srcA, int dstA) const
    {
        switch (f)
        {
            case 1: return 255;
            case 2: return srcA;
            case 3: return dstA;
            case 4: return 255 - srcA;
            case 5: return 255 - dstA;
            default: return 0;
        }
    }
    // Display coordinates have their whole numbers in the middle of the pixels.
    float toDisplay(int i) const { return (i + 0.5f) / scale - 0.5f; }
    float toOutput(float v) const { return (v + 0.5f) * scale - 0.5f; }
    // First output pixel with its middle at or behind the left edge of a display pixel
    int firstPixel(int v) const { return (int)std::ceil(v * scale - 0.5f); }
    void clipRange(int& x0, int& y0, int& x1, int& y1) const // inclusive
    {
        x0 = std::max({ x0, 0, firstPixel(c.scissorX) });
        y0 = std::max({ y0, bandTop, firstPixel(c.scissorY) });
        x1 = std::min({ x1, W - 1, firstPixel(c.scissorX + c.scissorW) - 1 });
        y1 = std::min({ y1, bandBottom, firstPixel(c.scissorY + c.scissorH) - 1 });
    }
    // Output pixels that can be touched by something between a and b
    void shapeRange(float ax, float ay, float bx, float by, float rad, int& x0, int& y0, int& x1, int& y1) const
    {
        x0 = (int)std::floor(toOutput(ax - rad) - 1);
        x1 = (int)std::ceil(toOutput(bx + rad) + 1);
        y0 = (int)std::floor(toOutput(ay - rad) - 1);
        y1 = (int)std::ceil(toOutput(by + rad) + 1);
        clipRange(x0, y0, x1, y1);
    }
    bool alphaTest(int a) const
    {
        switch (c.alphaFunc)
        {
            case 0: return false;
            case 1: return a < c.alphaRef;
            case 2: return a <= c.alphaRef;
            case 3: return a > c.alphaRef;
            case 4: return a >= c.alphaRef;
            case 5: return a == c.alphaRef;
            case 6: return a != c.alphaRef;
            default: return true;
        }
    }
    // The caller has clipped x and y.
    void put(int x, int y, const Rgba& s)
    {
        uint8_t* d = &target[((size_t)y * W + x) * 4];
        // Usual blending, where the arithmetic below gives the same in short
        if (c.alphaFunc == 7 && c.colorMask == 15 && c.blendSrc == 2 && c.blendDst == 4)
        {
            if (s.a == 0)
                return;
            if (s.a == 255)
            {
                d[0] = (uint8_t)s.r;
                d[1] = (uint8_t)s.g;
                d[2] = (uint8_t)s.b;
                d[3] = 255;
                return;
            }
        }
        if (!alphaTest(s.a))
            return;
        int sf = factor(c.blendSrc, s.a, d[3]), df = factor(c.blendDst, s.a, d[3]);
        const int in[4] = { s.r, s.g, s.b, s.a };
        for (int i = 0; i < 4; i++)
        {
            if (c.colorMask >> (3 - i) & 1)
                d[i] = (uint8_t)std::min(255, mul255(in[i], sf) + mul255(d[i], df));
        }
    }
    void putCoverage(int x, int y, float coverage)
    {
        if (coverage <= 0)
            return;
        int a = (int)std::lround(c.a * std::min(coverage, 1.0f));
        put(x, y, { c.r, c.g, c.b, a });
    }

    //------------------------------------------------------------ shapes

    void point(int x, int y)
    {
        float cx = x / 16.0f, cy = y / 16.0f, rad = c.pointSize / 16.0f;
        int x0, y0, x1, y1;
        shapeRange(cx, cy, cx, cy, rad, x0, y0, x1, y1);
        for (int j = y0; j <= y1; j++)
            for (int i = x0; i <= x1; i++)
                putCoverage(i, j, (rad - std::hypot(toDisplay(i) - cx, toDisplay(j) - cy)) * scale + 0.5f);
    }
    void line(int xa, int ya, int xb, int yb)
    {
        float ax = xa / 16.0f, ay = ya / 16.0f, bx = xb / 16.0f, by = yb / 16.0f;
        float rad = c.lineWidth / 16.0f, dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        int x0, y0, x1, y1;
        shapeRange(std::min(ax, bx), std::min(ay, by), std::max(ax, bx), std::max(ay, by), rad, x0, y0, x1, y1);
        for (int j = y0; j <= y1; j++)
        {
            float y = toDisplay(j);
            for (int i = x0; i <= x1; i++)
            {
                float x = toDisplay(i);
                float t = len2 > 0 ? std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0f, 1.0f) : 0;
                putCoverage(i, j, (rad - std::hypot(x - ax - t * dx, y - ay - t * dy)) * scale + 0.5f);
            }
        }
    }
    void rect(int xa, int ya, int xb, int yb)
    {
        float ax = std::min(xa, xb) / 16.0f, bx = std::max(xa, xb) / 16.0f;
        float ay = std::min(ya, yb) / 16.0f, by = std::max(ya, yb) / 16.0f;
        float rad = c.lineWidth / 16.0f;
        int x0, y0, x1, y1;
        shapeRange(ax, ay, bx, by, rad, x0, y0, x1, y1);
        for (int j = y0; j <= y1; j++)
        {
            float y = toDisplay(j), dy = std::max({ ay - y, y - by, 0.0f });
            // Pixels well inside are simply covered.
            int inside0 = x1 + 1, inside1 = x1;
            if (dy == 0 && rad * scale >= 0.5f)
            {
                inside0 = std::max(x0, (int)std::ceil(toOutput(ax)));
                inside1 = std::min(x1, (int)std::floor(toOutput(bx)));
            }
            for (int i = x0; i <= x1; i++)
            {
                if (i == inside0)
                {
                    for (; i <= inside1; i++)
                        put(i, j, { c.r, c.g, c.b, c.a });
                    if (i > x1)
                        break;
                }
                float x = toDisplay(i), dx = std::max({ ax - x, x - bx, 0.0f });
                float d = dx == 0 ? dy : dy == 0 ? dx : std::hypot(dx, dy);
                putCoverage(i, j, (rad - d) * scale + 0.5f);
            }
        }
    }
    void edge(int xa, int ya, int xb, int yb)
    {
        bool vertical = primitive == 7 || primitive == 8; // above, below
        if (!vertical)
        {
            std::swap(xa, ya);
            std::swap(xb, yb);
        }
        if (xa > xb)
        {
            std::swap(xa, xb);
            std::swap(ya, yb);
        }
        if (xa == xb)
            return;
        for (int i = (int)std::ceil(toOutput(xa / 16.0f)); toDisplay(i) * 16 < xb; i++)
        {
            float v = toOutput((ya + (toDisplay(i) * 16 - xa) * (yb - ya) / (xb - xa)) / 16.0f);
            bool after = primitive == 8 || primitive == 5; // below, right
            int x0 = 0, y0 = 0, x1 = W - 1, y1 = H - 1;
            if (vertical)
            {
                x0 = x1 = i;
                (after ? y0 : y1) = (int)std::floor(v);
            }
            else
            {
                y0 = y1 = i;
                (after ? x0 : x1) = (int)std::floor(v);
            }
            clipRange(x0, y0, x1, y1);
            for (int y = y0; y <= y1; y++)
                for (int x = x0; x <= x1; x++)
                {
                    float d = (vertical ? y : x) - v;
                    putCoverage(x, y, after ? d + 1 : 1 - d);
                }
        }
    }

    //------------------------------------------------------------ bitmaps

    uint8_t byteAt(uint32_t a) const { return chip.mem[a & 0x3FFFFF]; }
    uint16_t wordAt(uint32_t a) const { return byteAt(a) | byteAt(a + 1) << 8; }
    static Rgba from565(uint16_t v)
    {
        int r = v >> 11, g = v >> 5 & 63, b = v & 31;
        return { r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255 };
    }
    static Rgba from4444(uint16_t v)
    {
        return { (v >> 8 & 15) * 17, (v >> 4 & 15) * 17, (v & 15) * 17, (v >> 12) * 17 };
    }
    static int bitsPerPixel(int format)
    {
        switch (format)
        {
            case 1: return 1;
            case 17: return 2;
            case 2: return 4;
            case 0:
            case 6:
            case 7: return 16;
            default: return 8;
        }
    }
    Rgba texel(const Bitmap& b, uint32_t base, int x, int y) const
    {
        int widthPx = (int)(b.stride * 8) / bitsPerPixel(b.format), heightPx = (int)b.layoutHeight;
        if (b.repeatX && widthPx)
            x = ((x % widthPx) + widthPx) % widthPx;
        if (b.repeatY && heightPx)
            y = ((y % heightPx) + heightPx) % heightPx;
        if (x < 0 || y < 0 || x >= widthPx || y >= heightPx)
            return { 0, 0, 0, 0 };
        uint32_t row = base + (uint32_t)y * b.stride;
        switch (b.format)
        {
            case 0:
            {
                uint16_t v = wordAt(row + x * 2);
                int r = v >> 10 & 31, g = v >> 5 & 31, bl = v & 31;
                return { r << 3 | r >> 2, g << 3 | g >> 2, bl << 3 | bl >> 2, (v >> 15) * 255 };
            }
            case 1: return { 255, 255, 255, (byteAt(row + x / 8) >> (7 - (x & 7)) & 1) * 255 };
            case 17: return { 255, 255, 255, (byteAt(row + x / 4) >> (6 - (x & 3) * 2) & 3) * 85 };
            case 2: return { 255, 255, 255, (byteAt(row + x / 2) >> (4 - (x & 1) * 4) & 15) * 17 };
            case 3: return { 255, 255, 255, byteAt(row + x) };
            case 4:
            {
                uint8_t v = byteAt(row + x);
                return { (v >> 5) * 255 / 7, (v >> 2 & 7) * 255 / 7, (v & 3) * 85, 255 };
            }
            case 5:
            {
                uint8_t v = byteAt(row + x);
                return { (v >> 4 & 3) * 85, (v >> 2 & 3) * 85, (v & 3) * 85, (v >> 6) * 85 };
            }
            case 6: return from4444(wordAt(row + x * 2));
            case 7: return from565(wordAt(row + x * 2));
            case 14: return from565(wordAt(c.palette + byteAt(row + x) * 2));
            case 15: return from4444(wordAt(c.palette + byteAt(row + x) * 2));
            case 16: // one channel per pass, selected by the palette address
            {
                int v = byteAt(c.palette + byteAt(row + x) * 4);
                return { v, v, v, v };
            }
            default: unsupported |= 1u << 31; return { 0, 0, 0, 0 };
        }
    }
    // Colour of a bitmap at a whole display pixel, counted from its corner
    Rgba bitmapPixel(const Bitmap& b, uint32_t base, int64_t dx, int64_t dy) const
    {
        int32_t u = (int32_t)(c.ta * dx + c.tb * dy + c.tc);
        int32_t v = (int32_t)(c.td * dx + c.te * dy + c.tf);
        Rgba t;
        if (b.bilinear)
            t = mix(texel(b, base, u >> 8, v >> 8), texel(b, base, (u >> 8) + 1, v >> 8),
                    texel(b, base, u >> 8, (v >> 8) + 1), texel(b, base, (u >> 8) + 1, (v >> 8) + 1), u & 255, v & 255);
        else
            t = texel(b, base, u >> 8, v >> 8);
        return { mul255(t.r, c.r), mul255(t.g, c.g), mul255(t.b, c.b), mul255(t.a, c.a) };
    }
    static Rgba mix(const Rgba& p00, const Rgba& p10, const Rgba& p01, const Rgba& p11, int fu, int fv)
    {
        auto one = [&](int a, int b, int c, int d) {
            return ((a * (256 - fu) + b * fu) * (256 - fv) + (c * (256 - fu) + d * fu) * fv) >> 16;
        };
        return { one(p00.r, p10.r, p01.r, p11.r), one(p00.g, p10.g, p01.g, p11.g), one(p00.b, p10.b, p01.b, p11.b),
                 one(p00.a, p10.a, p01.a, p11.a) };
    }
    void bitmap(int x, int y, int handle, int cell)
    {
        const Bitmap& b = bitmaps[handle & 31];
        uint32_t base = b.source + (uint32_t)cell * b.stride * b.layoutHeight;
        int left = x >> 4, top = y >> 4; // whole pixels; the fraction is dropped
        int w = b.width ? b.width : 2048, h = b.height ? b.height : 2048;
        int x0 = firstPixel(left), y0 = firstPixel(top), x1 = firstPixel(left + w) - 1, y1 = firstPixel(top + h) - 1;
        clipRange(x0, y0, x1, y1);
        if (x0 > x1 || y0 > y1)
            return;
        if (scale == 1)
        {
            for (int j = y0; j <= y1; j++)
                for (int i = x0; i <= x1; i++)
                    put(i, j, bitmapPixel(b, base, i - left, j - top));
            return;
        }
        // Positions in 1/256 display pixel. Nothing is mixed in from outside of
        // the bitmap, so that tiles still join without a seam.
        auto position = [&](int i, int start, int size) {
            return std::clamp((int)std::lround((toDisplay(i) - start) * 256), 0, (size - 1) * 256);
        };
        int first = position(x0, left, w) >> 8, last = std::min((position(x1, left, w) >> 8) + 1, w - 1);
        int loaded[2] = { -1, -1 };
        auto row = [&](int dy) -> const Rgba* {
            int k = dy & 1;
            if (loaded[k] != dy)
            {
                loaded[k] = dy;
                rows[k].resize(last - first + 1);
                for (int dx = first; dx <= last; dx++)
                    rows[k][dx - first] = bitmapPixel(b, base, dx, dy);
            }
            return rows[k].data() - first;
        };
        for (int j = y0; j <= y1; j++)
        {
            int v = position(j, top, h);
            const Rgba *upper = row(v >> 8), *lower = row(std::min((v >> 8) + 1, h - 1));
            for (int i = x0; i <= x1; i++)
            {
                int u = position(i, left, w), next = std::min((u >> 8) + 1, w - 1);
                put(i, j, mix(upper[u >> 8], upper[next], lower[u >> 8], lower[next], u & 255, v & 255));
            }
        }
    }

    //------------------------------------------------------------ display list

    void vertex(int x, int y, int handle, int cell)
    {
        x += c.translateX;
        y += c.translateY;
        switch (primitive)
        {
            case 1: bitmap(x, y, handle, cell); return;
            case 2: point(x, y); return;
            case 3:
            case 9:
                if (havePrevious)
                    primitive == 3 ? line(px, py, x, y) : rect(px, py, x, y);
                havePrevious = !havePrevious;
                break;
            case 4:
            case 5:
            case 6:
            case 7:
            case 8:
                if (havePrevious)
                    primitive == 4 ? line(px, py, x, y) : edge(px, py, x, y);
                havePrevious = true;
                break;
            default: return;
        }
        px = x;
        py = y;
    }

    bool execute(uint32_t w) // false ends the list
    {
        uint32_t op = w >> 24;
        if (!drawing && (op >= 0x40 || op == 38))
            return true;
        if (op >= 0x80 && op < 0xC0)
        {
            vertex((int)(w >> 21 & 511) * 16, (int)(w >> 12 & 511) * 16, w >> 7 & 31, w & 127);
            return true;
        }
        if (op >= 0x40 && op < 0x80)
        {
            int shift = 4 - c.vertexFormat;
            vertex(signExtend(w >> 15 & 0x7FFF, 15) * (1 << shift), signExtend(w & 0x7FFF, 15) * (1 << shift),
                   c.handle, c.cell);
            return true;
        }
        Bitmap& b = bitmaps[c.handle & 31];
        switch (op)
        {
            case 0: return false;
            case 1: b.source = w & 0x3FFFFF; break;
            case 2:
                c.clearR = w >> 16 & 255;
                c.clearG = w >> 8 & 255;
                c.clearB = w & 255;
                break;
            case 4:
                c.r = w >> 16 & 255;
                c.g = w >> 8 & 255;
                c.b = w & 255;
                break;
            case 5: c.handle = w & 31; break;
            case 6: c.cell = w & 127; break;
            case 7:
                b.format = w >> 19 & 31;
                b.stride = (b.stride & ~1023u) | (w >> 9 & 1023);
                b.layoutHeight = (b.layoutHeight & ~511u) | (w & 511);
                // Without the high bits a height of 0 means 512 rows.
                break;
            case 8:
                b.bilinear = w >> 20 & 1;
                b.repeatX = w >> 19 & 1;
                b.repeatY = w >> 18 & 1;
                b.width = (b.width & ~511u) | (w >> 9 & 511);
                b.height = (b.height & ~511u) | (w & 511);
                break;
            case 9:
                c.alphaFunc = w >> 8 & 7;
                c.alphaRef = w & 255;
                break;
            case 11:
                c.blendSrc = w >> 3 & 7;
                c.blendDst = w & 7;
                break;
            case 13: c.pointSize = w & 0x1FFF; break;
            case 14: c.lineWidth = w & 0xFFF; break;
            case 15: c.clearA = w & 255; break;
            case 16: c.a = w & 255; break;
            case 3:
            case 17:
            case 18:
            case 19:
            case 20: break; // tags and stencil clear values: touch is not used
            case 21: c.ta = signExtend(w, 17); break;
            case 22: c.tb = signExtend(w, 17); break;
            case 23: c.tc = signExtend(w, 24); break;
            case 24: c.td = signExtend(w, 17); break;
            case 25: c.te = signExtend(w, 17); break;
            case 26: c.tf = signExtend(w, 24); break;
            case 27:
                c.scissorX = w >> 11 & 2047;
                c.scissorY = w & 2047;
                break;
            case 28:
                c.scissorW = w >> 12 & 4095;
                c.scissorH = w & 4095;
                break;
            case 31:
                primitive = w & 15;
                havePrevious = false;
                break;
            case 32: c.colorMask = w & 15; break;
            case 33: primitive = 0; break;
            case 34:
                saved.push_back(c);
                if (saved.size() > 4)
                    saved.erase(saved.begin());
                break;
            case 35:
                if (!saved.empty())
                {
                    c = saved.back();
                    saved.pop_back();
                }
                break;
            case 38:
                if (w & 4)
                {
                    int x0 = 0, y0 = 0, x1 = W - 1, y1 = H - 1;
                    clipRange(x0, y0, x1, y1);
                    for (int y = y0; y <= y1; y++)
                        for (int x = x0; x <= x1; x++)
                        {
                            uint8_t* d = &target[((size_t)y * W + x) * 4];
                            d[0] = (uint8_t)c.clearR;
                            d[1] = (uint8_t)c.clearG;
                            d[2] = (uint8_t)c.clearB;
                            d[3] = (uint8_t)c.clearA;
                        }
                }
                break;
            case 39: c.vertexFormat = std::min<int>(w & 7, 4); break;
            case 40:
                b.stride = (b.stride & 1023) | (w >> 2 & 3) << 10;
                b.layoutHeight = (b.layoutHeight & 511) | (w & 3) << 9;
                break;
            case 41:
                b.width = (b.width & 511) | (w >> 2 & 3) << 9;
                b.height = (b.height & 511) | (w & 3) << 9;
                break;
            case 42: c.palette = w & 0x3FFFFF; break;
            case 43: c.translateX = signExtend(w, 17); break;
            case 44: c.translateY = signExtend(w, 17); break;
            case 45: break;
            default:
                if (op < 64)
                    unsupported |= 1ull << op;
                break;
        }
        return true;
    }

    void run()
    {
        uint32_t pc = 0;
        std::vector<uint32_t> calls;
        for (int steps = 0; steps < 100000 && pc < 2048; steps++)
        {
            uint32_t w = chip.activeList[pc++];
            uint32_t op = w >> 24;
            if (op == 29)
            {
                calls.push_back(pc);
                pc = w & 0xFFFF;
            }
            else if (op == 30)
                pc = w & 0xFFFF;
            else if (op == 36)
            {
                if (calls.empty())
                    break;
                pc = calls.back();
                calls.pop_back();
            }
            else if (op == 37)
                execute(chip.get32(Ft812::kRegs + 0xD8 + (w & 1) * 4));
            else if (!execute(w))
                break;
        }
    }
};

static void trackState(Ft812& chip)
{
    HostFloat keep; // this may run in the middle of a guest instruction
    Renderer r(chip, false);
    r.run();
    std::copy(std::begin(r.bitmaps), std::end(r.bitmaps), chip.bitmaps);
    chip.unsupported |= r.unsupported;
}

void Ft812::render(std::vector<uint32_t>& pixels, float scale)
{
    // The panel is mounted upside down and REG_ROTATE makes up for it, so the
    // picture is simply drawn the way the user sees it.
    // Every band runs the whole list on its own copy of the state.
    int w = scaled(width(), scale), h = scaled(height(), scale);
    std::vector<uint8_t> frame((size_t)w * h * 4, 0);
    int bands = std::clamp((int)std::thread::hardware_concurrency(), 1, std::max(1, h / 32));
    std::vector<Renderer> renderers;
    for (int i = 0; i < bands; i++)
        renderers.emplace_back(*this, true, scale);
    std::vector<std::thread> helpers;
    for (int i = 1; i < bands; i++)
        helpers.emplace_back([&, i] { renderers[i].drawBand(frame.data(), h * i / bands, h * (i + 1) / bands - 1); });
    renderers[0].drawBand(frame.data(), 0, h / bands - 1);
    for (std::thread& t : helpers)
        t.join();
    for (const Renderer& r : renderers)
        unsupported |= r.unsupported;
    pixels.resize((size_t)w * h);
    for (size_t i = 0; i < pixels.size(); i++)
        pixels[i] = (uint32_t)frame[i * 4] << 16 | (uint32_t)frame[i * 4 + 1] << 8 | frame[i * 4 + 2];
}
