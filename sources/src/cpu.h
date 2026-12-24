// Cortex-M4F core: registers, exceptions, NVIC, SysTick and memory map.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <xmmintrin.h>

struct Cpu;
struct Op;
void decodeAndRun(Cpu&, const Op&, uint32_t pc);
int32_t breakpointHandler(); // Op::handler of an instruction with a breakpoint

// One predecoded instruction. The cache holds one slot per halfword of code,
// so the size matters: a busy main loop has to fit into the host's L2 cache.
struct Op
{
    int32_t handler = 0; // RunFn relative to decodeAndRun; 0: not decoded yet
    uint32_t imm = 0;
    uint8_t rd = 0, rn = 0, rm = 0, ra = 0;
    uint8_t len = 0; // 2 or 4 bytes
    uint8_t s = 0;   // flag update: 0 never, 1 always, 2 only outside IT blocks
    uint8_t sh = 0;  // shift amount
    uint8_t aux = 0; // shift type, immediate carry mode or per-op detail

    // Executes the instruction at pc and goes on until the deadline.
    using RunFn = void (*)(Cpu&, const Op&, uint32_t pc);
    RunFn run() const { return (RunFn)((intptr_t)&decodeAndRun + handler); }
};
static_assert(sizeof(Op) == 16);
// Executes just one instruction.
using StepFn = void (*)(Cpu&, const Op&);
// Everything outside of RAM and flash is served by the SoC model.
struct IoBus
{
    virtual ~IoBus() = default;
    virtual uint32_t ioRead(uint32_t addr, int size) = 0;
    virtual void ioWrite(uint32_t addr, uint32_t value, int size) = 0;
    // Called when the cycle counter reaches Cpu::nextEvent.
    virtual void runEvents() = 0;
    virtual void systemReset() = 0;
};

// Reasons for a fault, as bits of the CFSR
enum FaultCause : uint32_t
{
    kExecuteNever = 1 << 0,
    kFetchError = 1 << 8,
    kDataError = 1 << 9,
    kLateWriteError = 1 << 10, // a buffered write; the program has moved on
    kUnstackError = 1 << 11,
    kStackError = 1 << 12,
    kUndefinedCode = 1 << 16,
    kInvalidState = 1 << 17,
    kInvalidReturn = 1 << 18,
    kNoCoprocessor = 1 << 19,
    kUnaligned = 1 << 24,
    kDivideByZeroTrap = 1 << 25,
    // not in the CFSR
    kBreakpoint = 1u << 30,
    kBlockedSvc = 1u << 31
};

// The exception flags of guest floating point live in the MXCSR while the
// core runs. Everything else that calculates meanwhile has to keep them out.
struct HostFloat
{
    unsigned saved = _mm_getcsr();
    ~HostFloat() { _mm_setcsr(saved); }
};

struct Cpu
{
    static constexpr uint32_t kFlashSize = 0x100000;
    static constexpr uint32_t kSramBase = 0x1FFF0000;
    static constexpr uint32_t kSramSize = 0x40000;
    static constexpr uint32_t kSdramBase = 0x70000000;
    static constexpr uint32_t kSdramSize = 0x1000000;
    static constexpr int kNumExceptions = 16 + 116;
    static constexpr uint64_t kNever = ~0ull;

    // --- architectural state ---
    uint32_t r[16] = {}; // r[15] reads as the current instruction address + 4
    uint32_t npc = 0;    // address of the next instruction
    uint32_t flagN = 0;  // N is bit 31
    uint32_t flagZ = 1;  // Z is set when this is 0
    uint32_t flagC = 0;  // 0 or 1
    uint32_t flagV = 0;  // 0 or 1
    uint32_t flagQ = 0;  // 0 or 1
    uint32_t ge = 0;     // four GE bits
    uint32_t itstate = 0;
    uint32_t sMask = 3;
    uint32_t spOther = 0; // the stack pointer that is not selected right now
    uint32_t ipsr = 0;
    uint32_t control = 0;
    uint32_t primask = 0, faultmask = 0, basepri = 0;
    union
    {
        uint32_t s[32];
        float f[32];
    };
    uint32_t fpscr = 0;
    bool exclusive = false;

