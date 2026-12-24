// What the debugger shows of the MK66 and the chips on the board; see soc.h.
// Nothing in here changes the state of the machine.
//
// The emulator works event by event, not clock by clock. The cycles shown here
// are the clocks a part got for the transfers, samples and pictures that were
// really emulated: bits on a bus, pixels of the frames, clocks of the samples.
#include "soc.h"

#include <cstdarg>
#include <cstdio>

namespace
{
std::string text(const char* format, ...)
{
    char t[256];
    va_list args;
    va_start(args, format);
    vsnprintf(t, sizeof(t), format, args);
    va_end(args);
    return t;
}
constexpr double kCoreClock = 180e6;
} // namespace

bool Soc::peek(uint32_t a, uint8_t& value)
{
    if (const uint8_t* p = cpu.hostPointer(a, 1))
    {
        value = *p;
        return true;
    }
    if (a >= 0x14000000 && a < 0x14001000)
    {
        value = eeprom[a & 0xFFF];
        return true;
    }
    if ((a >> 12) == 0xE000E || (a >> 12) == 0xE0001)
    {
        value = (uint8_t)(cpu.peekSystem(a) >> ((a & 3) * 8));
        return true;
    }
    if ((a >> 20) != 0x400)
        return false;
    uint32_t page = a >> 12, off = a & 0xFFF;
    // Data registers: reading takes the byte away or starts the next transfer.
    switch (page)
    {
        case 0x40066:
        case 0x400E6:
            if (off == 4)
                return false;
            break;
        case 0x400EA:
            if (off == 7)
                return false;
            break;
        case 0x400AC:
            if ((off & ~3u) == 0x38)
                return false;
            break;
        case 0x4002F:
            if ((off & ~3u) == 0xA0)
                return false;
            break;
        case 0x400B1:
            if ((off & ~3u) == 0x20)
                return false;
            break;
        default: break;
    }
    bool bytes = false; // modules with 8-bit registers
    for (uint32_t p : { 0x40020, 0x40064, 0x40065, 0x40066, 0x400E6, 0x4006A, 0x4006B, 0x4006C, 0x4006D, 0x400EA, 0x40072,
                        0x40074, 0x4007D, 0x4007E, 0x4007F, 0x40061, 0x4007C })
        bytes |= page == p;
    peeking = true;
    uint32_t v = bytes ? ioRead(a, 1) : ioRead(a & ~3u, 4) >> ((a & 3) * 8);
    peeking = false;
    value = (uint8_t)v;
    return true;
}

// Interrupt numbers as in kinetis.h of the Teensy core, for the MK66
std::string Soc::exceptionName(int exception)
{
    static const std::map<int, const char*> kNames = {
        { 2, "NMI" }, { 3, "HardFault" }, { 4, "MemManage" }, { 5, "BusFault" }, { 6, "UsageFault" },
        { 11, "SVCall" }, { 12, "DebugMonitor" }, { 14, "PendSV" }, { 15, "SysTick" },
        { 16 + 24, "I2C0" }, { 16 + 28, "I2S0 send" }, { 16 + 29, "I2S0 receive" }, { 16 + 44, "FTM2" },
        { 16 + 48, "PIT0" }, { 16 + 49, "PIT1" }, { 16 + 50, "PIT2" }, { 16 + 51, "PIT3" }, { 16 + 53, "USB0" },
        { 16 + 59, "Port A" }, { 16 + 60, "Port B" }, { 16 + 61, "Port C" }, { 16 + 62, "Port D" },
        { 16 + 63, "Port E" }, { 16 + 64, "Software" }, { 16 + 65, "SPI2" }, { 16 + 66, "UART4" },
        { 16 + 74, "I2C2" }, { 16 + 81, "SDHC" }
    };
    if (auto it = kNames.find(exception); it != kNames.end())
        return it->second;
    if (exception >= 16 && exception < 32)
        return text("DMA %d", exception - 16);
    return text(exception < 16 ? "Exception %d" : "IRQ %d", exception < 16 ? exception : exception - 16);
}

