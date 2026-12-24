// The debugger without its window: stopping and stepping the machine, and a
// picture of its state for the window to draw. Everything here belongs to the
// thread that runs the machine; the window asks for things with Machine::post.
#pragma once
#include "disasm.h"
#include "soc.h"

#include <atomic>
#include <string>
#include <vector>

// What the window wants to see
struct DebugView
{
    uint32_t codeAddress = 0;
    int codeLines = 32;
    int codeScroll = 0;     // lines to move from codeAddress first, up or down
    bool followPc = true;   // once: move to the program counter when it is not on view
    uint32_t memoryAddress = Cpu::kSramBase;
    uint32_t memoryLength = 256;
};

struct DebugSnapshot
{
    bool paused = false;
    std::string reason; // why it stopped
    uint32_t pc = 0;    // the instruction that runs next
    uint32_t r[15] = {}, xpsr = 0, msp = 0, psp = 0;
    uint32_t control = 0, primask = 0, basepri = 0, faultmask = 0, exception = 0;
    uint32_t s[32] = {}, fpscr = 0;
    uint32_t cfsr = 0, hfsr = 0, mmfar = 0, bfar = 0;
    uint64_t cycles = 0, instructions = 0, sleepCycles = 0, faults = 0;

    struct Line
    {
        uint32_t address = 0;
        int length = 2;
        uint16_t code[2] = {};
        bool readable = false, breakpoint = false;
        Disassembled instruction;
        std::string note; // the value of a literal, for example
    };
    uint32_t codeAddress = 0; // of the first line
    std::vector<Line> code;

    uint32_t memoryAddress = 0;
    std::vector<int16_t> memory; // -1: nothing there that can be read safely
    std::vector<Soc::IcState> ics;
    std::vector<uint64_t> exceptionCycles; // by exception number, without sleep; 0: the main program
    uint32_t listWords = 0, listPeak = 0;  // of the display list
    std::vector<uint32_t> breakpoints;
    std::vector<Cpu::Watch> watches;
};

class Debugger
{
  public:
    // A new machine takes the place of the old one and runs; breakpoints stay.
    void attach(Soc& soc);

    // Runs the machine like Soc::run, until something stops it. False while paused.
    bool run(Soc& soc, uint64_t cycles);
    bool paused() const { return isPaused; }

    void pause(Soc& soc, const std::string& why = "paused");
    void resume(Soc& soc);
    void stepInto(Soc& soc);
    void stepOver(Soc& soc); // a call runs to its end
    void stepOut(Soc& soc);  // runs until this function returns
    void runTo(Soc& soc, uint32_t address);

    void toggleBreakpoint(Soc& soc, uint32_t address);
    // Stops when something is written there: by the program, by DMA or by the SD controller
    void toggleWatch(Soc& soc, uint32_t address, uint32_t length);
    void clearStops(Soc& soc);

    DebugView view; // set by the window; snapshot() moves it along
    void snapshot(Soc& soc, DebugSnapshot& out);

  private:
    std::atomic<bool> isPaused{ false };
    std::string reason;
    std::vector<uint32_t> breakpoints;
    std::vector<Cpu::Watch> watches;

    static constexpr uint32_t kNowhere = 1;
    uint32_t temporary = kNowhere; // of "run to" and "step over"
    uint32_t callerSp = 0;         // step over: a deeper call of the same function goes on
    bool goingOut = false;         // step out: single steps that count calls and returns
    int depth = 0;
    uint32_t outException = 0;

    void setTemporary(Soc& soc, uint32_t address);
    void stopped(Soc& soc);
    uint32_t moveLines(Soc& soc, uint32_t address, int lines);
    bool readHalf(Soc& soc, uint32_t address, uint16_t& value);
};
