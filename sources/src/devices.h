// External chips on the Tracker board.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

// A chip on an I2C bus. Return values of start() and write() are the ACK.
struct I2cDevice
{
    virtual ~I2cDevice() = default;
    virtual bool start(bool isRead) = 0;
    virtual bool write(uint8_t value) = 0;
    virtual uint8_t read() = 0;
    virtual void stop() {}
};

// TCA8418 key scanner: one for the buttons, one for the pads.
struct KeyScanner : I2cDevice
{
    uint8_t regs[256] = {};
    uint8_t pointer = 0;
    bool first = true;
    bool rearm = false; // the interrupt has to come back after a pause of 50 us
    std::deque<uint8_t> events;

    bool start(bool) override
    {
        first = true;
        return true;
    }
    bool write(uint8_t v) override
    {
        if (first)
        {
            pointer = v;
            first = false;
            return true;
        }
        uint8_t reg = pointer & 0x7F;
        if (reg == 0x02)
        {
            regs[2] &= ~v; // interrupt flags are cleared by writing 1
            // Events that are still waiting hold the line low or, with INT_CFG
            // set, pull it down again a little later.
            if ((v & 1) && !events.empty())
                regs[1] & 0x10 ? rearm = true : regs[2] |= 1;
        }
        else
            regs[reg] = v;
        if (regs[1] & 0x80)
            pointer++;
        return true;
    }
    uint8_t read() override
    {
        uint8_t reg = pointer & 0x7F;
        uint8_t v = regs[reg];
        if (reg == 0x03)
            v = (v & 0xF0) | (uint8_t)events.size();
        else if (reg == 0x04)
        {
            v = 0;
            if (!events.empty())
            {
                v = events.front();
                events.pop_front();
            }
        }
        return v;
    }
    // Key numbers start at 1, counted along the rows of ten columns.
    void key(uint8_t number, bool pressed)
    {
        if (events.size() < 10)
            events.push_back(number | (pressed ? 0x80 : 0));
        regs[2] |= 1;
    }
    void pauseOver()
    {
        if (rearm && !events.empty())
            regs[2] |= 1;
        rearm = false;
    }
    // Active low, only driven when key events are enabled in CFG.
    bool interruptLine() const { return !((regs[2] & 1) && (regs[1] & 1)); }
};

// IS31FL3731 LED matrix driver behind the pads.
struct LedDriver : I2cDevice
{
    uint8_t banks[16][256] = {};
    uint8_t bank = 0, pointer = 0;
    bool first = true;
    uint64_t writes = 0;

    // PWM value of one LED in the frame on display, 0 when it is off
    uint8_t brightness(int led) const
    {
        const uint8_t* frame = banks[banks[11][1] & 7];
        return (frame[led / 8] >> (led % 8) & 1) ? frame[0x24 + led] : 0;
    }

    bool start(bool) override
    {
        first = true;
        return true;
    }
    bool write(uint8_t v) override
    {
        if (first)
        {
            pointer = v;
            first = false;
        }
        else if (pointer == 0xFD)
            bank = v & 15;
        else
        {
            banks[bank][pointer++] = v;
            writes++;
        }
        return true;
    }
    uint8_t read() override { return banks[bank][pointer++]; }
};

// SGTL5000 audio codec: 16-bit registers at 16-bit addresses.
struct Codec : I2cDevice
{
    uint16_t regs[0x100] = {};
    uint16_t address = 0;
    int phase = 0;
    uint8_t high = 0;
    uint16_t gainKey[3] = {};
    float gainLeft = 0, gainRight = 0;
    uint32_t inputKey = ~0u;
    float inputGain[2] = {}, offset[2] = {};

    // A full-scale signal of the PC stands for 3.12 Vpp at the line jack (full
    // scale of the ADC at 0 dB), but only for 100 mVpp at the microphone jack.
    static constexpr float kMicrophoneLevel = 0.0316f;

