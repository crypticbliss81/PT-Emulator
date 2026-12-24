// Compares the disassembler of the debugger with llvm-objdump.
//   disasm_test --opcodes <out.bin>              all 16-bit codes and a sample of the 32-bit ones
//   disasm_test --firmware <in.ptf> <out.bin>    the flash of a firmware
//   disasm_test --compare <in.bin> <objdump.txt> compares with the listing of that file
// Skipped are codes that llvm-objdump does not know, instructions of coprocessors
// the core does not have, and IT blocks for the condition that does not exist.
// Everything else has to read the same, and nothing may be missing here. LLVM
// writes some numbers in decimal; they are compared by value.
#include "../src/disasm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

static std::string readAll(const char* path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
static bool writeAll(const char* path, const std::string& data)
{
    std::ofstream f(path, std::ios::binary);
    f.write(data.data(), (std::streamsize)data.size());
    return f.good();
}
static void put16(std::string& s, uint32_t v)
{
    s += (char)v;
    s += (char)(v >> 8);
}
// One space between the words, without the comments and symbols of objdump
static std::string normal(std::string s)
{
    for (const char* cut : { " @", "\t@", " <", "\t<" })
        if (size_t at = s.find(cut); at != std::string::npos && s.compare(at + 1, 9, "<unknown>") != 0)
            s.resize(at);
    std::string out;
    for (char c : s)
    {
        if (c == '\t' || c == ' ' || c == '\r')
        {
            if (!out.empty() && out.back() != ' ')
                out += ' ';
        }
        else
            out += c;
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    // "#0x10" and "#16" become the same
    std::string numbers;
    for (size_t i = 0; i < out.size();)
    {
        size_t digits = i + 1 + (i + 1 < out.size() && out[i + 1] == '-');
        if (out[i] == '#' && digits < out.size() && isdigit((unsigned char)out[digits]) && out.find("e+", i) == std::string::npos &&
            out.find("e-", i) == std::string::npos)
        {
            char* end;
            unsigned long long v = strtoull(out.c_str() + digits, &end, 0);
            numbers += out.substr(i, digits - i) + std::to_string(v);
            i = (size_t)(end - out.c_str());
        }
        else
            numbers += out[i++];
    }
    return numbers;
}

// Fields that contradict each other: LLVM prints something, the core faults or
// (for the reversing instructions with two different sources) nobody can tell.
static bool undefinedHere(uint16_t h1, uint16_t h2)
{
    uint32_t lsb = (h2 >> 12 & 7) << 2 | (h2 >> 6 & 3), last = h2 & 31;
    if ((h1 & 0xFBD0) == 0xF340 && !(h2 & 0x8000)) // SBFX past bit 31, BFI that ends before it begins
        return h1 & 0x20 ? last < lsb : lsb + last > 31;
    if ((h1 & 0xFE00) == 0xEC00 && !(h2 & 0xFF)) // a floating point list without registers
        return true;
    return ((h1 & 0xFFF0) == 0xFA90 || (h1 & 0xFFF0) == 0xFAB0) && (h1 & 15) != (h2 & 15);
}

int main(int argc, char** argv)
{
    std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "--opcodes" && argc == 3)
    {
        std::string out;
        uint32_t seed = 12345;
        auto random = [&] { return (seed = seed * 1664525 + 1013904223) >> 16; };
        for (uint32_t h = 0; h < 0xE800; h++)
        {
            put16(out, h);
            put16(out, 0xBF00); // NOP, also ends what an IT instruction began
            if ((h & 0xFF00) == 0xBF00)
                for (int i = 0; i < 3; i++)
                    put16(out, 0xBF00);
        }
        for (uint32_t h1 = 0xE800; h1 < 0x10000; h1++)
            for (int i = 0; i < 32; i++)
            {
                put16(out, h1);
                put16(out, i < 8 ? (random() & 0x0FFF) | 0xF000 : random());
            }
        return writeAll(argv[2], out) ? 0 : 1;
    }
    if (mode == "--firmware" && argc == 4)
    {
        std::istringstream in(readAll(argv[2]));
        std::string line, out;
        uint32_t base = 0;
        while (std::getline(in, line))
        {
            if (line.size() < 11 || line[0] != ':')
                continue;
            auto byte = [&](size_t i) { return (uint32_t)strtoul(line.substr(1 + i * 2, 2).c_str(), nullptr, 16); };
            uint32_t count = byte(0), offset = byte(1) << 8 | byte(2), type = byte(3);
            if (type == 4)
                base = byte(4) << 24 | byte(5) << 16;
            else if (type == 2)
                base = (byte(4) << 8 | byte(5)) << 4;
            else if (type == 0)
                for (uint32_t i = 0; i < count; i++)
                {
                    uint32_t a = base + offset + i;
                    if (a >= 0x100000)
                        return 1;
                    if (out.size() <= a)
                        out.resize(a + 1, '\xFF');
                    out[a] = (char)byte(4 + i);
                }
        }
        return writeAll(argv[3], out) ? 0 : 1;
    }
    if (mode != "--compare" || argc != 4)
        return 2;
    std::string data = readAll(argv[2]);
    std::ifstream listing(argv[3]);
    std::string line;
    uint8_t it = 0;
    uint64_t same = 0, skipped = 0, different = 0, gaps = 0;
    uint32_t next = 0;
    int unsure = 0; // instructions after a gap or an unknown code, which may be in an IT block
    std::map<std::string, int> shown; // a few examples for each mnemonic
    bool code = false;
    while (std::getline(listing, line))
    {
        if (line.starts_with("Disassembly of section"))
            code = line.starts_with("Disassembly of section .text:");
        if (!code || line.empty() || line[0] != ' ')
            continue;
        char* end;
        uint32_t pc = (uint32_t)strtoul(line.c_str(), &end, 16);
        if (*end != ':' || end == line.c_str() || pc + 2 > data.size())
            continue;
        auto half = [&](uint32_t a) { return a + 2 <= data.size() ? (uint16_t)((uint8_t)data[a] | (uint8_t)data[a + 1] << 8) : (uint16_t)0; };
        if (unsure && half(pc) >= 0x40) // LLVM does not count LSLS #0 as part of a block
            unsure--;
        if (pc != next)
        {
            unsure = 5;
            it = 0; // objdump went on elsewhere
            if (pc > next && next)
                gaps++;
        }
        std::string expected = normal(end + 1);
        uint8_t before = it;
        Disassembled d = disassemble(pc, half(pc), half(pc + 2), it);
        next = pc + (uint32_t)d.length;
        if (expected.find("<unknown>") != std::string::npos)
        {
            unsure = 5;
            skipped++;
            continue;
        }
        static const char* const kForeign[] = { "cdp", "mcr", "mrc", "mrrc", "ldc", "stc", "__brkdiv0", "trap" }; // the last two are names of UDF codes
        bool foreign = expected.find("<und>") != std::string::npos;
        for (const char* name : kForeign)
            foreign |= expected.starts_with(name);
        foreign |= (expected.starts_with("vmrs") || expected.starts_with("vmsr")) && expected.find("fpscr") == std::string::npos;
        if (foreign)
        {
            unsure = 5;
            skipped++;
            continue;
        }
        if (before && expected.starts_with("it"))
            unsure = 6; // an IT block inside of another: only data looks like that
        if (normal(d.text) == expected)
        {
            same++;
            continue;
        }
        // Data between the code can look like an IT instruction; the two then go
        // different ways. The condition is all that may differ.
        bool onlyCondition = false;
        for (int cond = 0; cond < 15 && !onlyCondition; cond++)
        {
            uint8_t other = cond == 14 ? 0 : (uint8_t)(cond << 4 | 8);
            onlyCondition = unsure && normal(disassemble(pc, half(pc), half(pc + 2), other).text) == expected;
        }
        // LSLS #0 in an IT block is unpredictable; LLVM leaves the condition out.
        onlyCondition |= before && half(pc) < 0x40;
        if (onlyCondition || undefinedHere(half(pc), half(pc + 2)))
        {
            if (onlyCondition)
                unsure = 6; // the two still disagree about the block
            skipped++;
            continue;
        }
        different++;
        std::string key = expected.substr(0, expected.find(' ')) + (d.known ? "" : " (missing)");
        if (shown[key]++ < 2)
            printf("%08x: %04x %04x  llvm \"%s\", here \"%s\"\n", pc, half(pc), half(pc + 2), expected.c_str(), normal(d.text).c_str());
    }
    printf("%llu instructions equal, %llu different, %llu skipped, %llu gaps\n", (unsigned long long)same,
           (unsigned long long)different, (unsigned long long)skipped, (unsigned long long)gaps);
    return different || same < 1000 ? 1 : 0;
}