std::vector<Soc::IcState> Soc::icStates()
{
    std::vector<IcState> list;
    auto add = [&](const char* name, const char* function, std::string state) -> IcState& {
        list.push_back({});
        IcState& s = list.back();
        s.name = name;
        s.function = function;
        s.state = std::move(state);
        return s;
    };
    // A part that was counted transfer by transfer
    auto counted = [&](IcState& s, Ic ic, double clock, const char* unit) {
        s.clock = clock;
        s.cycles = activity[ic].clocks;
        s.hasBusy = true;
        s.busy = activity[ic].busy;
        s.operations = activity[ic].operations;
        s.unit = unit;
    };
    double bus = kCoreClock / (double)busDivider();

    //---- the processor
    {
        std::string state = cpu.lockedUp ? "locked up" : cpu.sleeping ? "asleep (WFI/WFE)" : "running";
        state += cpu.ipsr ? text(", exception %u", cpu.ipsr) : ", thread mode";
        if (cpu.ipsr >= 16)
            state += text(" (IRQ %u)", cpu.ipsr - 16);
        if (cpu.faultCount)
            state += text(", %llu faults", (unsigned long long)cpu.faultCount);
        IcState& s = add("MK66FX1M0", "processor, Cortex-M4F", state);
        s.clock = kCoreClock;
        s.cycles = cpu.cycles;
        s.hasBusy = true;
        s.busy = cpu.cycles - cpu.sleepCycles;
        s.operations = cpu.instructions;
        s.unit = "instr.";
    }

    //---- the chips on the board
    {
        uint32_t format = display.get32(Ft812::kPclk) & 0xFF;
        std::string state = text("%d x %d, %s, light %u/128, %llu lists", display.width(), display.height(),
                                 format ? "on" : "off", display.mem[Ft812::kRegs + 0xD4], (unsigned long long)display.swaps);
        if (display.coprocessorFault)
            state += ", coprocessor FAULT";
        IcState& s = add("FT812", "display controller", state);
        s.clock = 30e6; // pixel clock
        s.cycles = display.frames * 1056 * 525;
        s.operations = display.bytesWritten;
        s.unit = "bytes in";
    }
    {
        uint16_t analog = codec.regs[0x24 >> 1], dac = codec.regs[0x10 >> 1], phones = codec.regs[0x22 >> 1];
        bool muted = (dac & 0xFF) >= 0xFC || (analog & 0x10);
        std::string state = muted ? "output muted"
                                  : text("DAC %+.1f dB, phones %+.1f dB", (0x3C - (dac & 0xFF)) * 0.5,
                                         (0x18 - (phones & 0x7F)) * 0.5);
        state += text(", %s in%s", analog & 4 ? "line" : "mic", analog & 1 ? " muted" : "");
        IcState& s = add("SGTL5000", "audio codec", state);
        s.clock = kCoreClock / 4080 * 256; // MCLK, 256 per sample
        s.cycles = audioFrames * 256;
        s.operations = audioFrames;
        s.unit = "samples";
    }
    auto scanner = [&](KeyScanner& k, const char* function, Ic ic) {
        IcState& s = add("TCA8418", function,
                         text("%zu events waiting, INT %s, CFG %02X", k.events.size(), k.interruptLine() ? "high" : "low", k.regs[1]));
        counted(s, ic, bus * 9 * (double)busDivider() / std::max<double>((double)i2cByteTime(i2c[ic == kIcPads]), 1), "bytes");
    };
    scanner(buttons, "key scanner, buttons", kIcButtons);
    scanner(pads, "key scanner, pads", kIcPads);
    {
        int lit = 0;
        for (int i = 0; i < 144; i++)
            lit += leds.brightness(i) != 0;
        IcState& s = add("IS31FL3731", "LED driver, pads",
                         text("%s, picture %u, %d LEDs lit", leds.banks[11][0x0A] & 1 ? "on" : "shut down", leds.banks[11][1] & 7, lit));
        counted(s, kIcLeds, bus * 9 * (double)busDivider() / std::max<double>((double)i2cByteTime(i2c[1]), 1), "bytes");
    }
    {
        IcState& s = add("Si4703", "FM radio, silent here",
                         text("%s, channel %u", radio.regs[2] & 1 ? "on" : "off", radio.regs[3] & 0x3FF));
        counted(s, kIcRadio, bus * 9 * (double)busDivider() / std::max<double>((double)i2cByteTime(i2c[0]), 1), "bytes");
    }
    {
        std::string state = !card.inserted() ? "no card"
                                             : text("%s, blocks: %llu read, %llu written",
                                                    sdDataBusy ? "transferring" : sdCommandBusy ? "command" : "idle",
                                                    (unsigned long long)card.blocksRead, (unsigned long long)card.blocksWritten);
        IcState& s = add("SD card", "on the SDHC module", state);
        counted(s, kIcSdCard, kCoreClock / (double)sdClock(), "transfers");
    }
    add("SDRAM", "16 MB at 70000000", "memory; its accesses are not counted");
    {
        IcState& s = add("Bootloader", "flashes from the card", text("waiting, PTA1 %s", pinState(0) & 2 ? "high" : "low"));
        s.operations = flashed.size();
        s.unit = "flashed";
    }

    //---- the modules inside of the processor
    {
        int on = 0, waiting = 0;
        for (int i = 16; i < Cpu::kNumExceptions; i++)
        {
            on += cpu.enabled[i];
            waiting += cpu.pending[i];
        }
        add("NVIC", "interrupts", text("%d enabled, %d pending", on, waiting));
        add("SysTick", "system timer",
            cpu.systCsr & 1 ? text("every %u cycles, interrupt %s", cpu.systRvr + 1, cpu.systCsr & 2 ? "on" : "off") : "off");
    }
    {
        uint32_t c1 = regs[0x64000], c6 = regs[0x64005];
        static const char* const kSources[] = { "FLL/PLL", "internal clock", "external clock", "reserved" };
        IcState& s = add("MCG", "clock generator",
                         text("%s, PLL %s, bus clock / %llu", kSources[c1 >> 6], c6 & 0x40 ? "on" : "off", (unsigned long long)busDivider()));
        s.clock = bus;
        s.cycles = cpu.cycles / busDivider();
    }
    {
        std::string channels;
        uint64_t requests = 0, bytes = 0;
        for (int i = 0; i < 32; i++)
        {
            if (dmaErq >> i & 1)
                channels += (channels.empty() ? "" : ",") + std::to_string(i);
            requests += dmaRequests[i];
            bytes += dmaBytes[i];
        }
        IcState& s = add("eDMA", "32 channels",
                         text("on: %s; %llu bytes moved", channels.empty() ? "none" : channels.c_str(), (unsigned long long)bytes));
        counted(s, kIcDma, kCoreClock, "requests");
        s.operations = requests;
        s.estimated = true;
    }
    static const char* const kPitNames[4] = { "PIT0", "PIT1", "PIT2", "PIT3" };
    for (int ch = 0; ch < 4; ch++)
    {
        uint32_t base = 0x40037100 + (uint32_t)ch * 16;
        bool on = eventTime[kEvPit0 + ch] != Cpu::kNever;
        IcState& s = add(kPitNames[ch], "interval timer",
                         on ? text("every %.3f us, interrupt %s", ((double)raw(base, 4) + 1) / bus * 1e6, raw(base + 8, 4) & 2 ? "on" : "off")
                            : "off");
        s.clock = bus;
        s.cycles = pitClocks[ch];
        s.operations = pitExpired[ch];
        s.unit = "expired";
    }
    auto i2cModule = [&](const char* name, const char* function, int index, Ic ic) {
        const I2c& b = i2c[index];
        IcState& s = add(name, function, !(b.c1 & 0x80) ? "off" : b.s & 0x20 ? "bus busy" : "idle");
        counted(s, ic, 9 * kCoreClock / (double)i2cByteTime(b), "bytes");
    };
    i2cModule("I2C0", "buttons, codec, radio", 0, kIcI2c0);
    i2cModule("I2C2", "bus to pads and LEDs", 1, kIcI2c2);
    {
        IcState& s = add("SPI2", "bus to the display",
                         text("%s, %zu words received", eventTime[kEvSpi2] != Cpu::kNever ? "sending" : "idle", spiRx.size()));
        double clock = activity[kIcSpi2].busy ? kCoreClock * (double)activity[kIcSpi2].clocks / (double)activity[kIcSpi2].busy : 0;
        counted(s, kIcSpi2, clock, "words");
    }
    {
        bool tx = (raw(0x4002F000, 4) >> 31) && (raw(0x4002F000, 4) & 1), rx = (raw(0x4002F080, 4) >> 31) && (raw(0x4002F080, 4) & 1);
        IcState& s = add("I2S0", "audio bus", text("sending %s, receiving %s", tx ? "on" : "off", rx ? "on" : "off"));
        counted(s, kIcI2s, kCoreClock / 4080 * 64, "samples");
        s.hasBusy = false;
    }
    {
        uint8_t c2 = regs[0xEA003];
        IcState& s = add("UART4", "MIDI jacks",
                         text("sending %s, receiving %s, %zu bytes coming", c2 & 8 ? "on" : "off", c2 & 4 ? "on" : "off", uartIncoming.size()));
        counted(s, kIcUart, 10 * kCoreClock / (double)uartByteTime(), "bytes");
        if (!(c2 & 12))
            s.clock = 0; // no baud rate yet
    }
    {
        static const char* const kPhases[] = { "not connected", "connecting", "bus reset", "running" };
        std::string state = kPhases[(int)usb.phase];
        if (usb.configured)
            state = text("%04X:%04X, address %d", usb.vendor, usb.product, usb.address);
        state += text(", %llu B in, %llu out", (unsigned long long)usbBytes[0], (unsigned long long)usbBytes[1]);
        IcState& s = add("USB0", "device controller", state);
        counted(s, kIcUsb, 12e6, "packets");
        s.estimated = true;
    }
    add("FTM2", "counts the jog wheel", text("counter %u", encoderCount));
    {
        IcState& s = add("CRC", "checksum unit", text("value %08X", crcValue));
        s.operations = activity[kIcCrc].operations;
        s.unit = "writes";
    }
    add("GPIO", "ports A to E", text("%08X %08X %08X %08X %08X", pinState(0), pinState(1), pinState(2), pinState(3), pinState(4)));
    return list;
}
