// The debugger without its window; see debug.h.
#include "debug.h"

#include <algorithm>
#include <bit>
#include <cstdio>

namespace
{
// Calls and returns by their code alone; quick enough for every single step.
bool isCall(uint16_t h1, uint16_t h2)
{
    return (h1 & 0xFF87) == 0x4780 || ((h1 & 0xF800) == 0xF000 && (h2 & 0xD000) == 0xD000);
}
bool isReturn(uint16_t h1, uint16_t h2)
{
    return h1 == 0x4770 || (h1 & 0xFF00) == 0xBD00 || h1 == 0x46F7 || (h1 == 0xE8BD && (h2 & 0x8000)) ||
           (h1 == 0xF85D && h2 == 0xFB04);
}
std::string hex(uint32_t v)
{
    char t[16];
    snprintf(t, sizeof(t), "%08X", v);
    return t;
}
} // namespace

void Debugger::attach(Soc& soc)
{
    temporary = kNowhere;
    goingOut = false;
    isPaused = false;
    for (uint32_t a : breakpoints)
        soc.cpu.setBreakpoint(a, true);
    soc.cpu.setWatches(watches);
}

bool Debugger::readHalf(Soc& soc, uint32_t address, uint16_t& value)
{
    uint8_t low, high;
    if (!soc.peek(address, low) || !soc.peek(address + 1, high))
        return false;
    value = (uint16_t)(low | high << 8);
    return true;
}

//---------------------------------------------------------------- running

bool Debugger::run(Soc& soc, uint64_t cycles)
{
    if (isPaused)
        return false;
    Cpu& c = soc.cpu;
    uint64_t end = c.cycles + cycles;
    while (!isPaused && c.cycles < end)
    {
        if (!goingOut)
        {
            soc.run(end - c.cycles);
            if (c.debugStop == Cpu::DebugStop::kNone)
                break; // the time is up, or the processor locked up
            if (c.debugStop == Cpu::DebugStop::kBreakpoint && c.npc == temporary && c.r[13] < callerSp &&
                std::find(breakpoints.begin(), breakpoints.end(), temporary) == breakpoints.end())
            {
                c.passBreakpoint(); // the function called itself; this is not our return
                continue;
            }
            stopped(soc);
            continue;
        }
        uint32_t pc = c.currentPc(), exception = c.ipsr;
        uint16_t h1 = 0, h2 = 0;
        readHalf(soc, pc, h1);
        readHalf(soc, pc + 2, h2);
        uint64_t before = c.instructions;
        c.singleStep = true;
        soc.run(end - c.cycles);
        c.singleStep = false;
        if (c.debugStop == Cpu::DebugStop::kNone)
            break;
        if (c.debugStop != Cpu::DebugStop::kStep)
        {
            stopped(soc);
            continue;
        }
        // An interrupt may have come first; then another instruction ran.
        bool jumped = c.r[15] == pc + 4 && c.instructions == before + 1 && c.npc != pc + (isWideInstruction(h1) ? 4 : 2);
        if (jumped && exception == outException)
        {
            if (isCall(h1, h2))
                depth++;
            else if (isReturn(h1, h2) && --depth < 0)
                pause(soc, "returned");
        }
    }
    return !isPaused;
}

void Debugger::stopped(Soc& soc)
{
    Cpu& c = soc.cpu;
    switch (c.debugStop)
    {
        case Cpu::DebugStop::kBreakpoint:
            pause(soc, c.npc == temporary && std::find(breakpoints.begin(), breakpoints.end(), c.npc) == breakpoints.end()
                           ? "reached " + hex(c.npc)
                           : "breakpoint at " + hex(c.npc));
            break;
        case Cpu::DebugStop::kWatch:
            pause(soc, hex(c.watchHit.address) + " written by " +
                           (c.watchHit.dma ? "DMA" : "the instruction at " + hex(c.watchHit.pc)));
            break;
        default: pause(soc, "step"); break;
    }
}

