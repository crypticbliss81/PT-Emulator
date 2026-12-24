// Cortex-M4F core: main loop, exceptions, NVIC, SysTick and the slow memory path.
#include "cpu.h"

#include <algorithm>
#include <cstdio>

Cpu::Cpu()
    : flash(kFlashSize + 16, 0xFF),
      sram(kSramSize + 16, 0),
      sdram(kSdramSize + 16, 0),
      readMap(65536, nullptr),
      writeMap(65536, nullptr),
      blank(std::make_unique<CodePage>())
{
    codeMap.assign(65536, blank->ops);
    memset(s, 0, sizeof(s));
    for (uint32_t i = 0; i < kFlashSize >> 16; i++)
        readMap[i] = &flash[i << 16];
    for (uint32_t i = 0; i < kSramSize >> 16; i++)
        readMap[(kSramBase >> 16) + i] = writeMap[(kSramBase >> 16) + i] = &sram[i << 16];
    for (uint32_t i = 0; i < kSdramSize >> 16; i++)
        readMap[(kSdramBase >> 16) + i] = writeMap[(kSdramBase >> 16) + i] = &sdram[i << 16];
}

void Cpu::reset()
{
    chargeCycles();
    memset(r, 0, sizeof(r));
    memset(s, 0, sizeof(s));
    memset(prio, 0, sizeof(prio));
    memset(pending, 0, sizeof(pending));
    memset(enabled, 0, sizeof(enabled));
    memset(active, 0, sizeof(active));
    memset(level, 0, sizeof(level));
    numPending = 0;
    flagN = flagC = flagV = flagQ = ge = 0;
    flagZ = 1;
    itstate = 0;
    sMask = 3;
    ipsr = control = primask = faultmask = basepri = fpscr = 0;
    usingPsp = false;
    exclusive = sleeping = waitingForEvent = eventSeen = lockedUp = false;
    fpuReady = undoPending = storing = stacking = unstacking = false;
    itCurrent = 0;
    thumb = true;
    actlr = 0;
    clearFpuFlags();
    vtor = cpacr = shcsr = aircr = scr = cfsr = hfsr = mmfar = bfar = 0;
    ccr = 0x200;
    fpccr = 0xC0000000;
    fpcar = fpdscr = 0;
    systCsr = systRvr = 0;
    systNext = kNever;
    demcr = 0;
    dwtCtrl = 0x40000000;
    dwtBase = 0; // holds the count itself while the counter is stopped
    // The NMI and HardFault exceptions have no enable bit.
    for (int i = 2; i < 16; i++)
        enabled[i] = true;
    spOther = 0;
    r[13] = read<uint32_t>(0) & ~3u;
    npc = read<uint32_t>(4) & ~1u;
    requestAttention();
}

//---------------------------------------------------------------- main loop

const Op& Cpu::fetch(uint32_t addr)
{
    uint32_t index = addr >> 16;
    if (!code[index]) [[unlikely]]
    {
        code[index] = std::make_unique<CodePage>();
        codeMap[index] = code[index]->ops;
    }
    CodePage* page = code[index].get();
    Op& op = page->ops[(addr & 0xFFFF) >> 1];
    if (!op.handler) [[unlikely]]
    {
        page->steps[(addr & 0xFFFF) >> 1] = decode(*this, addr, op);
        if (!breakpoints.empty() && hasBreakpoint(addr))
            op.handler = breakpointHandler();
        page->used[(addr & 0xFFFF) >> 8] = true;
        uint32_t last = addr + op.len - 1;
        if ((last >> 8) != (addr >> 8) && (last >> 16) == index)
            page->used[(last & 0xFFFF) >> 8] = true;
        // Writes to this page have to look for stale instructions from now on.
        writeMap[index] = nullptr;
    }
    return op;
}

