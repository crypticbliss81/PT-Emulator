// MK66FX1M0 peripherals. Register addresses follow the K66 reference manual.
#include "soc.h"
#include "cardfs.h"
#include "firmware_rules.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <cstdio>
#include <ctime>
#include <fstream>

namespace
{
constexpr int kIrqI2c0 = 24, kIrqI2c2 = 74, kIrqPit0 = 48, kIrqPortA = 59, kIrqUart4 = 66;
constexpr int kPortC = 2, kPortD = 3;
// 1056 x 525 clocks at 30 MHz, in core clock cycles
constexpr uint64_t kFrameCycles = 3326400;
constexpr int kDmaSourceI2sRx = 12, kDmaSourceI2sTx = 13, kDmaSourceSpi2Rx = 38, kDmaSourceSpi2Tx = 39;

uint32_t merge(uint32_t old, uint32_t addr, uint32_t v, int size)
{
    if (size == 4)
        return v;
    uint32_t shift = (addr & 3) * 8, mask = ((1u << (size * 8)) - 1) << shift;
    return (old & ~mask) | ((v << shift) & mask);
}
uint32_t part(uint32_t v, uint32_t addr, int size)
{
    return size == 4 ? v : (v >> ((addr & 3) * 8)) & ((1u << (size * 8)) - 1);
}
} // namespace

//---------------------------------------------------------------- setup

Soc::Soc()
{
    cpu.io = this;
    i2c[0].irq = kIrqI2c0;
    i2c[1].irq = kIrqI2c2;
    i2c[1].bus = 1;
    for (int i = 0; i < 5; i++)
        pinLevel[i] = ~0u;
    std::fill(std::begin(eventTime), std::end(eventTime), Cpu::kNever);
}

bool Soc::loadFirmware(const std::string& path, std::string& error)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
    {
        error = "cannot open " + path;
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return loadFirmwareText(text, path, error);
}

bool Soc::loadFirmwareText(const std::string& text, const std::string& path, std::string& error)
{
    std::istringstream in(text);
    std::vector<uint8_t> image(Cpu::kFlashSize, 0xFF);
    std::string line;
    uint32_t base = 0;
    size_t bytes = 0;
    int lineNo = 0;
    auto bad = [&](const char* why) {
        error = path + ":" + std::to_string(lineNo) + ": " + why;
        return false;
    };
    while (std::getline(in, line))
    {
        lineNo++;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty())
            continue;
        if (line[0] != ':' || line.size() < 11 || !(line.size() & 1))
            return bad("not an Intel HEX record");
        std::vector<uint8_t> rec;
        uint8_t sum = 0;
        for (size_t i = 1; i + 1 < line.size(); i += 2)
        {
            char* end;
            char digits[3] = { line[i], line[i + 1], 0 };
            uint8_t b = (uint8_t)strtoul(digits, &end, 16);
            if (end != digits + 2)
                return bad("bad hex digit");
            rec.push_back(b);
            sum += b;
        }
        if (sum != 0)
            return bad("checksum mismatch");
        if (rec.size() != rec[0] + 5u)
            return bad("wrong record length");
        uint32_t offset = rec[1] << 8 | rec[2];
        switch (rec[3])
        {
            case 0:
                for (int i = 0; i < rec[0]; i++)
                {
                    uint32_t a = base + offset + i;
                    if (a >= Cpu::kFlashSize)
                        return bad("address outside of the 1 MB flash: not an Original Tracker image?");
                    image[a] = rec[4 + i];
                    bytes++;
                }
                break;
            case 1: in.setstate(std::ios::eofbit); break;
            case 2: base = (uint32_t)(rec[4] << 8 | rec[5]) << 4; break;
            case 4: base = (uint32_t)(rec[4] << 8 | rec[5]) << 16; break;
            default: break;
        }
        if (rec[3] == 1)
            break;
    }
    if (!bytes)
        return bad("no data");
    std::copy(image.begin(), image.end(), cpu.flash.begin());
    cpu.invalidateCode(0, Cpu::kFlashSize);
    return true;
}

//---------------------------------------------------------------- bootloader chip

void Soc::pressBootloaderButton()
{
    runBootloader(true);
}

void Soc::runBootloader(bool button)
{
    bootloaderRequested = false;
    bootloaderMessage.clear();
    std::string error, name;
    std::vector<uint8_t> data;
    // The file the firmware chose; the button falls back to any update file.
    if (readCardFile(card, "/Firmware/_fwinfo", data, error))
    {
        for (uint8_t c : data)
        {
            if (!c || c == '\r' || c == '\n' || name.size() >= 31) // the chip reads 32 bytes
                break;
            name += (char)c;
        }
    }
    else if (!button)
        bootloaderMessage = "the bootloader found no /Firmware/_fwinfo: " + error;
    std::vector<CardEntry> files;
    bool listed = listCardFolder(card, "/Firmware", files, error);
    if (button && listed)
    {
        bool known = false;
        for (const CardEntry& e : files)
            known |= !e.folder && e.name == name;
        if (!known)
        {
            name.clear();
            for (const CardEntry& e : files)
            {
                if (!e.folder && isWritableFirmwareName(e.name))
                {
                    name = e.name;
                    break;
                }
            }
        }
    }
    std::string image;
    if (!name.empty())
    {
        if (readCardFile(card, "/Firmware/" + name, data, error))
        {
            image.assign(data.begin(), data.end());
            if (loadFirmwareText(image, name, error))
            {
                flashed.push_back({ name, image });
                fprintf(stderr, "[bootloader] flashed /Firmware/%s (%zu bytes)\n", name.c_str(), image.size());
                if (onFlashed)
                    onFlashed();
            }
            else
                bootloaderMessage = "the bootloader did not flash " + name + ": " + error;
        }
        else
            bootloaderMessage = "the bootloader cannot read " + name + ": " + error;
    }
    else if (bootloaderMessage.empty())
        bootloaderMessage = "the bootloader found no firmware in /Firmware";
    if (!bootloaderMessage.empty())
        fprintf(stderr, "[bootloader] %s; the old firmware starts again\n", bootloaderMessage.c_str());
    fflush(stderr);
    // Afterwards the chip lets the processor start from the beginning.
    resetRequested = false;
    reset();
    cpu.stopRequested = false;
}