    Codec()
    {
        regs[0] = 0xA011;
        regs[0x0A >> 1] = 0x0010; // ADC -> I2S, I2S -> DAC
        regs[0x0E >> 1] = 0x020C; // DAC muted
        regs[0x24 >> 1] = 0x0111; // everything muted
        regs[0x30 >> 1] = 0x7060; // converters off
        regs[0x10 >> 1] = 0x3C3C; // DAC 0 dB
        regs[0x22 >> 1] = 0x1818; // headphones 0 dB
    }
    // Gain between the I2S input and the headphone output
    void gain(float& left, float& right)
    {
        uint16_t key[3] = { regs[0x10 >> 1], regs[0x22 >> 1], regs[0x24 >> 1] };
        if (memcmp(key, gainKey, sizeof(key)))
        {
            memcpy(gainKey, key, sizeof(key));
            auto side = [&](int shift) {
                int dac = key[0] >> shift & 0xFF, phones = key[1] >> shift & 0x7F;
                if (dac >= 0xFC || (key[2] & 0x10)) // muted
                    return 0.0f;
                return std::pow(10.0f, ((0x3C - dac) + (0x18 - phones)) * 0.5f / 20);
            };
            gainLeft = side(0);
            gainRight = side(8);
        }
        left = gainLeft;
        right = gainRight;
    }
    // One frame from the jacks through input selection, amplifier and ADC
    void convert(const int16_t jack[2], int16_t adc[2])
    {
        uint16_t analog = regs[0x24 >> 1], control = regs[0x0E >> 1];
        uint16_t volume = regs[0x20 >> 1], preamp = regs[0x2A >> 1] & 3;
        bool line = analog & 4, on = !(analog & 1) && (regs[0x30 >> 1] & 2);
        uint32_t key = (volume & 0x1FF) | preamp << 9 | line << 11 | on << 12;
        if (key != inputKey)
        {
            inputKey = key;
            for (int side = 0; side < 2; side++)
            {
                float db = (volume >> (side * 4) & 15) * 1.5f - (volume & 0x100 ? 6 : 0);
                if (!line && preamp)
                    db += 10 + 10 * preamp;
                inputGain[side] = on ? std::pow(10.0f, db / 20) * (line ? 1 : kMicrophoneLevel) : 0;
            }
        }
        for (int side = 0; side < 2; side++)
        {
            // There is only one microphone input; it feeds both channels.
            float x = (line ? jack[side] : (jack[0] + jack[1]) * 0.5f) * inputGain[side];
            if (!(control & 1)) // high-pass filter against the DC offset
            {
                if (!(control & 2))
                    offset[side] += (x - offset[side]) * 0.0003f;
                x -= offset[side];
            }
            adc[side] = (int16_t)std::lrint(std::fmin(std::fmax(x, -32768.0f), 32767.0f));
        }
    }
    // The digital switch in the codec; the audio processor passes everything on.
    const int16_t* route(int select, const int16_t* adc, const int16_t* i2s) const
    {
        if (select == 3)
            select = regs[0x0A >> 1] >> 6 & 3;
        return select == 0 ? adc : i2s;
    }
    const int16_t* toI2s(const int16_t* adc, const int16_t* i2s) const { return route(regs[0x0A >> 1] & 3, adc, i2s); }
    const int16_t* toDac(const int16_t* adc, const int16_t* i2s) const { return route(regs[0x0A >> 1] >> 4 & 3, adc, i2s); }

    bool start(bool isRead) override
    {
        phase = isRead ? 2 : 0;
        return true;
    }
    bool write(uint8_t v) override
    {
        switch (phase)
        {
            case 0: high = v; break;
            case 1: address = (high << 8 | v) & 0x1FE; break;
            default:
                if (phase & 1)
                {
                    regs[address >> 1] = high << 8 | v;
                    address = (address + 2) & 0x1FE;
                }
                else
                    high = v;
                break;
        }
        phase++;
        return true;
    }
    uint8_t read() override
    {
        uint16_t v = regs[address >> 1];
        bool low = phase++ & 1;
        if (low)
            address = (address + 2) & 0x1FE;
        return low ? (uint8_t)v : v >> 8;
    }
};

// Si4703 FM radio: no register pointer, reads start at 0x0A, writes at 0x02.
struct FmRadio : I2cDevice
{
    uint16_t regs[16] = {};
    int index = 0;

    FmRadio()
    {
        regs[0] = 0x1242;
        regs[1] = 0x1253;
    }
    bool start(bool isRead) override
    {
        index = isRead ? 0x0A * 2 : 0x02 * 2;
        return true;
    }
    bool write(uint8_t v) override
    {
        int r = (index >> 1) & 15;
        if (r >= 2 && r < 10)
            regs[r] = (index & 1) ? (regs[r] & 0xFF00) | v : (regs[r] & 0xFF) | v << 8;
        index++;
        // Seek and tune finish at once: STC follows the TUNE and SEEK bits.
        bool busy = (regs[3] & 0x8000) || (regs[2] & 0x0100);
        regs[10] = busy ? regs[10] | 0x4000 : regs[10] & ~0x4000;
        regs[11] = (regs[11] & 0xFC00) | (regs[3] & 0x3FF);
        return true;
    }
    uint8_t read() override
    {
        uint16_t v = regs[(index >> 1) & 15];
        return (index++ & 1) ? (uint8_t)v : v >> 8;
    }
};

