// Thumb-2 disassembler for the Cortex-M4F, for the debugger. The text follows
// the syntax of llvm-objdump, which tests/disasm_test.cpp compares it with.
#pragma once
#include <cstdint>
#include <string>

struct Disassembled
{
    std::string text;    // e.g. "ldr.w\tr0, [r1, #0x4]" with a tab after the mnemonic
    int length = 2;      // 2 or 4 bytes
    bool known = false;  // false: not an instruction of this core
    enum Kind : uint8_t
    {
        kPlain,
        kBranch, // target is where it may go
        kCall,   // BL, BLX
        kReturn  // BX LR, POP {PC} and the like
    } kind = kPlain;
    bool hasTarget = false; // a branch destination, or the address of a literal
    bool literal = false;
    uint32_t target = 0;
};

// it: the IT state in front of the instruction, updated for the next one.
// Start with 0 outside of an IT block.
Disassembled disassemble(uint32_t pc, uint16_t h1, uint16_t h2, uint8_t& it);

inline bool isWideInstruction(uint16_t h1) { return (h1 >> 11) >= 29; }