void Soc::reset()
{
    bool software = resetRequested;
    resetRequested = false;
    std::fill(regs.begin(), regs.end(), 0);
    std::fill(std::begin(eventTime), std::end(eventTime), Cpu::kNever);
    cpu.nextEvent = Cpu::kNever;
    for (int i = 0; i < 5; i++)
        gpioOut[i] = gpioDir[i] = portFlags[i] = 0;
    for (auto& b : i2c)
    {
        int irq = b.irq, bus = b.bus;
        b = I2c{};
        b.irq = irq;
        b.bus = bus;
    }
    spiSr = 0x42000000;
    spiRx.clear();
    spiEoqPending = false;
    dmaErq = dmaInt = dmaErr = 0;
    i2sTx = 0;
    uart = {};
    uartIncoming.clear();
    usb = UsbBus{};
    setRaw(0x40064000, 0x04, 1);                    // MCG_C1: internal reference
    setRaw(0x4007F000, software ? 0x00 : 0x82, 1);  // RCM_SRS0: power-on
    setRaw(0x4007F001, software ? 0x04 : 0x00, 1);  // RCM_SRS1: software reset
    setRaw(0x40048024, 0x0001D0F0 | 0x60000000, 4); // SIM_SDID: K66
    // SIM_UIDH..UIDL: zero like before, or the mark of the extended panel
    setRaw(0x40048054, extendedHeight ? 0x5054454D : 0, 4); // "PTEM"
    setRaw(0x40048058, extendedHeight ? 0x554C4154 : 0, 4); // "ULAT"
    setRaw(0x4004805C, extendedHeight ? 0x4F520001 : 0, 4); // "OR", version 1
    setRaw(0x40048060, extendedHeight, 4);
    sdReset();
    card.powerUp();
    display.reset();
    cpu.reset();
    schedule(kEvFrame, kFrameCycles);
}

void Soc::run(uint64_t cycles)
{
    uint64_t end = cpu.cycles + cycles;
    while (cpu.cycles < end)
    {
        cpu.run(end);
        bool halted = cpu.debugStop != Cpu::DebugStop::kNone;
        if (bootloaderRequested)
            runBootloader(false);
        else if (resetRequested)
        {
            fprintf(stderr, "[soc] software reset at cycle %llu\n", (unsigned long long)cpu.cycles);
            reset();
        }
        else if (cpu.stopRequested)
            break;
        if (halted) // the debugger stops here, also right after a reset
            break;
    }
}

//---------------------------------------------------------------- events

void Soc::refreshNextEvent()
{
    cpu.nextEvent = *std::min_element(std::begin(eventTime), std::end(eventTime));
    cpu.requestAttention();
}
void Soc::schedule(Event e, uint64_t delay)
{
    eventTime[e] = cpu.cycles + std::max<uint64_t>(delay, 1);
    refreshNextEvent();
}
void Soc::cancel(Event e)
{
    eventTime[e] = Cpu::kNever;
    refreshNextEvent();
}

void Soc::runEvents()
{
    for (int e = 0; e < kEventCount; e++)
    {
        if (eventTime[e] > cpu.cycles)
            continue;
        uint64_t due = eventTime[e];
        eventTime[e] = Cpu::kNever;
        switch (e)
        {
            case kEvI2c0: i2cDone(i2c[0]); break;
            case kEvI2c2: i2cDone(i2c[1]); break;
            case kEvSpi2:
                spiSr |= 0x80000000; // TCF
                if (spiEoqPending)
                    spiSr |= 0x10000000; // EOQF
                spiEoqPending = false;
                spiDmaPump();
                break;
            case kEvAudio:
                eventTime[e] = due + 4080; // 44117.6 Hz at 180 MHz
                audioFrame();
                break;
            case kEvFrame:
                eventTime[e] = due + kFrameCycles;
                display.frameTick();
                break;
            case kEvKeyPause:
                buttons.pauseOver();
                pads.pauseOver();
                updateKeyLines();
                break;
            case kEvUsb: usbHostStep(); break;
            case kEvUsbFrame: usbFrame(); break;
            case kEvSdCommand: sdCommandDone(); break;
            case kEvSdData: sdDataDone(); break;
            case kEvUartTx:
                countActivity(kIcUart, 10, uartByteTime()); // start bit, 8 data bits, stop bit
                if (midiSink)
                    midiSink(uart.shift);
                uart.sending = uart.holdFull;
                if (uart.holdFull)
                {
                    uart.shift = uart.hold;
                    uart.holdFull = false;
                    eventTime[e] = due + uartByteTime();
                }
                uartUpdateIrq();
                break;
            case kEvUartRx:
                countActivity(kIcUart, 10, uartByteTime());
                // A byte is lost when the receiver is off or still full.
                if ((regs[0xEA003] & 4) && !uart.receivedFull)
                {
                    uart.received = uartIncoming.front();
                    uart.receivedFull = true;
                }
                uartIncoming.pop_front();
                if (!uartIncoming.empty())
                    eventTime[e] = due + uartByteTime();
                uartUpdateIrq();
                break;
            default:
            {
                int ch = e - kEvPit0;
                pitExpired[ch]++;
                uint32_t base = 0x40037100 + ch * 16;
                pitClocks[ch] += (uint64_t)raw(base, 4) + 1;
                setRaw(base + 12, 1, 4);
                uint64_t period = ((uint64_t)raw(base, 4) + 1) * busDivider();
                pitStart[ch] = due;
                eventTime[e] = due + period;
                if (raw(base + 8, 4) & 2)
                    cpu.setIrqLevel(kIrqPit0 + ch, true);
                break;
            }
        }
    }
    cpu.nextEvent = *std::min_element(std::begin(eventTime), std::end(eventTime));
}