    // --- time, in core clock cycles ---
    uint64_t cycles = 0;
    uint64_t deadline = 0;
    uint64_t nextEvent = kNever;
    uint64_t instructions = 0;
    bool sleeping = false;
    bool waitingForEvent = false; // asleep because of WFE, not WFI
    bool eventSeen = false;       // the event register of WFE and SEV
    bool lockedUp = false;        // a fault nobody could handle; only a reset helps
    bool stopRequested = false;
    uint64_t faultCount = 0;
    uint64_t sleepCycles = 0; // part of cycles spent in WFI and WFE
    // The rest of cycles by exception number, 0 for the main program. Only
    // counted, for the debugger; what ran since chargedUntil is not in it yet.
    uint64_t exceptionCycles[kNumExceptions] = {}, chargedUntil = 0;
    int chargedException() const { return ipsr < (uint32_t)kNumExceptions ? (int)ipsr : 0; }
    void chargeCycles()
    {
        exceptionCycles[chargedException()] += cycles - chargedUntil;
        chargedUntil = cycles;
    }

    // --- system control space ---
    uint32_t vtor = 0, cpacr = 0, shcsr = 0, ccr = 0x200, aircr = 0, scr = 0;
    uint32_t cfsr = 0, hfsr = 0, mmfar = 0, bfar = 0, actlr = 0;
    uint32_t fpccr = 0xC0000000, fpcar = 0, fpdscr = 0;
    uint32_t systCsr = 0, systRvr = 0;
    uint64_t systNext = kNever; // cycle of the next SysTick wrap
    uint32_t demcr = 0, dwtCtrl = 0x40000000;
    uint64_t dwtBase = 0;
    uint8_t prio[kNumExceptions] = {};
    bool pending[kNumExceptions] = {};
    bool enabled[kNumExceptions] = {};
    bool active[kNumExceptions] = {};
    bool level[kNumExceptions] = {}; // interrupt line currently asserted
    int numPending = 0;

    // --- memory ---
    std::vector<uint8_t> flash, sram, sdram;
    std::vector<uint8_t*> readMap;  // per 64 KB page, null means slow path
    std::vector<uint8_t*> writeMap; // ditto
    IoBus* io = nullptr;

    Cpu();
    void reset();
    void run(uint64_t untilCycle);
    void requestAttention() { deadline = 0; }

    // Interrupt lines. irq is the IRQ number, without the 16 system exceptions.
    void setIrqLevel(int irq, bool asserted);
    void pulseIrq(int irq) { setPending(irq + 16, true); }
    void setPending(int exc, bool value);
    int executionPriority() const;
    int groupPriority(int p) const;

    uint32_t xpsr() const;
    void setApsr(uint32_t value);
    void fault(const char* what, uint32_t addr, uint32_t cause = kDataError);

    // Set while a DMA engine uses the memory functions: its errors are not the core's.
    struct DmaScope
    {
        Cpu& c;
        bool saved;
        explicit DmaScope(Cpu& c) : c(c), saved(c.dmaAccess) { c.dmaAccess = true; }
        ~DmaScope() { c.dmaAccess = saved; }
    };
    bool dmaAccess = false;

    // --- floating point ---
    bool fpuReady = false; // enabled, and the context already counts as active
    bool prepareFpu();     // false after raising a fault
    void collectFpuFlags();
    static void clearFpuFlags() { _mm_setcsr(0x1F80); }