void Cpu::run(uint64_t untilCycle)
{
    stopRequested = false;
    debugStop = DebugStop::kNone;
    HostFloat outside;
    clearFpuFlags();
    while (cycles < untilCycle && !stopRequested)
    {
        if (undoPending) // take back what the failed instruction has done
        {
            memcpy(r, undo.r, sizeof(undo.r));
            memcpy(s, undo.s, sizeof(undo.s));
            npc = undo.pc;
            itstate = undo.itstate;
            undoPending = false;
        }
        if (cycles >= nextEvent)
        {
            HostFloat devices;
            io->runEvents();
        }
        if (cycles >= systNext)
            updateSystick();
        if (numPending)
            serviceExceptions();
        if (debugStop != DebugStop::kNone) // a watched address was written by DMA or stacking
            break;
        // Anything that needs attention from here on resets the deadline to 0.
        deadline = std::min({ untilCycle, nextEvent, systNext });
        if (sleeping || lockedUp)
        {
            if (sleeping && deadline > cycles)
            {
                chargeCycles();
                sleepCycles += deadline - cycles;
                chargedUntil = deadline;
            }
            cycles = std::max(cycles, deadline);
            continue;
        }
        uint64_t executed = instructions;
        if (singleStep) [[unlikely]]
            deadline = std::min(deadline, cycles + 1);
        while (cycles < deadline)
        {
            uint32_t pc = npc;
            const Op& op = fetch(pc);
            r[15] = pc + 4;
            npc = pc + op.len;
            cycles++;
            instructions++;
            if (itstate) [[unlikely]]
            {
                if (!breakpoints.empty() && hasBreakpoint(pc) && stopAtBreakpoint(pc))
                    break;
                uint32_t cond = itstate >> 4;
                itCurrent = itstate;
                itstate = (itstate & 7) ? (itstate & 0xE0) | ((itstate << 1) & 0x1F) : 0;
                if (condition(*this, cond))
                {
                    sMask = 1;
                    code[pc >> 16]->steps[(pc & 0xFFFF) >> 1](*this, op);
                    sMask = 3;
                }
                itCurrent = 0;
                continue;
            }
            op.run()(*this, op, pc);
        }
        if (singleStep && instructions != executed && debugStop == DebugStop::kNone) [[unlikely]]
        {
            debugStop = DebugStop::kStep;
            stopRequested = true;
        }
    }
    collectFpuFlags();
}

//---------------------------------------------------------------- debugger

bool Cpu::hasBreakpoint(uint32_t address) const
{
    return std::find(breakpoints.begin(), breakpoints.end(), address) != breakpoints.end();
}

void Cpu::setBreakpoint(uint32_t address, bool on)
{
    address &= ~1u;
    std::erase(breakpoints, address);
    if (on)
        breakpoints.push_back(address);
    invalidateCode(address, 2); // decoded again with or without the stop
}

bool Cpu::stopAtBreakpoint(uint32_t pc)
{
    if (passOnce == pc)
    {
        passOnce = 1;
        return false;
    }
    // The main loop has counted the instruction already, but it does not run.
    cycles--;
    instructions--;
    npc = pc;
    debugStop = DebugStop::kBreakpoint;
    stopRequested = true;
    requestAttention();
    return true;
}

void Cpu::setWatches(const std::vector<Watch>& list)
{
    watches = list;
    for (const Watch& w : watches)
        for (uint64_t a = w.address & ~0xFFFFu; a < (uint64_t)w.address + w.length; a += 0x10000)
            writeMap[a >> 16] = nullptr; // through writeSlow from now on, which is as exact
}

void Cpu::checkWatches(uint32_t address, uint32_t length)
{
    for (const Watch& w : watches)
        if ((uint64_t)address + length > w.address && address < (uint64_t)w.address + w.length)
        {
            if (debugStop != DebugStop::kWatch)
                watchHit = { address, r[15] - 4, dmaAccess };
            debugStop = DebugStop::kWatch;
            stopRequested = true;
            requestAttention();
        }
}