//---------------------------------------------------------------- register storage

uint32_t Soc::raw(uint32_t addr, int size) const
{
    uint32_t v = 0;
    memcpy(&v, &regs[addr & 0xFFFFF], size);
    return v;
}
void Soc::setRaw(uint32_t addr, uint32_t v, int size)
{
    memcpy(&regs[addr & 0xFFFFF], &v, size);
}
void Soc::noteUnknown(uint32_t addr, bool isWrite, uint32_t value)
{
    if (peeking)
        return;
    Access& a = unknown[addr];
    if (!a.reads && !a.writes)
        a.pc = cpu.r[15] - 4;
    (isWrite ? a.writes : a.reads)++;
    a.lastValue = value;
}
std::string Soc::unknownReport() const
{
    std::string out;
    char line[128];
    for (auto& [addr, a] : unknown)
    {
        snprintf(line, sizeof(line), "  %08X  reads %-8llu writes %-8llu last %08X  first pc %08X\n", addr,
                 (unsigned long long)a.reads, (unsigned long long)a.writes, a.lastValue, a.pc);
        out += line;
    }
    return out;
}

//---------------------------------------------------------------- GPIO

uint32_t Soc::pinState(int port) const
{
    return (gpioOut[port] & gpioDir[port]) | (pinLevel[port] & ~gpioDir[port]);
}
void Soc::updatePortIrq(int port) { cpu.setIrqLevel(kIrqPortA + port, portFlags[port] != 0); }

void Soc::gpioChanged(int port, uint32_t before)
{
    uint32_t now = pinState(port), changed = now ^ before;
    if (port == kPortD && (changed & (1u << 15)))
        display.select(!(now >> 15 & 1));
    if (port == 0 && (changed & 2) && !(now & 2) && (gpioDir[0] & 2)) // PTA1 driven low: bootloader
    {
        bootloaderRequested = true;
        cpu.stopRequested = true;
        cpu.requestAttention();
    }
    for (int i = 0; i < 32; i++)
    {
        uint32_t irqc = (raw(0x40049000 + port * 0x1000 + i * 4, 4) >> 16) & 15;
        if (irqc < 8)
            continue;
        bool high = now >> i & 1, edge = changed >> i & 1;
        bool hit = irqc == 8 ? !high : irqc == 12 ? high : irqc == 9 ? edge && high
                   : irqc == 10 ? edge && !high : irqc == 11 ? edge : false;
        if (hit)
            portFlags[port] |= 1u << i;
    }
    updatePortIrq(port);
}
void Soc::setPin(int port, int bit, bool high)
{
    uint32_t before = pinState(port);
    pinLevel[port] = high ? pinLevel[port] | (1u << bit) : pinLevel[port] & ~(1u << bit);
    gpioChanged(port, before);
}
void Soc::updateKeyLines()
{
    if (buttons.interruptLine() != (bool)(pinLevel[kPortD] >> 1 & 1))
        setPin(kPortD, 1, buttons.interruptLine());
    if (pads.interruptLine() != (bool)(pinLevel[kPortC] >> 11 & 1))
        setPin(kPortC, 11, pads.interruptLine());
    if ((buttons.rearm || pads.rearm) && eventTime[kEvKeyPause] == Cpu::kNever)
        schedule(kEvKeyPause, 9000); // 50 us
}
void Soc::buttonKey(uint8_t number, bool pressed)
{
    buttons.key(number, pressed);
    updateKeyLines();
}
void Soc::padKey(uint8_t number, bool pressed)
{
    pads.key(number, pressed);
    updateKeyLines();
}

//---------------------------------------------------------------- I2C

I2cDevice* Soc::findDevice(int bus, uint8_t address)
{
    if (bus == 0)
    {
        switch (address)
        {
            case 0x34: return &buttons;
            case 0x0A: return &codec;
            case 0x10: return &radio;
            default: return nullptr;
        }
    }
    switch (address)
    {
        case 0x34: return &pads;
        case 0x74: return &leds;
        default: return nullptr;
    }
}

uint64_t Soc::i2cByteTime(const I2c& b) const
{
    static const uint16_t kScl[64] = { 20,  22,  24,  26,  28,  30,  34,  40,   28,   32,   36,   40,   44,
                                       48,  56,  68,  48,  56,  64,  72,  80,   88,   104,  128,  80,   96,
                                       112, 128, 144, 160, 192, 240, 160, 192,  224,  256,  288,  320,  384,
                                       480, 320, 384, 448, 512, 576, 640, 768,  960,  640,  768,  896,  1024,
                                       1152, 1280, 1536, 1920, 1280, 1536, 1792, 2048, 2304, 2560, 3072, 3840 };
    return 9ull * kScl[b.f & 63] * (1u << std::min(b.f >> 6, 2)) * busDivider();
}

uint32_t Soc::i2cRead(I2c& b, uint32_t off)
{
    switch (off)
    {
        case 0: return b.a1;
        case 1: return b.f;
        case 2: return b.c1 & ~0x04;
        case 3: return b.s;
        case 4:
        {
            uint8_t v = b.d;
            // Reading the data register in receive mode clocks in the next byte.
            if ((b.c1 & 0x30) == 0x20)
            {
                b.receiving = true;
                b.s &= ~0x80;
                schedule(b.bus ? kEvI2c2 : kEvI2c0, i2cByteTime(b));
            }
            return v;
        }
        case 5: return b.c2;
        case 6: return b.flt;
        default: return 0;
    }
}