// FT812 display controller with its 4 MB address space.
struct Ft812
{
    // The panel of the Tracker. The picture has the size the firmware sets in
    // REG_HSIZE / REG_VSIZE (larger only for the extended panel of the CE with
    // "_EP", see soc.h), within these limits.
    static constexpr int kWidth = 800, kHeight = 480, kMaxWidth = 1920, kMaxHeight = 1200;
    static constexpr uint32_t kRamDl = 0x300000, kRegs = 0x302000, kRamCmd = 0x308000;
    static constexpr uint32_t kHsize = kRegs + 0x34, kVsize = kRegs + 0x48;
    static constexpr uint32_t kDlSwap = kRegs + 0x54, kPclk = kRegs + 0x70;

    std::vector<uint8_t> mem = std::vector<uint8_t>(0x400000, 0);
    std::vector<uint32_t> activeList = std::vector<uint32_t>(2048, 0);

    // Bitmap handles keep their setup from one display list to the next.
    struct Bitmap
    {
        uint32_t source = 0, stride = 0, layoutHeight = 0, width = 0, height = 0;
        int format = 0;
        bool bilinear = false, repeatX = false, repeatY = false;
    };
    Bitmap bitmaps[32];

    // Statistics for the diagnostics output
    uint64_t bytesWritten = 0, swaps = 0, commandWords = 0, frames = 0;
    uint64_t unsupported = 0; // display list opcodes that were met but not handled
    uint32_t listWords = 0, listPeak = 0; // of the 2048 in a display list: the active one, the longest so far

    Ft812();
    void reset();
    void put32(uint32_t a, uint32_t v) { memcpy(&mem[a & 0x3FFFFF], &v, 4); }
    int width() const { return std::clamp((int)(get32(kHsize) & 0xFFF), kWidth, kMaxWidth); }
    int height() const { return std::clamp((int)(get32(kVsize) & 0xFFF), kHeight, kMaxHeight); }
    uint32_t get32(uint32_t a) const
    {
        uint32_t v;
        memcpy(&v, &mem[a & 0x3FFFFC], 4);
        return v;
    }

    // SPI side
    void select(bool low)
    {
        if (low && !selected)
            count = 0;
        selected = low;
    }
    uint8_t transfer(uint8_t v);

    // Called once per panel frame
    void frameTick();
    // Draws the active display list as 0x00RRGGBB pixels. With a scale above 1
    // lines and shapes are computed in the higher resolution; fonts and images
    // are bitmaps and get interpolated.
    static int scaled(int length, float scale) { return (int)std::lround(length * scale); }
    void render(std::vector<uint32_t>& pixels, float scale = 1);
    // Takes over what render() needs, so that another thread can do the drawing.
    void copyPicture(const Ft812& from);

    // Coprocessor commands met, by opcode, and those without a model
    std::map<int, uint64_t> commandCounts;
    bool coprocessorFault = false;

  private:
    bool selected = false, writing = false, hostCommand = false;
    int count = 0;
    uint32_t address = 0;
    void afterWrite(uint32_t a);

    // Coprocessor (ft812_cmd.cpp). Bytes taken from the command FIFO wait in
    // cmdIn until a whole command is there; cmdInBase is the FIFO offset of
    // cmdIn[0], so that results can be written back where the host reads them.
    std::vector<uint8_t> cmdIn;
    uint32_t cmdInBase = 0;
    uint32_t fontBlock[32] = {}; // metric blocks of fonts set up by the coprocessor
    uint32_t fgColor = 0x003870, bgColor = 0x002040, gradColor = 0xFFFFFF;
    int32_t matrix[6] = { 0x10000, 0, 0, 0, 0x10000, 0 }; // 16.16, for CMD_SETMATRIX
    uint32_t inflateEnd = 0;                             // for CMD_GETPTR
    void coprocessorReset();
    void coprocessorFeed(uint32_t rd, uint32_t wr);
    int coprocessorStep(); // bytes used by the next command, 0 when it is not complete
    void dl(uint32_t w);
    uint32_t fontMetrics(int font) const;
    int textWidth(int font, const std::string& s) const;
    void drawText(int x, int y, int font, uint32_t options, const std::string& s);
    void drawGradient(int x0, int y0, uint32_t rgb0, int x1, int y1, uint32_t rgb1);
    void fontSetup(int font, uint32_t block, int first);
    void swapLists();
    void loadRomFonts();
};