uint32_t Cpu::peekSystem(uint32_t address)
{
    uint32_t csr = systCsr;
    uint64_t next = systNext;
    if (cycles >= systNext) // the wrap is due but not handled yet; reading must not do it
        systNext = kNever;
    uint32_t v = scsRead(address & ~3u);
    systCsr = csr;
    systNext = next;
    return v;
}

//---------------------------------------------------------------- floating point state

void Cpu::collectFpuFlags()
{
    uint32_t v = _mm_getcsr();
    fpscr |= (v & 1) | (v >> 1 & 0x1E);
    if (v & 0x3F)
        clearFpuFlags();
}

bool Cpu::prepareFpu()
{
    uint32_t access = cpacr >> 20 & 15;
    if (access != 15 && access != 5)
    {
        fault("floating point instruction while the FPU is off", r[15] - 4, kNoCoprocessor);
        return false;
    }
    if (!(control & 4) && (fpccr >> 31)) // a new context begins
    {
        collectFpuFlags();
        fpscr = (fpscr & ~0x07C00000u) | (fpdscr & 0x07C00000);
        control |= 4;
    }
    fpuReady = true;
    return true;
}

//---------------------------------------------------------------- exceptions

void Cpu::setPending(int exc, bool value)
{
    if (pending[exc] == value)
        return;
    pending[exc] = value;
    if (value && (scr & 16)) // SEVONPEND
        eventSeen = true;
    numPending += value ? 1 : -1;
    requestAttention();
}

void Cpu::setIrqLevel(int irq, bool asserted)
{
    int exc = irq + 16;
    if (level[exc] == asserted)
        return;
    level[exc] = asserted;
    if (asserted && !active[exc])
        setPending(exc, true);
    else if (!asserted)
        setPending(exc, false);
}

int Cpu::groupPriority(int p) const
{
    int prigroup = (aircr >> 8) & 7;
    return p & ~((2 << prigroup) - 1) & 0xFF;
}

int Cpu::executionPriority() const
{
    int best = 256;
    for (int i = 2; i < kNumExceptions; i++)
    {
        if (!active[i])
            continue;
        int p = i == 2 ? -2 : i == 3 ? -1 : groupPriority(prio[i]);
        best = std::min(best, p);
    }
    if (basepri)
        best = std::min(best, groupPriority(basepri));
    if (primask)
        best = std::min(best, 0);
    if (faultmask)
        best = std::min(best, -1);
    return best;
}

int Cpu::findPending(int& outPriority) const
{
    int found = 0;
    int best = 256;
    for (int i = 2; i < kNumExceptions; i++)
    {
        if (!pending[i] || !enabled[i])
            continue;
        int p = i == 2 ? -2 : i == 3 ? -1 : prio[i];
        if (p < best)
        {
            best = p;
            found = i;
        }
    }
    outPriority = best < 0 ? best : groupPriority(best);
    return found;
}

void Cpu::serviceExceptions()
{
    if (lockedUp)
        return;
    if (sleeping && waitingForEvent && eventSeen)
        eventSeen = sleeping = false;
    int p;
    int exc = findPending(p);
    if (!exc)
        return;
    // WFI wakes up even when PRIMASK keeps the handler from running.
    uint32_t savedPrimask = primask;
    primask = 0;
    bool wakes = p < executionPriority();
    primask = savedPrimask;
    if (wakes && !waitingForEvent)
        sleeping = false;
    if (p < executionPriority())
        exceptionEntry(exc);
}

void Cpu::swapStacks(bool usePsp)
{
    if (usePsp != usingPsp)
    {
        std::swap(r[13], spOther);
        usingPsp = usePsp;
    }
}