void Soc::i2cWrite(I2c& b, uint32_t off, uint8_t v)
{
    switch (off)
    {
        case 0: b.a1 = v; break;
        case 1: b.f = v; break;
        case 2:
        {
            uint8_t old = b.c1;
            b.c1 = v & ~0x04;
            if (!(old & 0x20) && (v & 0x20))
            {
                b.s |= 0x20;
                b.addressPhase = true;
            }
            else if ((old & 0x20) && !(v & 0x20))
            {
                b.s &= ~0x20;
                if (b.device)
                    b.device->stop();
                b.device = nullptr;
            }
            if (v & 0x04)
                b.addressPhase = true;
            cpu.setIrqLevel(b.irq, (b.s & 0x02) && (b.c1 & 0x40));
            break;
        }
        case 3:
            b.s &= ~(v & 0x12); // IICIF and ARBL are cleared by writing 1
            cpu.setIrqLevel(b.irq, (b.s & 0x02) && (b.c1 & 0x40));
            break;
        case 4:
            b.d = v;
            if ((b.c1 & 0x30) != 0x30)
                break;
            b.receiving = false;
            b.s &= ~0x80;
            if (b.addressPhase)
            {
                b.addressPhase = false;
                b.device = findDevice(b.bus, v >> 1);
                b.pendingAck = b.device && b.device->start(v & 1);
            }
            else
                b.pendingAck = b.device && b.device->write(v);
            schedule(b.bus ? kEvI2c2 : kEvI2c0, i2cByteTime(b));
            break;
        case 5: b.c2 = v; break;
        case 6: b.flt = v & ~0x50; break;
        default: break;
    }
}

void Soc::i2cDone(I2c& b)
{
    countActivity(b.bus ? kIcI2c2 : kIcI2c0, 9, i2cByteTime(b)); // 8 bits and the ACK
    if (b.device)
        countActivity(b.device == &buttons ? kIcButtons : b.device == &pads ? kIcPads : b.device == &leds ? kIcLeds
                      : b.device == &codec ? kIcCodec : kIcRadio, 9, i2cByteTime(b));
    if (b.receiving)
    {
        b.d = b.device ? b.device->read() : 0xFF;
        b.receiving = false;
    }
    else
        b.s = b.pendingAck ? b.s & ~0x01 : b.s | 0x01;
    b.s |= 0x82; // TCF, IICIF
    if (b.c1 & 0x40)
        cpu.setIrqLevel(b.irq, true);
    updateKeyLines();
}

//---------------------------------------------------------------- DMA

void Soc::updateDmaIrq()
{
    for (int i = 0; i < 16; i++)
        cpu.setIrqLevel(i, (dmaInt >> i & 1) || (dmaInt >> (i + 16) & 1));
}

void Soc::dmaRequest(int ch)
{
    uint8_t* t = tcd(ch);
    auto u16 = [&](int o) { uint16_t v; memcpy(&v, t + o, 2); return v; };
    auto u32 = [&](int o) { uint32_t v; memcpy(&v, t + o, 4); return v; };
    auto put16 = [&](int o, uint16_t v) { memcpy(t + o, &v, 2); };
    auto put32 = [&](int o, uint32_t v) { memcpy(t + o, &v, 4); };

    uint32_t src = u32(0), dst = u32(16);
    int16_t soff = (int16_t)u16(4), doff = (int16_t)u16(20);
    uint16_t attr = u16(6), csr = u16(28);
    int ssize = 1 << ((attr >> 8) & 7), dsize = 1 << (attr & 7);
    uint32_t smod = attr >> 11, dmod = (attr >> 3) & 31;
    uint32_t nbytes = u32(8);
    dmaRequests[ch]++;
    bool minorOffset = raw(0x40008000, 4) & 0x80;
    int32_t mloff = 0;
    bool smloe = false, dmloe = false;
    if (minorOffset)
    {
        smloe = nbytes >> 31;
        dmloe = nbytes >> 30 & 1;
        if (smloe || dmloe)
        {
            mloff = (int32_t)(nbytes << 2) >> 12;
            nbytes &= 0x3FF;
        }
        else
            nbytes &= 0x3FFFFFFF;
    }
    auto step = [](uint32_t a, int32_t off, uint32_t mod) {
        if (!mod)
            return a + off;
        uint32_t mask = (1u << mod) - 1;
        return (a & ~mask) | ((a + off) & mask);
    };
    dmaBytes[ch] += nbytes;
    // Bus cycles taken by the DMA engine do not stall the core here.
    uint64_t savedCycles = cpu.cycles;
    Cpu::DmaScope scope(cpu);
    int unit = std::min({ std::max(ssize, dsize), 4 });
    int sunit = std::min(ssize, 4), dunit = std::min(dsize, 4);
    // Estimated for the debugger: 7 clocks to start and end a request, 1 for an
    // access to the memory on the chip, 3 for one through a bridge or to the SDRAM.
    auto accessClocks = [&](uint32_t a, int size) {
        return (uint64_t)(nbytes + size - 1) / size * (a < 0x40000000 ? 1 : 3);
    };
    uint64_t clocks = 7 + accessClocks(src, sunit) + accessClocks(dst, dunit);
    countActivity(kIcDma, clocks, clocks);
    for (uint32_t done = 0; done < nbytes; done += unit)
    {
        uint32_t v = 0;
        for (int i = 0; i < unit; i += sunit)
        {
            uint32_t part = sunit == 1 ? cpu.read<uint8_t>(src) : sunit == 2 ? cpu.read<uint16_t>(src)
                                                                            : cpu.read<uint32_t>(src);
            v |= part << (i * 8);
            src = step(src, ssize > 4 ? 4 : soff, smod);
        }
        for (int i = 0; i < unit; i += dunit)
        {
            if (dunit == 1)
                cpu.write<uint8_t>(dst, v >> (i * 8));
            else if (dunit == 2)
                cpu.write<uint16_t>(dst, v >> (i * 8));
            else
                cpu.write<uint32_t>(dst, v);
            dst = step(dst, dsize > 4 ? 4 : doff, dmod);
        }
    }
    cpu.cycles = savedCycles;
    if (smloe)
        src += mloff;
    if (dmloe)
        dst += mloff;

    uint16_t citer = u16(22);
    bool link = citer & 0x8000;
    uint16_t mask = link ? 0x1FF : 0x7FFF;
    uint16_t left = (citer & mask) - 1;
    int linkTo = -1;
    if (left == 0)
    {
        src += u32(12);
        csr = (csr & ~0x40) | 0x80; // DONE
        if (csr & 2)
            dmaInt |= 1u << ch;
        if (csr & 8)
            dmaErq &= ~(1u << ch);
        if (csr & 0x10) // scatter/gather
        {
            uint32_t next = u32(24);
            if (uint8_t* p = cpu.hostPointer(next, 32))
                memcpy(t, p, 32);
        }
        else
        {
            dst += u32(24);
            put32(0, src);
            put32(16, dst);
            put16(22, u16(30));
            put16(28, csr);
        }
        if (csr & 0x20)
            linkTo = (csr >> 8) & 31;
    }
    else
    {
        put32(0, src);
        put32(16, dst);
        put16(22, (citer & ~mask) | left);
        if ((csr & 4) && left == (u16(30) & mask) / 2)
            dmaInt |= 1u << ch;
        if (link)
            linkTo = (citer >> 9) & 31;
    }
    updateDmaIrq();
    if (linkTo >= 0 && linkTo != ch)
        dmaRequest(linkTo);
}

