// FT812 coprocessor: takes commands from the 4 KB FIFO in RAM_CMD and turns
// them into display list words at REG_CMD_DL, or works on RAM_G directly.
// The chip is treated as infinitely fast: REG_CMD_READ follows REG_CMD_WRITE
// at once, and a command that is not complete yet waits for more bytes.
#include "cpu.h"
#include "devices.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace
{
constexpr uint32_t kRegCmdRead = Ft812::kRegs + 0xF8, kRegCmdDl = Ft812::kRegs + 0x100;
constexpr uint32_t kRegRotate = Ft812::kRegs + 0x58, kRomFontTable = 0x2FFFFC;
constexpr uint32_t kRamG = 0x0FFFFF; // mask of the 1 MB of general memory

// Display list words
uint32_t begin(int primitive) { return 0x1F000000u | primitive; }
uint32_t vertex2ii(int x, int y, int handle, int cell)
{
    return 0x80000000u | (uint32_t)(x & 511) << 21 | (uint32_t)(y & 511) << 12 | (uint32_t)(handle & 31) << 7 | (cell & 127);
}
uint32_t vertex2f(int x, int y) { return 0x40000000u | (uint32_t)(x & 0x7FFF) << 15 | (uint32_t)(y & 0x7FFF); }
uint32_t colorRgb(uint32_t rgb) { return 0x04000000u | (rgb & 0xFFFFFF); }
constexpr uint32_t kSave = 0x22000000, kRestore = 0x23000000, kEnd = 0x21000000;
constexpr int kBitmaps = 1, kRects = 9, kEdgeStripA = 7, kEdgeStripB = 8, kEdgeStripL = 6, kEdgeStripR = 5;

// Options
constexpr uint32_t kOptFlat = 256, kOptSigned = 256, kOptCenterX = 512, kOptCenterY = 1024, kOptRightX = 2048;

// Parameter words after the opcode, -1 for commands with a string or data behind them
int parameterWords(int op)
{
    switch (op)
    {
        case 0x00: case 0x01: case 0x17: case 0x26: case 0x2A: case 0x2F: case 0x31: case 0x32: case 0x40: return 0;
        case 0x02: case 0x09: case 0x0A: case 0x15: case 0x1F: case 0x23: case 0x29: case 0x34: case 0x36:
        case 0x38: case 0x3A: case 0x3C: return 1;
        case 0x16: case 0x19: case 0x1C: case 0x1E: case 0x27: case 0x28: case 0x2B: case 0x39: case 0x3F:
        case 0x41: return 2;
        case 0x18: case 0x1B: case 0x1D: case 0x25: case 0x2C: case 0x2D: case 0x2E: case 0x3B: case 0x43: return 3;
        case 0x0B: case 0x0F: case 0x10: case 0x11: case 0x13: case 0x14: case 0x30: case 0x37: return 4;
        case 0x33: return 6;
        case 0x20: case 0x21: return 13;
        default: return -1;
    }
}

//---------------------------------------------------------------- inflate
// A zlib stream decoder that reports whether the input was long enough.
struct Inflater
{
    const uint8_t* in;
    size_t n, pos = 0;
    uint32_t bits = 0;
    int count = 0;
    bool shortInput = false;
    std::vector<uint8_t>& mem;
    uint32_t out; // next RAM_G address
    uint32_t written = 0;

    Inflater(const uint8_t* in, size_t n, std::vector<uint8_t>& mem, uint32_t out) : in(in), n(n), mem(mem), out(out) {}

    int bit()
    {
        if (!count)
        {
            if (pos >= n)
            {
                shortInput = true;
                return 0;
            }
            bits = in[pos++];
            count = 8;
        }
        int b = bits & 1;
        bits >>= 1;
        count--;
        return b;
    }
    uint32_t take(int k)
    {
        uint32_t v = 0;
        for (int i = 0; i < k && !shortInput; i++)
            v |= (uint32_t)bit() << i;
        return v;
    }
    void put(uint8_t v)
    {
        mem[(out + written) & kRamG] = v;
        written++;
    }

    struct Huffman
    {
        uint16_t counts[16] = {}, symbols[320] = {};
    };
    static void build(Huffman& h, const uint8_t* lengths, int n)
    {
        std::fill(std::begin(h.counts), std::end(h.counts), 0);
        for (int i = 0; i < n; i++)
            h.counts[lengths[i]]++;
        h.counts[0] = 0;
        uint16_t offsets[16] = {};
        for (int i = 1; i < 16; i++)
            offsets[i] = offsets[i - 1] + h.counts[i - 1];
        for (int i = 0; i < n; i++)
            if (lengths[i])
                h.symbols[offsets[lengths[i]]++] = (uint16_t)i;
    }
    int decode(const Huffman& h)
    {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; len++)
        {
            code |= bit();
            if (shortInput)
                return -1;
            int c = h.counts[len];
            if (code - first < c)
                return h.symbols[index + code - first];
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return -2;
    }

    // 1: done, 0: needs more input, -1: broken stream
    int run()
    {
        static const uint16_t kLenBase[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                             35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
        static const uint8_t kLenExtra[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                             3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
        static const uint16_t kDistBase[] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                              193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                              6145, 8193, 12289, 16385, 24577 };
        static const uint8_t kDistExtra[] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                              7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
        uint32_t header = take(16);
        if (shortInput)
            return 0;
        if ((header & 15) != 8 || (((header & 255) << 8) | header >> 8) % 31)
            return -1;
        for (bool last = false; !last;)
        {
            last = take(1);
            int type = (int)take(2);
            if (shortInput)
                return 0;
            if (type == 0)
            {
                count = 0; // to the next byte boundary
                if (pos + 4 > n)
                    return 0;
                uint32_t len = in[pos] | in[pos + 1] << 8;
                pos += 4;
                if (pos + len > n)
                    return 0;
                for (uint32_t i = 0; i < len; i++)
                    put(in[pos++]);
                continue;
            }
            if (type == 3)
                return -1;
            Huffman lit, dist;
            uint8_t lengths[320] = {};
            if (type == 1)
            {
                for (int i = 0; i < 288; i++)
                    lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
                build(lit, lengths, 288);
                std::fill(lengths, lengths + 30, 5);
                build(dist, lengths, 30);
            }
            else
            {
                int hlit = (int)take(5) + 257, hdist = (int)take(5) + 1, hclen = (int)take(4) + 4;
                static const uint8_t kOrder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
                uint8_t cl[19] = {};
                for (int i = 0; i < hclen; i++)
                    cl[kOrder[i]] = (uint8_t)take(3);
                if (shortInput)
                    return 0;
                Huffman clh;
                build(clh, cl, 19);
                for (int i = 0; i < hlit + hdist;)
                {
                    int sym = decode(clh);
                    if (sym == -1)
                        return 0;
                    if (sym < 0)
                        return -1;
                    if (sym < 16)
                        lengths[i++] = (uint8_t)sym;
                    else
                    {
                        int repeat = sym == 16 ? 3 + (int)take(2) : sym == 17 ? 3 + (int)take(3) : 11 + (int)take(7);
                        if (sym == 16 && i == 0)
                            return -1;
                        uint8_t v = sym == 16 ? lengths[i - 1] : 0;
                        if (i + repeat > hlit + hdist)
                            return -1;
                        while (repeat--)
                            lengths[i++] = v;
                    }
                    if (shortInput)
                        return 0;
                }
                build(lit, lengths, hlit);
                build(dist, lengths + hlit, hdist);
            }
            for (;;)
            {
                int sym = decode(lit);
                if (sym == -1)
                    return 0;
                if (sym < 0)
                    return -1;
                if (sym < 256)
                    put((uint8_t)sym);
                else if (sym == 256)
                    break;
                else
                {
                    sym -= 257;
                    if (sym >= 29)
                        return -1;
                    uint32_t len = kLenBase[sym] + take(kLenExtra[sym]);
                    int d = decode(dist);
                    if (d == -1 || shortInput)
                        return 0;
                    if (d < 0 || d >= 30)
                        return -1;
                    uint32_t back = kDistBase[d] + take(kDistExtra[d]);
                    if (shortInput)
                        return 0;
                    if (back > written)
                        return -1;
                    for (uint32_t i = 0; i < len; i++)
                        put(mem[(out + written - back) & kRamG]);
                }
            }
        }
        count = 0;
        if (pos + 4 > n) // Adler-32, not checked
            return 0;
        pos += 4;
        return 1;
    }
};
} // namespace

//---------------------------------------------------------------- command stream

void Ft812::coprocessorReset()
{
    cmdIn.clear();
    cmdInBase = 0;
    std::fill(std::begin(fontBlock), std::end(fontBlock), 0);
    uint32_t table = get32(kRomFontTable);
    for (int font = 16; font < 32; font++)
        fontBlock[font] = table + (font - 16) * 148;
    fgColor = 0x003870;
    bgColor = 0x002040;
    gradColor = 0xFFFFFF;
    const int32_t identity[6] = { 0x10000, 0, 0, 0, 0x10000, 0 };
    std::copy(identity, identity + 6, matrix);
    inflateEnd = 0;
    coprocessorFault = false;
}

void Ft812::dl(uint32_t w)
{
    uint32_t at = get32(kRegCmdDl) & 0x1FFC;
    put32(kRamDl + at, w);
    put32(kRegCmdDl, (at + 4) & 0x1FFF);
}

void Ft812::coprocessorFeed(uint32_t rd, uint32_t wr)
{
    HostFloat keep; // this runs in the middle of a guest store
    if (coprocessorFault)
        return;
    if (cmdIn.empty())
        cmdInBase = rd;
    for (; rd != wr; rd = (rd + 1) & 0xFFF)
        cmdIn.push_back(mem[kRamCmd + rd]);
    commandWords += ((wr - get32(kRegCmdRead)) & 0xFFF) / 4;
    put32(kRegCmdRead, wr); // the FIFO is free again at once
    size_t used = 0;
    while (int n = coprocessorStep())
    {
        if (n < 0)
        {
            coprocessorFault = true;
            put32(kRegCmdRead, 0xFFF); // the chip reports a fault like this
            cmdIn.clear();
            return;
        }
        cmdIn.erase(cmdIn.begin(), cmdIn.begin() + n);
        cmdInBase = (cmdInBase + n) & 0xFFF;
        used += n;
    }
    (void)used;
}

uint32_t Ft812::fontMetrics(int font) const { return fontBlock[font & 31]; }

int Ft812::textWidth(int font, const std::string& s) const
{
    uint32_t block = fontMetrics(font);
    if (!block)
        return 0;
    int w = 0;
    for (unsigned char ch : s)
        w += mem[(block + (ch & 127)) & 0x3FFFFF];
    return w;
}

void Ft812::drawText(int x, int y, int font, uint32_t options, const std::string& s)
{
    uint32_t block = fontMetrics(font);
    if (!block)
        return;
    int height = (int)get32(block + 140);
    int width = textWidth(font, s);
    if (options & kOptRightX)
        x -= width;
    else if (options & kOptCenterX)
        x -= width / 2;
    if (options & kOptCenterY)
        y -= height / 2;
    // Whole characters in 0..511 go out as VERTEX2II, like on the chip;
    // otherwise the text is moved with VERTEX_TRANSLATE.
    bool inRange = x >= 0 && y >= 0 && x + width < 512 && y < 512;
    dl(begin(kBitmaps));
    int baseX = 0, baseY = 0;
    if (!inRange)
    {
        dl(kSave);
        baseX = x;
        baseY = y;
        dl(0x2B000000u | ((uint32_t)(baseX * 16) & 0x1FFFF));
        dl(0x2C000000u | ((uint32_t)(baseY * 16) & 0x1FFFF));
    }
    int cx = x - baseX;
    for (unsigned char ch : s)
    {
        int w = mem[(block + (ch & 127)) & 0x3FFFFF];
        if (ch != ' ' && cx >= 0 && cx < 512)
            dl(vertex2ii(cx, y - baseY, font, ch & 127));
        cx += w;
    }
    if (!inRange)
        dl(kRestore);
}

void Ft812::fontSetup(int font, uint32_t block, int first)
{
    fontBlock[font & 31] = block;
    uint32_t format = get32(block + 128), stride = get32(block + 132), width = get32(block + 136),
             height = get32(block + 140), data = get32(block + 144);
    dl(0x05000000u | (font & 31)); // BITMAP_HANDLE
    dl(0x01000000u | ((data - (uint32_t)first * stride * height) & 0x3FFFFF));
    dl(0x07000000u | (format & 31) << 19 | (stride & 1023) << 9 | (height & 511));
    dl(0x28000000u | (stride >> 10 & 3) << 2 | (height >> 9 & 3));
    dl(0x08000000u | (width & 511) << 9 | (height & 511));
    dl(0x29000000u | (width >> 9 & 3) << 2 | (height >> 9 & 3));
}

// The colour runs from rgb0 at (x0, y0) to rgb1 at (x1, y1) and stays the same
// across. Drawn as: everything in rgb0, the far side in rgb1, and between the
// two a ramp bitmap from the ROM as the alpha of rgb1.
void Ft812::drawGradient(int x0, int y0, uint32_t rgb0, int x1, int y1, uint32_t rgb1)
{
    double dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
    dl(kSave);
    dl(0x27000000); // VERTEX_FORMAT 0: whole pixels
    dl(0x10000000u | 255);
    dl(colorRgb(rgb0));
    dl(begin(kRects));
    dl(vertex2f(-2048, -2048));
    dl(vertex2f(4095, 4095));
    dl(colorRgb(rgb1));
    if (len2 < 1)
    {
        dl(kRestore);
        return;
    }
    // The far side: beyond the line through (x1, y1) at right angles
    double px = -dy, py = dx, scaleTo = 8192 / std::sqrt(len2);
    int ax = (int)std::lround(x1 + px * scaleTo), ay = (int)std::lround(y1 + py * scaleTo);
    int bx = (int)std::lround(x1 - px * scaleTo), by = (int)std::lround(y1 - py * scaleTo);
    auto clampV = [](int v) { return std::clamp(v, -16383, 16383); };
    int strip = std::abs(dy) >= std::abs(dx) ? (dy > 0 ? kEdgeStripB : kEdgeStripA) : (dx > 0 ? kEdgeStripR : kEdgeStripL);
    dl(begin(strip));
    dl(vertex2f(clampV(ax), clampV(ay)));
    dl(vertex2f(clampV(bx), clampV(by)));
    // The ramp: u = 128 + 255 t in pixels of the 512-byte ROM row
    double k = 255.0 / len2;
    auto fixed = [](double v, int bits) {
        int64_t i = std::llround(v * 256);
        int64_t lim = (1ll << (bits - 1)) - 1;
        return (uint32_t)std::clamp<int64_t>(i, -lim, lim) & ((1u << bits) - 1);
    };
    dl(0x05000000u | 15); // BITMAP_HANDLE 15, as scratch
    dl(0x01000000u | 0x200065);
    dl(0x07000000u | 3u << 19 | (512 & 1023) << 9 | 1); // L8, stride 512, 1 row
    dl(0x28000000u);
    dl(0x08000000u | 1u << 20 | 1u << 18 | (800 & 511) << 9 | (480 & 511)); // bilinear, repeat in y
    dl(0x29000000u | (800 >> 9 & 3) << 2 | (480 >> 9 & 3));
    dl(0x15000000u | fixed(dx * k, 17));
    dl(0x16000000u | fixed(dy * k, 17));
    dl(0x17000000u | fixed(128 - (x0 * dx + y0 * dy) * k, 24));
    dl(0x18000000u);
    dl(0x19000000u | fixed(1, 17));
    dl(0x1A000000u);
    dl(begin(kBitmaps));
    dl(vertex2f(0, 0));
    dl(kEnd);
    dl(kRestore);
}

int Ft812::coprocessorStep()
{
    if (cmdIn.size() < 4)
        return 0;
    auto word = [&](size_t i) {
        uint32_t v;
        memcpy(&v, &cmdIn[i * 4], 4);
        return v;
    };
    auto s16 = [&](size_t i, int half) { return (int)(int16_t)(word(i) >> (half * 16)); };
    auto u16 = [&](size_t i, int half) { return (uint32_t)(uint16_t)(word(i) >> (half * 16)); };
    // Writes a result into the FIFO where parameter word i was.
    auto result = [&](size_t i, uint32_t v) {
        for (int b = 0; b < 4; b++)
            mem[kRamCmd + ((cmdInBase + i * 4 + b) & 0xFFF)] = (uint8_t)(v >> (b * 8));
    };
    uint32_t w = word(0);
    if (w < 0xFFFFFF00)
    {
        dl(w);
        return 4;
    }
    int op = (int)(w & 0xFF);
    int words = parameterWords(op);
    // A string after the fixed parameters, padded to whole words
    auto withString = [&](int fixed, std::string& s) -> int {
        size_t start = 4 + (size_t)fixed * 4;
        if (cmdIn.size() < start)
            return 0;
        for (size_t i = start; i < cmdIn.size(); i++)
            if (!cmdIn[i])
            {
                s.assign((const char*)&cmdIn[start], i - start);
                return (int)((i + 1 + 3) & ~(size_t)3);
            }
        return 0;
    };
    if (words >= 0 && cmdIn.size() < 4 + (size_t)words * 4)
        return 0;
    int used = 4 + std::max(words, 0) * 4;
    bool modelled = true;
    switch (op)
    {
        case 0x00: put32(kRegCmdDl, 0); break; // DLSTART
        case 0x01: mem[kDlSwap] = 2; break;     // SWAP: at the next frame
        case 0x02: break;                       // INTERRUPT
        case 0x09: bgColor = word(1) & 0xFFFFFF; break;
        case 0x0A: fgColor = word(1) & 0xFFFFFF; break;
        case 0x34: gradColor = word(1) & 0xFFFFFF; break;
        case 0x0B: drawGradient(s16(1, 0), s16(1, 1), word(2), s16(3, 0), s16(3, 1), word(4)); break;
        case 0x0C: // TEXT
        {
            std::string s;
            used = withString(2, s);
            if (!used)
                return 0;
            drawText(s16(1, 0), s16(1, 1), s16(2, 0), u16(2, 1), s);
            break;
        }
        case 0x0D: // BUTTON
        {
            std::string s;
            used = withString(3, s);
            if (!used)
                return 0;
            int x = s16(1, 0), y = s16(1, 1), bw = s16(2, 0), bh = s16(2, 1), font = s16(3, 0);
            uint32_t options = u16(3, 1);
            dl(kSave);
            dl(0x27000000);
            dl(colorRgb(fgColor));
            dl(0x0E000000u | (options & kOptFlat ? 16 : 3 * 16)); // LINE_WIDTH for round corners
            dl(begin(kRects));
            int r = options & kOptFlat ? 1 : 3;
            dl(vertex2f(x + r, y + r));
            dl(vertex2f(x + bw - 1 - r, y + bh - 1 - r));
            dl(kRestore);
            drawText(x + bw / 2, y + bh / 2, font, kOptCenterX | kOptCenterY, s);
            break;
        }
        case 0x2E: // NUMBER
        {
            int x = s16(1, 0), y = s16(1, 1), font = s16(2, 0);
            uint32_t options = u16(2, 1);
            int32_t n = (int32_t)word(3);
            char buffer[48];
            bool negative = (options & kOptSigned) && n < 0;
            unsigned long long magnitude = negative ? -(long long)n : (options & kOptSigned) ? (long long)n : (uint32_t)n;
            int digits = (int)(options & 31);
            snprintf(buffer, sizeof(buffer), "%s%0*llu", negative ? "-" : "", digits, magnitude);
            drawText(x, y, font, options, buffer);
            break;
        }
        case 0x18: // MEMCRC
        {
            uint32_t ptr = word(1), num = word(2), crc = 0xFFFFFFFF;
            for (uint32_t i = 0; i < num; i++)
            {
                crc ^= mem[(ptr + i) & 0x3FFFFF];
                for (int k = 0; k < 8; k++)
                    crc = crc >> 1 ^ (0xEDB88320u & (0 - (crc & 1)));
            }
            result(3, ~crc);
            break;
        }
        case 0x19: result(2, get32(word(1))); break; // REGREAD
        case 0x1A: // MEMWRITE
        {
            uint32_t ptr = word(1), num = word(2);
            size_t total = 12 + ((num + 3) & ~3u);
            if (cmdIn.size() < total)
                return 0; // the FIFO is 4 KB, so large writes arrive in parts
            for (uint32_t i = 0; i < num; i++)
            {
                mem[(ptr + i) & 0x3FFFFF] = cmdIn[12 + i];
                afterWrite((ptr + i) & 0x3FFFFF);
            }
            used = (int)total;
            break;
        }
        case 0x1B: // MEMSET
            for (uint32_t i = 0; i < word(3); i++)
                mem[(word(1) + i) & 0x3FFFFF] = (uint8_t)word(2);
            break;
        case 0x1C: // MEMZERO
            for (uint32_t i = 0; i < word(2); i++)
                mem[(word(1) + i) & 0x3FFFFF] = 0;
            break;
        case 0x1D: // MEMCPY
        {
            uint32_t dst = word(1), src = word(2), num = word(3);
            for (uint32_t i = 0; i < num; i++)
                mem[(dst + i) & 0x3FFFFF] = mem[(src + i) & 0x3FFFFF];
            break;
        }
        case 0x1E: // APPEND
            for (uint32_t i = 0; i + 4 <= word(2); i += 4)
                dl(get32(word(1) + i));
            break;
        case 0x22: // INFLATE
        {
            Inflater inf(cmdIn.data() + 8, cmdIn.size() - 8, mem, word(1) & kRamG);
            int r = inf.run();
            if (r == 0)
                return 0;
            if (r < 0)
                return -1;
            inflateEnd = (word(1) + inf.written) & kRamG;
            used = (int)((8 + inf.pos + 3) & ~(size_t)3);
            break;
        }
        case 0x23: result(1, inflateEnd); break; // GETPTR
        case 0x26: // LOADIDENTITY
        {
            const int32_t identity[6] = { 0x10000, 0, 0, 0, 0x10000, 0 };
            std::copy(identity, identity + 6, matrix);
            break;
        }
        case 0x27: // TRANSLATE
            matrix[2] += (int32_t)(((int64_t)matrix[0] * (int32_t)word(1) + (int64_t)matrix[1] * (int32_t)word(2)) >> 16);
            matrix[5] += (int32_t)(((int64_t)matrix[3] * (int32_t)word(1) + (int64_t)matrix[4] * (int32_t)word(2)) >> 16);
            break;
        case 0x28: // SCALE
            for (int i : { 0, 3 })
                matrix[i] = (int32_t)(((int64_t)matrix[i] * (int32_t)word(1)) >> 16);
            for (int i : { 1, 4 })
                matrix[i] = (int32_t)(((int64_t)matrix[i] * (int32_t)word(2)) >> 16);
            break;
        case 0x29: // ROTATE, a in 1/65536 of a turn
        {
            double a = (int32_t)word(1) * (2 * 3.14159265358979323846 / 65536);
            int32_t c = (int32_t)std::lround(std::cos(a) * 65536), s = (int32_t)std::lround(std::sin(a) * 65536);
            int32_t m0 = matrix[0], m1 = matrix[1], m3 = matrix[3], m4 = matrix[4];
            matrix[0] = (int32_t)(((int64_t)m0 * c + (int64_t)m1 * s) >> 16);
            matrix[1] = (int32_t)(((int64_t)-m0 * s + (int64_t)m1 * c) >> 16);
            matrix[3] = (int32_t)(((int64_t)m3 * c + (int64_t)m4 * s) >> 16);
            matrix[4] = (int32_t)(((int64_t)-m3 * s + (int64_t)m4 * c) >> 16);
            break;
        }
        case 0x2A: // SETMATRIX: the bitmap transform maps screen to bitmap, the inverse
        {
            double a = matrix[0] / 65536.0, b = matrix[1] / 65536.0, c = matrix[2] / 65536.0;
            double d = matrix[3] / 65536.0, e = matrix[4] / 65536.0, f = matrix[5] / 65536.0;
            double det = a * e - b * d;
            if (det == 0)
                det = 1;
            double ia = e / det, ib = -b / det, id = -d / det, ie = a / det;
            double ic = -(ia * c + ib * f), iff = -(id * c + ie * f);
            auto fx = [](double v, int bits) {
                int64_t lim = (1ll << (bits - 1)) - 1;
                return (uint32_t)std::clamp<int64_t>(std::llround(v * 256), -lim, lim) & ((1u << bits) - 1);
            };
            dl(0x15000000u | fx(ia, 17));
            dl(0x16000000u | fx(ib, 17));
            dl(0x17000000u | fx(ic, 24));
            dl(0x18000000u | fx(id, 17));
            dl(0x19000000u | fx(ie, 17));
            dl(0x1A000000u | fx(iff, 24));
            break;
        }
        case 0x33: // GETMATRIX
            for (int i = 0; i < 6; i++)
                result(1 + i, (uint32_t)matrix[i]);
            break;
        case 0x2B: fontBlock[word(1) & 31] = word(2) & 0x3FFFFF; break; // SETFONT
        case 0x3B: fontSetup((int)word(1), word(2) & 0x3FFFFF, (int)word(3)); break; // SETFONT2
        case 0x3F: // ROMFONT
            fontSetup((int)word(1), get32(kRomFontTable) + ((word(2) - 16) & 15) * 148, 0);
            break;
        case 0x43: // SETBITMAP
        {
            uint32_t addr = word(1), format = u16(2, 0), bw = u16(2, 1), bh = u16(3, 0);
            static const int kBits[] = { 16, 1, 4, 8, 8, 8, 16, 16, 8, 8, 8, 8, 8, 8, 8, 8, 8, 2 };
            uint32_t stride = format < 18 ? (bw * kBits[format] + 7) / 8 : bw;
            dl(0x01000000u | (addr & 0x3FFFFF));
            dl(0x07000000u | (format & 31) << 19 | (stride & 1023) << 9 | (bh & 511));
            dl(0x28000000u | (stride >> 10 & 3) << 2 | (bh >> 9 & 3));
            dl(0x08000000u | (bw & 511) << 9 | (bh & 511));
            dl(0x29000000u | (bw >> 9 & 3) << 2 | (bh >> 9 & 3));
            break;
        }
        case 0x36: put32(kRegRotate, word(1) & 7); break; // SETROTATE
        case 0x32: // COLDSTART
            fgColor = 0x003870;
            bgColor = 0x002040;
            gradColor = 0xFFFFFF;
            break;
        case 0x17: case 0x38: case 0x3C: break; // STOP, SETBASE, SETSCRATCH
        default:
            modelled = false;
            if (words < 0) // the length is not known, so the stream cannot be followed
            {
                commandCounts[op | 0x100]++;
                return -1;
            }
            break;
    }
    commandCounts[modelled ? op : op | 0x100]++;
    return used;
}