void Cpu::exceptionEntry(int exc)
{
    chargeCycles();
    sleeping = false;
    eventSeen = true;
    stacking = true;
    bool fp = control & 4;
    if (fp)
        collectFpuFlags();
    uint32_t excReturn = 0xFFFFFFE1u | (fp ? 0 : 0x10);
    if (ipsr == 0)
        excReturn |= 8 | (usingPsp ? 4 : 0);

    uint32_t sp = r[13] - (fp ? 0x68 : 0x20);
    uint32_t align = (sp & 4) && (ccr & 0x200) ? 1 : 0;
    sp &= ~7u;
    for (int i = 0; i < 4; i++)
        write<uint32_t>(sp + i * 4, r[i]);
    write<uint32_t>(sp + 16, r[12]);
    write<uint32_t>(sp + 20, r[14]);
    write<uint32_t>(sp + 24, npc);
    write<uint32_t>(sp + 28, (xpsr() & ~(1u << 9)) | (align << 9));
    if (fp)
    {
        // The chip stacks these lazily; the memory ends up the same.
        for (int i = 0; i < 16; i++)
            write<uint32_t>(sp + 32 + i * 4, s[i]);
        write<uint32_t>(sp + 96, fpscr);
        cycles += 17;
    }
    r[13] = sp;
    r[14] = excReturn;
    swapStacks(false);
    control &= ~6u;
    fpuReady = false;
    stacking = false;
    thumb = true;
    ipsr = exc;
    itstate = 0;
    exclusive = false;
    active[exc] = true;
    setPending(exc, false);
    npc = read<uint32_t>(vtor + exc * 4) & ~1u;
    cycles += 12;
}

void Cpu::exceptionReturn(uint32_t excReturn)
{
    int exc = ipsr, nested = 0;
    for (bool a : active)
        nested += a;
    uint32_t kind = excReturn & 15;
    bool valid = active[exc] && (kind == 1 ? nested > 1 : (kind == 9 || kind == 13) && (nested == 1 || (ccr & 1)));
    if (!valid)
    {
        fault("invalid exception return", excReturn, kInvalidReturn);
        return;
    }
    active[exc] = false;
    eventSeen = true;
    unstacking = true;
    if (exc != 2)
        faultmask = 0;
    if (exc >= 16 && level[exc])
        setPending(exc, true);

    bool toPsp = (excReturn & 0xF) == 0xD;
    swapStacks(toPsp);
    control = (control & 1) | (toPsp ? 2 : 0);
    bool fp = !(excReturn & 0x10);
    uint32_t sp = r[13];
    for (int i = 0; i < 4; i++)
        r[i] = read<uint32_t>(sp + i * 4);
    r[12] = read<uint32_t>(sp + 16);
    r[14] = read<uint32_t>(sp + 20);
    npc = read<uint32_t>(sp + 24) & ~1u;
    uint32_t psr = read<uint32_t>(sp + 28);
    if (fp)
    {
        for (int i = 0; i < 16; i++)
            s[i] = read<uint32_t>(sp + 32 + i * 4);
        clearFpuFlags();
        fpscr = read<uint32_t>(sp + 96) & 0xF7C0009F;
        control |= 4;
        cycles += 17;
    }
    unstacking = false;
    fpuReady = false;
    sp += fp ? 0x68 : 0x20;
    if (psr & (1u << 9))
        sp |= 4;
    r[13] = sp;
    setApsr(psr);
    ge = (psr >> 16) & 15;
    chargeCycles();
    ipsr = psr & 0x1FF;
    itstate = ((psr >> 25) & 3) | ((psr >> 8) & 0xFC);
    exclusive = false;
    cycles += 10;
    if ((scr & 2) && ipsr == 0) // SLEEPONEXIT
    {
        sleeping = true;
        waitingForEvent = false;
    }
    requestAttention();
    if (!(psr & (1u << 24)))
        fault("exception return to ARM state", npc, kInvalidState);
}

void Cpu::branchTo(uint32_t target)
{
    if (target >= 0xF0000000u && ipsr != 0)
    {
        exceptionReturn(target);
        return;
    }
    npc = target & ~1u;
    if (!(target & 1))
        fault("branch to ARM state", target, kInvalidState);
}