void Soc::dmaRequestSource(int source)
{
    for (int ch = 0; ch < 32; ch++)
    {
        uint8_t cfg = regs[0x21000 + ch];
        if ((cfg & 0x80) && (cfg & 63) == source && (dmaErq >> ch & 1))
            dmaRequest(ch);
    }
}

// SPI2 asks the DMA engine for data while RSER routes TFFF or RFDF to DMA.
// The TX FIFO is modelled as one slot: the next byte is requested when the
// previous one has been shifted out, so DMA transfers keep the real bit rate.
void Soc::spiDmaPump()
{
    uint32_t rser = raw(0x400AC030, 4);
    if ((rser & 0x00030000) == 0x00030000)
        for (size_t before = spiRx.size(); before; before = spiRx.size())
        {
            dmaRequestSource(kDmaSourceSpi2Rx);
            if (spiRx.size() >= before)
                break; // no channel took the data
        }
    if ((rser & 0x03000000) == 0x03000000 && eventTime[kEvSpi2] == Cpu::kNever)
        dmaRequestSource(kDmaSourceSpi2Tx);
}

//---------------------------------------------------------------- audio

void Soc::audioFrame()
{
    uint32_t tcsr = raw(0x4002F000, 4), rcsr = raw(0x4002F080, 4);
    int16_t jack[2] = {}, adc[2];
    if (audioSource)
        audioSource(jack[0], jack[1]);
    if (!(pinState(4) >> 26 & 1) && (codec.regs[0x24 >> 1] & 4))
        jack[0] = jack[1] = 0; // PTE26 low: the line input is wired to the radio
    codec.convert(jack, adc);
    if ((tcsr & 0x80000000) && (tcsr & 1))
    {
        countActivity(kIcI2s, 64, 4080); // two slots of 32 bits
        txIndex = 0;
        dmaRequestSource(kDmaSourceI2sTx);
        dmaRequestSource(kDmaSourceI2sTx);
        if (audioSink)
        {
            const int16_t* heard = codec.toDac(adc, txSlot);
            audioSink(heard[0], heard[1]);
        }
        audioFrames++;
    }
    if ((rcsr & 0x80000000) && (rcsr & 1))
    {
        memcpy(rxSlot, codec.toI2s(adc, txSlot), sizeof(rxSlot));
        rxIndex = 0;
        dmaRequestSource(kDmaSourceI2sRx);
        dmaRequestSource(kDmaSourceI2sRx);
    }
}

//---------------------------------------------------------------- PIT, CRC

void Soc::pitArm(int ch)
{
    uint32_t base = 0x40037100 + ch * 16;
    if (!(raw(base + 8, 4) & 1) || (raw(0x40037000, 4) & 2))
    {
        cancel((Event)(kEvPit0 + ch));
        return;
    }
    pitStart[ch] = cpu.cycles;
    schedule((Event)(kEvPit0 + ch), ((uint64_t)raw(base, 4) + 1) * busDivider());
}

//---------------------------------------------------------------- MIDI UART

uint64_t Soc::uartByteTime() const
{
    // Baud rate divisor in 1/32 steps; 16 samples per bit, 10 bits per byte
    uint32_t divisor = (regs[0xEA000] & 0x1F) << 13 | regs[0xEA001] << 5 | (regs[0xEA00A] & 0x1F);
    return std::max<uint64_t>(divisor, 32) * 5 * busDivider();
}
void Soc::uartUpdateIrq()
{
    uint8_t c2 = regs[0xEA003];
    cpu.setIrqLevel(kIrqUart4, ((c2 & 0x20) && uart.receivedFull) || ((c2 & 0x80) && !uart.holdFull) ||
                                   ((c2 & 0x40) && !uart.sending));
}
uint32_t Soc::uartRead(uint32_t off)
{
    switch (off)
    {
        case 4: // S1: TDRE, TC, RDRF
            return (uart.holdFull ? 0 : 0x80) | (uart.sending ? 0 : 0x40) | (uart.receivedFull ? 0x20 : 0);
        case 7:
            uart.receivedFull = false;
            uartUpdateIrq();
            return uart.received;
        case 0x12: return 0xC0; // SFIFO: both empty
        default: return regs[0xEA000 + off];
    }
}
void Soc::uartWrite(uint32_t off, uint8_t v)
{
    if (off == 7)
    {
        if (!(regs[0xEA003] & 8))
            return; // transmitter off
        if (uart.sending)
        {
            uart.hold = v;
            uart.holdFull = true;
        }
        else
        {
            uart.shift = v;
            uart.sending = true;
            schedule(kEvUartTx, uartByteTime());
        }
    }
    else
        regs[0xEA000 + off] = v;
    uartUpdateIrq();
}
void Soc::midiInput(const uint8_t* bytes, size_t count)
{
    bool idle = uartIncoming.empty();
    uartIncoming.insert(uartIncoming.end(), bytes, bytes + count);
    if (idle && count)
        schedule(kEvUartRx, uartByteTime());
}