    // --- memory access ---
    template<typename T>
    T read(uint32_t a)
    {
        if (uint8_t* p = readMap[a >> 16]) [[likely]]
        {
            T v;
            memcpy(&v, p + (a & 0xFFFF), sizeof(T));
            return v;
        }
        return (T)readSlow(a, sizeof(T));
    }
    template<typename T>
    void write(uint32_t a, T v)
    {
        if (uint8_t* p = writeMap[a >> 16]) [[likely]]
        {
            memcpy(p + (a & 0xFFFF), &v, sizeof(T));
            return;
        }
        writeSlow(a, v, sizeof(T));
    }
    // Copies that may be used by DMA engines and debug code.
    uint8_t* hostPointer(uint32_t a, uint32_t length);
    void invalidateCode(uint32_t a, uint32_t length);

    // --- debugger (debug.h) ---
    // Costs nothing while nothing is set: a breakpoint replaces the handler of
    // its predecoded instruction, a watched page loses its fast write path.
    enum class DebugStop : uint8_t
    {
        kNone,
        kBreakpoint, // before the instruction at npc
        kStep,       // singleStep: after one instruction
        kWatch       // after the instruction (or DMA transfer) that wrote
    };
    DebugStop debugStop = DebugStop::kNone; // why the last run() ended early
    bool singleStep = false;
    struct Watch
    {
        uint32_t address, length;
    };
    struct WatchHit
    {
        uint32_t address, pc;
        bool dma;
    } watchHit = {};
    void setBreakpoint(uint32_t address, bool on);
    bool hasBreakpoint(uint32_t address) const;
    void setWatches(const std::vector<Watch>& list);
    void checkWatches(uint32_t address, uint32_t length);
    // Lets the instruction at npc run once although it has a breakpoint.
    void passBreakpoint() { passOnce = hasBreakpoint(currentPc()) ? currentPc() : 1; }
    // The instruction that runs next, also when the last one failed and is taken back.
    uint32_t currentPc() const { return undoPending ? undo.pc : npc; }
    // For the handler of a breakpoint: true when it has to stop here.
    bool stopAtBreakpoint(uint32_t pc);
    void runDecoded(uint32_t pc, const Op& op) { code[pc >> 16]->steps[(pc & 0xFFFF) >> 1](*this, op); }
    // A register of the system control space, without the side effects of a read.
    uint32_t peekSystem(uint32_t address);

    void branchTo(uint32_t target); // BX-style: handles EXC_RETURN and bit 0

    // --- decoded code ---
    struct CodePage
    {
        Op ops[0x8000 + 2]; // the last two stay blank and lead on to the next page
        StepFn steps[0x8000] = {};
        bool used[256] = {}; // per 256 bytes: something was decoded from here
    };
    std::vector<Op*> codeMap; // per 64 KB page; unused pages share a blank one
    const Op& fetch(uint32_t addr);

  private:
    std::unique_ptr<CodePage> code[65536];
    std::unique_ptr<CodePage> blank;
    std::vector<uint32_t> breakpoints;
    std::vector<Watch> watches;
    uint32_t passOnce = 1; // no instruction has an odd address

    friend struct Exec;
    uint32_t readSlow(uint32_t a, int size);
    void writeSlow(uint32_t a, uint32_t v, int size);
    uint32_t scsRead(uint32_t a);
    void scsWrite(uint32_t a, uint32_t v);
    int findPending(int& outPriority) const;
    void serviceExceptions();
    void exceptionEntry(int exc);
    void exceptionReturn(uint32_t excReturn);
    void updateSystick();
    void swapStacks(bool usePsp);
    bool usingPsp = false;

    // State from before the instruction that failed
    struct Snapshot
    {
        uint32_t r[15], s[32], pc, itstate;
    };
    Snapshot undo = {};
    bool undoPending = false;
    bool storing = false, stacking = false, unstacking = false;
    uint32_t itCurrent = 0; // IT state the running instruction was started with
    bool thumb = true;      // the T bit; only ever false on the way into a fault
};

StepFn decode(Cpu& c, uint32_t addr, Op& op);
bool condition(const Cpu& c, uint32_t cond);