void Debugger::pause(Soc& soc, const std::string& why)
{
    setTemporary(soc, kNowhere);
    goingOut = false;
    reason = why;
    view.followPc = true;
    isPaused = true;
}

void Debugger::resume(Soc& soc)
{
    if (!isPaused)
        return;
    soc.cpu.passBreakpoint();
    isPaused = false;
}

void Debugger::setTemporary(Soc& soc, uint32_t address)
{
    if (temporary != kNowhere && std::find(breakpoints.begin(), breakpoints.end(), temporary) == breakpoints.end())
        soc.cpu.setBreakpoint(temporary, false);
    temporary = address;
    callerSp = 0;
    if (temporary != kNowhere)
        soc.cpu.setBreakpoint(temporary, true);
}

void Debugger::stepInto(Soc& soc)
{
    if (!isPaused)
        return;
    Cpu& c = soc.cpu;
    c.passBreakpoint();
    c.singleStep = true;
    soc.run(180000 * 100); // a sleeping processor may take a while to wake up
    c.singleStep = false;
    if (c.debugStop == Cpu::DebugStop::kNone)
        pause(soc, c.lockedUp ? "locked up" : "asleep, no interrupt within 100 ms");
    else
        stopped(soc);
}

void Debugger::stepOver(Soc& soc)
{
    if (!isPaused)
        return;
    Cpu& c = soc.cpu;
    uint32_t pc = c.currentPc();
    uint16_t h1 = 0, h2 = 0;
    readHalf(soc, pc, h1);
    readHalf(soc, pc + 2, h2);
    if (!isCall(h1, h2))
        return stepInto(soc);
    setTemporary(soc, pc + (isWideInstruction(h1) ? 4 : 2));
    callerSp = c.r[13];
    resume(soc);
}

void Debugger::stepOut(Soc& soc)
{
    if (!isPaused)
        return;
    goingOut = true;
    depth = 0;
    outException = soc.cpu.ipsr;
    resume(soc);
}

void Debugger::runTo(Soc& soc, uint32_t address)
{
    if (!isPaused)
        return;
    setTemporary(soc, address & ~1u);
    resume(soc);
}

//---------------------------------------------------------------- breakpoints

void Debugger::toggleBreakpoint(Soc& soc, uint32_t address)
{
    address &= ~1u;
    bool on = !std::erase(breakpoints, address);
    if (on)
        breakpoints.push_back(address);
    soc.cpu.setBreakpoint(address, on || address == temporary);
}

void Debugger::toggleWatch(Soc& soc, uint32_t address, uint32_t length)
{
    if (!std::erase_if(watches, [&](const Cpu::Watch& w) { return w.address == address && w.length == length; }))
        watches.push_back({ address, length });
    soc.cpu.setWatches(watches);
}

void Debugger::clearStops(Soc& soc)
{
    for (uint32_t a : breakpoints)
        soc.cpu.setBreakpoint(a, a == temporary);
    breakpoints.clear();
    watches.clear();
    soc.cpu.setWatches(watches);
}

//---------------------------------------------------------------- the picture for the window

// Thumb code cannot be read backwards, but it falls into step within a few
// instructions: read on from further up and see which way arrives here.
uint32_t Debugger::moveLines(Soc& soc, uint32_t address, int lines)
{
    if (lines > 0)
    {
        for (uint16_t h; lines > 0; lines--)
            address += readHalf(soc, address, h) && isWideInstruction(h) ? 4 : 2;
        return address;
    }
    uint32_t back = (uint32_t)-lines;
    for (uint32_t extra = 32; extra > 0; extra -= 2)
    {
        uint32_t start = address - std::min(address, back * 4 + extra);
        std::vector<uint32_t> starts;
        uint32_t a = start;
        for (uint16_t h; a < address;)
        {
            starts.push_back(a);
            a += readHalf(soc, a, h) && isWideInstruction(h) ? 4 : 2;
        }
        if (a == address)
            return starts.size() >= back ? starts[starts.size() - back] : start;
    }
    return address - std::min(address, back * 2);
}