static uint32_t transpose(uint32_t v, int mode)
{
    auto bitsInBytes = [](uint32_t x) {
        x = ((x >> 4) & 0x0F0F0F0F) | ((x & 0x0F0F0F0F) << 4);
        x = ((x >> 2) & 0x33333333) | ((x & 0x33333333) << 2);
        return ((x >> 1) & 0x55555555) | ((x & 0x55555555) << 1);
    };
    switch (mode)
    {
        case 1: return bitsInBytes(v);
        case 2: return __builtin_bswap32(bitsInBytes(v));
        case 3: return __builtin_bswap32(v);
        default: return v;
    }
}

void Soc::crcFeed(uint32_t v, int size)
{
    countActivity(kIcCrc, 0, 0);
    uint32_t ctrl = raw(0x40032008, 4), poly = raw(0x40032004, 4);
    if (ctrl & (1u << 25)) // seed
    {
        crcValue = v;
        return;
    }
    v = transpose(v, ctrl >> 30);
    if (size < 4 && (ctrl >> 30) >= 2)
        v >>= 32 - size * 8;
    bool wide = ctrl & (1u << 24);
    int width = wide ? 32 : 16;
    uint32_t top = 1u << (width - 1), mask = wide ? ~0u : 0xFFFF;
    for (int i = size * 8 - 1; i >= 0; i--)
    {
        bool bit = ((v >> i) & 1) ^ ((crcValue & top) != 0);
        crcValue = (crcValue << 1) & mask;
        if (bit)
            crcValue ^= poly & mask;
    }
}

//---------------------------------------------------------------- register reads

uint32_t Soc::ioRead(uint32_t a, int size)
{
    if (a >= 0x14000000 && a < 0x14001000) // FlexRAM as EEPROM
    {
        uint32_t v = 0;
        memcpy(&v, &eeprom[a & 0xFFF], std::min<size_t>(size, 0x1000 - (a & 0xFFF)));
        return v;
    }
    if ((a >> 20) == 0x400)
    {
        uint32_t off = a & 0xFFF;
        switch (a >> 12)
        {
            case 0x40008:
                switch (off & ~3u)
                {
                    case 0x0C: return part(dmaErq, a, size);
                    case 0x24: return part(dmaInt, a, size);
                    case 0x2C: return part(dmaErr, a, size);
                    default: return raw(a, size);
                }
            case 0x40009:
            case 0x4000C: // FlexBus
            case 0x4000D: // MPU
            case 0x4000F: // SDRAM controller
            case 0x4001F: // flash memory controller
            case 0x40021: // DMAMUX
            case 0x40047: // SIM
            case 0x40048: return raw(a, size);
            case 0x40020: return ftfl[off & 15];
            case 0x4002F:
                if ((off & ~3u) == 0x00 || (off & ~3u) == 0x80)
                    return part(raw(a & ~3u, 4) | 0x00010000, a, size); // FIFO request flag
                if ((off & ~3u) == 0xA0)
                {
                    // The sample sits in the upper half of the 32-bit slot.
                    uint32_t v = (uint32_t)(uint16_t)rxSlot[rxIndex & 1] << 16;
                    rxIndex++;
                    return part(v, a, size);
                }
                return raw(a, size);
            case 0x400B1: return part(sdRead(off & ~3u), a, size);
            case 0x40032:
                if (off < 4)
                {
                    uint32_t ctrl = raw(0x40032008, 4);
                    uint32_t v = transpose(crcValue, (ctrl >> 28) & 3);
                    if (!(ctrl & (1u << 24)) && ((ctrl >> 28) & 3) >= 2)
                        v >>= 16;
                    if (ctrl & (1u << 26))
                        v ^= (ctrl & (1u << 24)) ? ~0u : 0xFFFF;
                    return part(v, a, size);
                }
                return raw(a, size);
            case 0x40037:
                if (off >= 0x100 && off < 0x140 && (off & 15) == 4) // four channels
                {
                    int ch = (off - 0x100) >> 4;
                    uint64_t gone = (cpu.cycles - pitStart[ch]) / busDivider();
                    // The next period may have begun within the running instruction.
                    return raw(a - 4, 4) - (uint32_t)(gone % ((uint64_t)raw(a - 4, 4) + 1));
                }
                return raw(a, size);
            case 0x4003D:
                if (off == 0)
                    return (uint32_t)time(nullptr);
                if (off == 0x14)
                    return 0x10; // time counter runs, no invalid flag
                return raw(a, size);
            case 0x4003E: return raw(a, size);
            case 0x400B8: // FTM2, alias used by the K66
            case 0x4003A:
                if (off == 4)
                    return encoderCount;
                return raw(a, size);
            case 0x40049:
            case 0x4004A:
            case 0x4004B:
            case 0x4004C:
            case 0x4004D:
                if (off == 0xA0)
                    return portFlags[(a >> 12) - 0x40049];
                if (off < 0x80)
                {
                    uint32_t flag = portFlags[(a >> 12) - 0x40049] >> (off >> 2) & 1;
                    return part((raw(a & ~3u, 4) & ~(1u << 24)) | flag << 24, a, size);
                }
                return raw(a, size);
            case 0x40064:
                if (off == 6) // MCG_S
                {
                    uint32_t c1 = regs[0x64000], c6 = regs[0x64005], clks = c1 >> 6;
                    uint32_t clkst = clks == 0 ? ((c6 & 0x40) ? 3 : 0) : clks;
                    uint32_t ircst = regs[0x64001] & 1; // fast internal clock selected
                    return 0x02 | ircst | clkst << 2 | ((c1 & 4) ? 0x10 : 0) | ((c6 & 0x40) ? 0x60 : 0);
                }
                return raw(a, size);
            case 0x40066: return i2cRead(i2c[0], off);
            case 0x400E6: return i2cRead(i2c[1], off);
            case 0x4006A:
            case 0x4006B:
            case 0x4006C:
            case 0x4006D:
                if (off == 4)
                    return 0xC0; // S1: transmitter empty, nothing received
                if (off == 0x12)
                    return 0xC0; // SFIFO: both empty
                return raw(a, size);
            case 0x400EA: return uartRead(off & 0xFFF);
            case 0x400C4:
                if (off == 4)
                    return 0x00C00000; // LPUART STAT
                return raw(a, size);
            case 0x40072: return (off & 3) ? 0 : usbRead(off);
            case 0x4003B:
            case 0x400BB: // ADC
                if (off == 0x24)
                    return raw(a, 4) & ~0xC0u; // calibration done without error
                if (off == 0 || off == 4)
                    return raw(a, 4) | 0x80; // conversion complete
                if (off == 0x10)
                    return 0x8000;
                return raw(a, size);
            case 0x40074: return off == 1 ? raw(a, 1) | 0x04 : raw(a, size); // VREF stable
            case 0x4007D: // PMC; the regulator leaves run regulation in very low power mode
                return off == 2 ? (raw(a, 1) & ~4u) | (((regs[0x7E001] >> 5) & 3) == 2 ? 0 : 4) : raw(a, size);
            case 0x4007E:
                if (off == 3) // SMC_PMSTAT: RUN, VLPR or HSRUN
                {
                    uint32_t mode = (regs[0x7E001] >> 5) & 3;
                    return mode == 3 ? 0x80 : mode == 2 ? 0x04 : 0x01;
                }
                return raw(a, size);
            case 0x4007F: return raw(a, size);
            case 0x400AC:
                if (off == 0x2C)
                    return (spiSr & ~0xF0u) | std::min<uint32_t>((uint32_t)spiRx.size(), 15) << 4 |
                           (spiRx.empty() ? 0 : 0x00020000);
                if (off == 0x38)
                {
                    uint32_t v = 0;
                    if (!spiRx.empty())
                    {
                        v = spiRx.front();
                        spiRx.pop_front();
                    }
                    return v;
                }
                return raw(a, size);
            case 0x400FF:
            {
                int port = off >> 6;
                if (port >= 5)
                    break;
                switch (off & 0x3C)
                {
                    case 0x00: return part(gpioOut[port], a, size);
                    case 0x10: return part(pinState(port), a, size);
                    case 0x14: return part(gpioDir[port], a, size);
                    default: return 0;
                }
            }
            default: break;
        }
        uint32_t v = raw(a, size);
        noteUnknown(a, false, v);
        return v;
    }
    if ((a >> 16) == 0xE008 || (a >> 20) == 0xE00)
    {
        noteUnknown(a, false, 0);
        return 0;
    }
    cpu.fault("read from unmapped memory", a);
    return 0;
}