uint32_t Cpu::xpsr() const
{
    return (flagN & 0x80000000u) | (flagZ == 0 ? 1u << 30 : 0) | (flagC << 29) | (flagV << 28) |
           (flagQ << 27) | (ge << 16) | ((uint32_t)thumb << 24) | ((itstate & 3) << 25) |
           ((itstate & 0xFC) << 8) | ipsr;
}

void Cpu::setApsr(uint32_t v)
{
    flagN = v & 0x80000000u;
    flagZ = (v & (1u << 30)) ? 0 : 1;
    flagC = (v >> 29) & 1;
    flagV = (v >> 28) & 1;
    flagQ = (v >> 27) & 1;
}

void Cpu::fault(const char* what, uint32_t addr, uint32_t cause)
{
    if (undoPending)
        return; // the instruction has failed already
    uint32_t pc = r[15] - 4;
    if (cause == kDataError)
    {
        if (stacking)
            cause = kStackError;
        else if (unstacking)
            cause = kUnstackError;
        else if (storing && !(actlr & 2))
            cause = kLateWriteError;
    }
    faultCount++;
    if (faultCount <= 20)
        fprintf(stderr,
                "[cpu] FAULT: %s, address %08X, pc %08X, lr %08X, sp %08X, exception %u, cycle %llu%s\n",
                what, addr, pc, r[14], r[13], ipsr, (unsigned long long)cycles, dmaAccess ? ", by DMA" : "");
    if (dmaAccess)
        return;

    int priority = executionPriority();
    if ((cause & 0xFF00) && priority <= -1 && (ccr & 0x100)) // BFHFNMIGN
        return;
    // The handler finds the address of the instruction that failed on its stack.
    bool restart = !(cause & (kLateWriteError | kStackError | kUnstackError | kInvalidState | kInvalidReturn));
    if (restart)
    {
        memcpy(undo.r, r, sizeof(undo.r));
        memcpy(undo.s, s, sizeof(undo.s));
        undo.pc = pc;
        undo.itstate = itCurrent;
        undoPending = true;
    }
    if (cause == kInvalidState)
        thumb = false;
    if (cause < kBreakpoint)
        cfsr |= cause;
    if (cause == kDataError)
    {
        cfsr |= 0x8000; // BFARVALID
        bfar = addr;
    }

    // The specific handler runs if it is enabled and allowed to interrupt.
    int exc = cause >= kBreakpoint ? 3 : cause >= kUndefinedCode ? 6 : cause >= kFetchError ? 5 : 4;
    if (exc != 3 && (shcsr >> (12 + exc) & 1) && groupPriority(prio[exc]) < priority)
    {
        setPending(exc, true);
        return;
    }
    if (priority <= -1)
    {
        fprintf(stderr, "[cpu] lockup: fault inside the HardFault handler\n");
        lockedUp = true;
        stopRequested = true;
        requestAttention();
        return;
    }
    hfsr |= cause == kBreakpoint ? 1u << 31 : 1u << 30;
    setPending(3, true);
}

//---------------------------------------------------------------- SysTick

void Cpu::updateSystick()
{
    uint64_t period = (uint64_t)systRvr + 1;
    while (systNext <= cycles)
        systNext += period;
    systCsr |= 1u << 16;
    if (systCsr & 2)
        setPending(15, true);
}

//---------------------------------------------------------------- memory, slow path

uint8_t* Cpu::hostPointer(uint32_t a, uint32_t length)
{
    auto in = [&](uint32_t base, uint32_t size) {
        return a >= base && a - base < size && length <= size - (a - base);
    };
    if (in(0, kFlashSize))
        return &flash[a];
    if (in(kSramBase, kSramSize))
        return &sram[a - kSramBase];
    if (in(kSdramBase, kSdramSize))
        return &sdram[a - kSdramBase];
    return nullptr;
}