void Debugger::snapshot(Soc& soc, DebugSnapshot& out)
{
    Cpu& c = soc.cpu;
    out.paused = isPaused;
    out.reason = isPaused ? reason : "";
    out.pc = c.currentPc();
    std::copy(c.r, c.r + 15, out.r);
    out.xpsr = c.xpsr();
    bool psp = c.control & 2;
    out.msp = psp ? c.spOther : c.r[13];
    out.psp = psp ? c.r[13] : c.spOther;
    out.control = c.control;
    out.primask = c.primask;
    out.basepri = c.basepri;
    out.faultmask = c.faultmask;
    out.exception = c.ipsr;
    std::copy(c.s, c.s + 32, out.s);
    out.fpscr = c.fpscr;
    out.cfsr = c.cfsr;
    out.hfsr = c.hfsr;
    out.mmfar = c.mmfar;
    out.bfar = c.bfar;
    out.cycles = c.cycles;
    out.instructions = c.instructions;
    out.sleepCycles = c.sleepCycles;
    out.faults = c.faultCount;
    out.breakpoints = breakpoints;
    out.watches = watches;
    out.ics = soc.icStates();
    out.exceptionCycles.assign(std::begin(c.exceptionCycles), std::end(c.exceptionCycles));
    out.exceptionCycles[(size_t)c.chargedException()] += c.cycles - c.chargedUntil;
    out.listWords = soc.display.listWords;
    out.listPeak = soc.display.listPeak;

    // The code. A few lines more in front tell whether it begins inside an IT block.
    uint32_t first = view.codeAddress & ~1u;
    if (view.codeScroll)
        first = moveLines(soc, first, view.codeScroll);
    if (view.followPc && (out.pc < first || out.pc >= moveLines(soc, first, std::max(1, view.codeLines - 1))))
        first = moveLines(soc, out.pc, -std::min(6, view.codeLines / 4));
    uint8_t it = 0;
    out.code.clear();
    out.codeAddress = first;
    view.codeAddress = first;
    view.codeScroll = 0;
    view.followPc = false;
    uint32_t a = first >= 32 ? moveLines(soc, first, -5) : first;
    for (int lines = 0; lines < view.codeLines;)
    {
        DebugSnapshot::Line line;
        line.address = a;
        line.readable = readHalf(soc, a, line.code[0]);
        if (line.readable && isWideInstruction(line.code[0]))
            line.readable = readHalf(soc, a + 2, line.code[1]);
        if (line.readable)
        {
            line.instruction = disassemble(a, line.code[0], line.code[1], it);
            line.length = line.instruction.length;
        }
        a += (uint32_t)line.length;
        if (line.address < first)
            continue;
        line.breakpoint = std::find(breakpoints.begin(), breakpoints.end(), line.address) != breakpoints.end();
        if (line.instruction.literal)
        {
            uint16_t low, high;
            if (readHalf(soc, line.instruction.target, low) && readHalf(soc, line.instruction.target + 2, high))
            {
                uint32_t value = low | (uint32_t)high << 16;
                line.note = "[" + hex(line.instruction.target) + "] = " + hex(value);
                if (line.instruction.text.starts_with("vldr"))
                {
                    char t[32];
                    snprintf(t, sizeof(t), " (%g)", (double)std::bit_cast<float>(value));
                    line.note += t;
                }
            }
        }
        out.code.push_back(std::move(line));
        lines++;
    }

    out.memoryAddress = view.memoryAddress;
    out.memory.resize(view.memoryLength);
    for (uint32_t i = 0; i < view.memoryLength; i++)
    {
        uint8_t v;
        out.memory[i] = soc.peek(view.memoryAddress + i, v) ? v : (int16_t)-1;
    }
}