//---------------------------------------------------------------- register writes

void Soc::ioWrite(uint32_t a, uint32_t v, int size)
{
    if (a >= 0x14000000 && a < 0x14001000)
    {
        memcpy(&eeprom[a & 0xFFF], &v, std::min<size_t>(size, 0x1000 - (a & 0xFFF)));
        return;
    }
    if ((a >> 20) == 0x400)
    {
        uint32_t off = a & 0xFFF;
        switch (a >> 12)
        {
            case 0x40008:
            {
                auto selectBits = [&](uint32_t& reg, bool set) {
                    uint32_t m = (v & 0x40) ? ~0u : 1u << (v & 31);
                    reg = set ? reg | m : reg & ~m;
                };
                if (off >= 0x18 && off < 0x20)
                {
                    for (int i = 0; i < size; i++, v >>= 8)
                    {
                        if (v & 0x80)
                            continue; // NOP bit
                        uint32_t dummy = 0;
                        switch (off + i)
                        {
                            case 0x1A: selectBits(dmaErq, false); break;
                            case 0x1B: selectBits(dmaErq, true); break;
                            case 0x1C: tcd(v & 31)[28] &= ~0x80; break;
                            case 0x1D: dmaRequest(v & 31); break;
                            case 0x1E: selectBits(dmaErr, false); break;
                            case 0x1F: selectBits(dmaInt, false); break;
                            default: selectBits(dummy, false); break;
                        }
                    }
                    updateDmaIrq();
                    spiDmaPump(); // a newly enabled channel may serve a waiting request
                    return;
                }
                if ((off & ~3u) == 0x0C)
                {
                    dmaErq = merge(dmaErq, a, v, size);
                    spiDmaPump();
                }
                else if ((off & ~3u) == 0x24)
                {
                    dmaInt &= ~merge(0, a, v, size);
                    updateDmaIrq();
                }
                else if ((off & ~3u) == 0x2C)
                    dmaErr &= ~merge(0, a, v, size);
                else
                    setRaw(a, v, size);
                return;
            }
            case 0x40009:
                setRaw(a, v, size);
                // Software start through the START bit of the channel
                if ((off & 31) <= 28 && (off & 31) + size > 28 && (tcd(off >> 5)[28] & 1))
                {
                    tcd(off >> 5)[28] &= ~1;
                    dmaRequest(off >> 5);
                }
                return;
            case 0x4000C:
            case 0x4000D:
            case 0x4000F:
            case 0x4001F:
            case 0x40021:
            case 0x4003E:
            case 0x40047:
            case 0x40048:
            case 0x40064:
            case 0x40074:
            case 0x4007E:
            case 0x4006A:
            case 0x4006B:
            case 0x4006C:
            case 0x4006D:
            case 0x400C4:
            case 0x4003B:
            case 0x400BB:
            case 0x4003D:
            case 0x40052: setRaw(a, v, size); return; // plain storage; the last one is the watchdog
            case 0x40072:
                if (!(off & 3))
                    usbWrite(off, (uint8_t)v);
                return;
            case 0x400EA: uartWrite(off & 0xFFF, (uint8_t)v); return;
            case 0x4007D: setRaw(a, off == 2 ? v & ~8u : v, size); return;
            case 0x40020:
                if (off == 0)
                {
                    if (v & 0x80)
                    {
                        // FCCOB0 is stored in byte 7. Only the FlexRAM commands matter.
                        if (trace)
                            fprintf(stderr, "[ftfl] command %02X\n", ftfl[7]);
                        ftfl[1] |= 1;
                    }
                    ftfl[0] = 0x80;
                }
                else
                    ftfl[off & 15] = v;
                return;
            case 0x4002F:
                if ((off & ~3u) == 0x20)
                {
                    // The DMA writes the upper half of the 32-bit slot.
                    txSlot[txIndex & 1] = (int16_t)(size == 4 ? v >> 16 : v);
                    txIndex++;
                    return;
                }
                setRaw(a, v, size);
                if ((off == 0x00 || off == 0x80) && (v & 0x80000000) && eventTime[kEvAudio] == Cpu::kNever)
                    schedule(kEvAudio, 4080);
                return;
            case 0x400B1:
                // Status flags are cleared by ones, so those bytes must not be merged.
                sdWrite(off & ~3u, merge((off & ~3u) == 0x30 ? 0 : raw(a & ~3u, 4), a, v, size));
                return;
            case 0x40032:
                if (off < 4)
                    crcFeed(v, size);
                else
                    setRaw(a, v, size);
                return;
            case 0x40037:
                if (off >= 0x100 && off < 0x140 && (off & 15) == 12)
                {
                    int ch = (off - 0x100) >> 4;
                    setRaw(a, raw(a, 4) & ~v, 4);
                    cpu.setIrqLevel(kIrqPit0 + ch, false);
                    return;
                }
                if (off >= 0x100 && off < 0x140 && (off & 15) == 8)
                {
                    bool was = raw(a, 4) & 1;
                    setRaw(a, v, size);
                    if (was != (bool)(v & 1))
                        pitArm((off - 0x100) >> 4);
                    return;
                }
                setRaw(a, v, size);
                return;
            case 0x400B8:
            case 0x4003A:
                if (off == 4)
                    encoderCount = (uint16_t)raw((a & ~0xFFFu) + 0x4C, 4); // any write loads CNTIN
                else
                    setRaw(a, v, size);
                return;
            case 0x40049:
            case 0x4004A:
            case 0x4004B:
            case 0x4004C:
            case 0x4004D:
            {
                int port = (a >> 12) - 0x40049;
                if (off == 0xA0)
                    portFlags[port] &= ~v;
                else if (off < 0x80)
                {
                    uint32_t whole = merge(raw(a & ~3u, 4), a, v, size);
                    if (whole & (1u << 24))
                        portFlags[port] &= ~(1u << (off >> 2));
                    setRaw(a & ~3u, whole & ~(1u << 24), 4);
                }
                else if (off == 0x80 || off == 0x84)
                {
                    for (int i = 0; i < 16; i++)
                        if (v >> (16 + i) & 1)
                            setRaw((a & ~0xFFFu) + (i + (off == 0x84 ? 16 : 0)) * 4, v & 0xFFFF, 2);
                }
                else
                    setRaw(a, v, size);
                gpioChanged(port, pinState(port)); // level-sensitive pins may fire again
                return;
            }
            case 0x40066: i2cWrite(i2c[0], off, v); return;
            case 0x400E6: i2cWrite(i2c[1], off, v); return;
            case 0x400AC:
                if (off == 0x2C)
                    spiSr &= ~(v & 0x980A0000); // not TFFF: the FIFO always has room, so the flag comes back at once
                else if (off == 0x34)
                {
                    uint32_t ctar = raw(0x400AC00C, 4);
                    int bitCount = ((ctar >> 27) & 15) + 1;
                    uint32_t in;
                    if (bitCount > 8)
                    {
                        in = (uint32_t)display.transfer(v >> 8) << 8;
                        in |= display.transfer(v);
                    }
                    else
                        in = display.transfer(v);
                    if (spiRx.size() >= 4)
                        spiRx.pop_front();
                    spiRx.push_back(in);
                    spiSr &= ~0x80000000;
                    static const int kPrescale[] = { 2, 3, 5, 7 };
                    uint32_t br = ctar & 15;
                    uint64_t scaler = br == 0 ? 2 : br == 1 ? 4 : br == 2 ? 6 : 1ull << br;
                    uint64_t bit = kPrescale[(ctar >> 16) & 3] * scaler / ((ctar >> 31) + 1);
                    schedule(kEvSpi2, bit * bitCount * busDivider());
                    countActivity(kIcSpi2, bitCount, bit * bitCount * busDivider());
                    spiEoqPending = (v & 0x08000000) != 0 && size == 4; // EOQ sits in the command half
                    spiDmaPump();
                }
                else
                {
                    setRaw(a, v, size);
                    if (off == 0 && (v & 0x400))
                        spiRx.clear();
                    if (off == 0x30)
                        spiDmaPump();
                }
                return;
            case 0x400FF:
            {
                int port = off >> 6;
                if (port >= 5)
                    break;
                uint32_t before = pinState(port), whole = merge(0, a, v, size);
                switch (off & 0x3C)
                {
                    case 0x00: gpioOut[port] = merge(gpioOut[port], a, v, size); break;
                    case 0x04: gpioOut[port] |= whole; break;
                    case 0x08: gpioOut[port] &= ~whole; break;
                    case 0x0C: gpioOut[port] ^= whole; break;
                    case 0x14: gpioDir[port] = merge(gpioDir[port], a, v, size); break;
                    default: break;
                }
                if (pinState(port) != before)
                    gpioChanged(port, before);
                return;
            }
            default: break;
        }
        setRaw(a, v, size);
        noteUnknown(a, true, v);
        return;
    }
    if ((a >> 16) == 0xE008 || (a >> 20) == 0xE00)
    {
        noteUnknown(a, true, v);
        return;
    }
    cpu.fault("write to unmapped memory", a);
}