void Cpu::invalidateCode(uint32_t a, uint32_t length)
{
    // Start one halfword early: a 32-bit instruction may reach into the range.
    uint32_t first = a >= 2 ? (a - 2) & ~1u : 0;
    for (uint32_t x = first; x < a + length; x += 2)
    {
        CodePage* page = code[x >> 16].get();
        if (!page || !page->used[(x & 0xFFFF) >> 8])
        {
            x |= 0xFE; // nothing decoded in these 256 bytes
            continue;
        }
        // Only the handler goes: the op may belong to the store that is running.
        page->ops[(x & 0xFFFF) >> 1].handler = 0;
    }
}

// Unaligned accesses never work outside of memory.
static bool isDevice(uint32_t a) { return (a >= 0x40000000 && a < 0x60000000) || a >= 0xA0000000; }

uint32_t Cpu::readSlow(uint32_t a, int size)
{
    uint32_t top = a >> 24;
    // SRAM bit-band alias
    if (top == 0x22 || top == 0x23)
    {
        uint32_t byte = 0x20000000 + ((a & 0x1FFFFFF) >> 5);
        return (read<uint8_t>(byte) >> ((a >> 2) & 7)) & 1;
    }
    // Peripheral bit-band alias
    if (top == 0x42 || top == 0x43)
    {
        uint32_t word = 0x40000000 + (((a & 0x1FFFFFF) >> 5) & ~3u);
        return (io->ioRead(word, 4) >> ((a >> 2) & 31)) & 1;
    }
    if ((a >> 12) == 0xE000E || (a >> 12) == 0xE0001)
    {
        uint32_t v = scsRead(a & ~3u) >> ((a & 3) * 8);
        return size == 4 ? v : v & ((1u << (size * 8)) - 1);
    }
    cycles += 2; // peripheral bridge wait states
    if ((a & (size - 1)) && isDevice(a))
    {
        fault("unaligned access to a peripheral", a, kUnaligned);
        return 0;
    }
    return io->ioRead(a, size);
}

void Cpu::writeSlow(uint32_t a, uint32_t v, int size)
{
    if (size == 1)
        v &= 0xFF;
    else if (size == 2)
        v &= 0xFFFF;
    if (!watches.empty()) [[unlikely]]
        checkWatches(a, size);

    // RAM page that also holds decoded code
    if (a >= 0x10000000 && readMap[a >> 16])
    {
        invalidateCode(a, size);
        memcpy(readMap[a >> 16] + (a & 0xFFFF), &v, size);
        return;
    }
    uint32_t top = a >> 24;
    if (top == 0x22 || top == 0x23)
    {
        uint32_t byte = 0x20000000 + ((a & 0x1FFFFFF) >> 5);
        uint8_t mask = 1 << ((a >> 2) & 7);
        uint8_t old = read<uint8_t>(byte);
        write<uint8_t>(byte, (v & 1) ? old | mask : old & ~mask);
        return;
    }
    if (top == 0x42 || top == 0x43)
    {
        uint32_t word = 0x40000000 + (((a & 0x1FFFFFF) >> 5) & ~3u);
        uint32_t mask = 1u << ((a >> 2) & 31);
        uint32_t old = io->ioRead(word, 4);
        io->ioWrite(word, (v & 1) ? old | mask : old & ~mask, 4);
        return;
    }
    if ((a >> 12) == 0xE000E || (a >> 12) == 0xE0001)
    {
        if (a >= 0xE000E400 && a < 0xE000E400 + (uint32_t)(kNumExceptions - 16))
        {
            // Kinetis implements the upper four priority bits.
            for (int i = 0; i < size; i++)
            {
                uint32_t n = a - 0xE000E400 + i + 16;
                if (n < (uint32_t)kNumExceptions)
                    prio[n] = (v >> (i * 8)) & 0xF0;
            }
            requestAttention();
            return;
        }
        if (size != 4 && a != 0xE000EF00)
        {
            uint32_t shift = (a & 3) * 8;
            uint32_t mask = ((1u << (size * 8)) - 1) << shift;
            v = (scsRead(a & ~3u) & ~mask) | (v << shift);
        }
        scsWrite(a & ~3u, v);
        return;
    }
    cycles += 1;
    if ((a & (size - 1)) && isDevice(a))
    {
        fault("unaligned access to a peripheral", a, kUnaligned);
        return;
    }
    storing = true;
    io->ioWrite(a, v, size);
    storing = false;
}

//---------------------------------------------------------------- system control space

static uint32_t packBits(const bool* bits, int first)
{
    uint32_t v = 0;
    for (int i = 0; i < 32 && first + i < Cpu::kNumExceptions; i++)
        v |= bits[first + i] ? 1u << i : 0;
    return v;
}

uint32_t Cpu::scsRead(uint32_t a)
{
    // An instruction may read the timer in the very cycle it runs out.
    if (cycles >= systNext)
        updateSystick();
    switch (a)
    {
        case 0xE0001000: return dwtCtrl;
        case 0xE0001004: return (dwtCtrl & 1) ? (uint32_t)(cycles - dwtBase) : (uint32_t)dwtBase;
        case 0xE000E004: return (kNumExceptions - 16 + 31) / 32 - 1;
        case 0xE000E008: return actlr;
        case 0xE000E010:
        {
            uint32_t v = systCsr;
            systCsr &= ~(1u << 16);
            return v;
        }
        case 0xE000E014: return systRvr;
        case 0xE000E018: return systNext == kNever ? 0 : (uint32_t)((systNext - cycles) % ((uint64_t)systRvr + 1));
        case 0xE000E01C: return 0x80000000;
        case 0xE000ED00: return 0x410FC241; // Cortex-M4 r0p1
        case 0xE000ED04:
        {
            int p;
            int next = findPending(p);
            bool isr = false;
            for (int i = 16; i < kNumExceptions; i++)
                isr |= pending[i];
            int nested = 0;
            for (bool b : active)
                nested += b;
            return ipsr | (nested <= 1 ? 1u << 11 : 0) | (next << 12) | (isr ? 1u << 22 : 0) | (pending[15] ? 1u << 26 : 0) |
                   (pending[14] ? 1u << 28 : 0);
        }
        case 0xE000ED08: return vtor;
        case 0xE000ED0C: return 0xFA050000 | (aircr & 0x700);
        case 0xE000ED10: return scr;
        case 0xE000ED14: return ccr;
        case 0xE000ED18: return prio[4] | prio[5] << 8 | prio[6] << 16;
        case 0xE000ED1C: return (uint32_t)prio[11] << 24;
        case 0xE000ED20: return (uint32_t)prio[14] << 16 | (uint32_t)prio[15] << 24;
        case 0xE000ED24:
            return shcsr | active[4] << 0 | active[5] << 1 | active[6] << 3 | active[11] << 7 | active[12] << 8 |
                   active[14] << 10 | active[15] << 11 | pending[6] << 12 | pending[4] << 13 | pending[5] << 14 |
                   pending[11] << 15;
        case 0xE000ED28: return cfsr;
        case 0xE000ED2C: return hfsr;
        case 0xE000ED34: return mmfar;
        case 0xE000ED38: return bfar;
        case 0xE000ED88: return cpacr;
        case 0xE000EDFC: return demcr;
        case 0xE000EF34: return fpccr;
        case 0xE000EF38: return fpcar;
        case 0xE000EF3C: return fpdscr;
        case 0xE000EF40: return 0x10110021;
        case 0xE000EF44: return 0x11000011;
        default: break;
    }
    uint32_t off = a - 0xE000E000;
    int first = 16 + (off & 0x7F) * 8;
    if (first < kNumExceptions)
    {
        if (off >= 0x100 && off < 0x180)
            return packBits(enabled, first);
        if (off >= 0x180 && off < 0x200)
            return packBits(enabled, first);
        if (off >= 0x200 && off < 0x300)
            return packBits(pending, first);
        if (off >= 0x300 && off < 0x380)
            return packBits(active, first);
    }
    if (off >= 0x400 && off < 0x400u + kNumExceptions - 16)
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++)
            if (off - 0x400 + i + 16 < (uint32_t)kNumExceptions)
                v |= (uint32_t)prio[off - 0x400 + i + 16] << (i * 8);
        return v;
    }
    return 0;
}

void Cpu::scsWrite(uint32_t a, uint32_t v)
{
    requestAttention();
    switch (a)
    {
        case 0xE0001000:
            if ((v & 1) && !(dwtCtrl & 1))
                dwtBase = cycles - dwtBase;
            else if (!(v & 1) && (dwtCtrl & 1))
                dwtBase = cycles - dwtBase;
            dwtCtrl = v | 0x40000000;
            return;
        case 0xE0001004: dwtBase = (dwtCtrl & 1) ? cycles - v : v; return;
        case 0xE000E008: actlr = v & 0x307; return;
        case 0xE000E010:
        {
            bool was = systCsr & 1;
            systCsr = (systCsr & (1u << 16)) | (v & 7);
            if ((v & 1) && !was)
                systNext = cycles + systRvr + 1;
            else if (!(v & 1))
                systNext = kNever;
            return;
        }
        case 0xE000E014: systRvr = v & 0xFFFFFF; return;
        case 0xE000E018:
            systCsr &= ~(1u << 16);
            if (systCsr & 1)
                systNext = cycles + systRvr + 1;
            return;
        case 0xE000ED04:
            if (v & (1u << 28))
                setPending(14, true);
            if (v & (1u << 27))
                setPending(14, false);
            if (v & (1u << 26))
                setPending(15, true);
            if (v & (1u << 25))
                setPending(15, false);
            return;
        case 0xE000ED08: vtor = v & 0xFFFFFF80; return;
        case 0xE000ED0C:
            if ((v >> 16) == 0x5FA)
            {
                aircr = v & 0x700;
                if (v & 4)
                    io->systemReset();
            }
            return;
        case 0xE000ED10: scr = v; return;
        case 0xE000ED14: ccr = v; return;
        case 0xE000ED18:
            prio[4] = v & 0xF0;
            prio[5] = (v >> 8) & 0xF0;
            prio[6] = (v >> 16) & 0xF0;
            return;
        case 0xE000ED1C: prio[11] = (v >> 24) & 0xF0; return;
        case 0xE000ED20:
            prio[14] = (v >> 16) & 0xF0;
            prio[15] = (v >> 24) & 0xF0;
            return;
        case 0xE000ED24: shcsr = v & 0x70000; return; // the enable bits
        case 0xE000ED28: cfsr &= ~v; return;
        case 0xE000ED2C: hfsr &= ~v; return;
        case 0xE000ED88:
            cpacr = v;
            fpuReady = false;
            return;
        case 0xE000EDFC: demcr = v; return;
        case 0xE000EF00: setPending(16 + (v & 0x1FF), true); return;
        case 0xE000EF34:
            fpccr = v;
            fpuReady = false;
            return;
        case 0xE000EF38: fpcar = v; return;
        case 0xE000EF3C: fpdscr = v; return;
        default: break;
    }
    uint32_t off = a - 0xE000E000;
    int first = 16 + (off & 0x7F) * 8;
    if (off >= 0x100 && off < 0x300)
    {
        for (int i = 0; i < 32 && first + i < kNumExceptions; i++)
        {
            if (!((v >> i) & 1))
                continue;
            int e = first + i;
            if (off < 0x180)
                enabled[e] = true;
            else if (off < 0x200)
                enabled[e] = false;
            else if (off < 0x280)
                setPending(e, true);
            else if (!level[e])
                setPending(e, false);
        }
    }
}
