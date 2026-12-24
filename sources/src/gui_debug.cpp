// The window of the debugger; see gui_debug.h. Everything is drawn from the
// last snapshot; the machine itself is only touched through DebugHost::post.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define UNICODE
#define _UNICODE
#include "gui_debug.h"

#include <windowsx.h>

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace
{
enum Command
{
    kRun = 100,
    kInto,
    kOver,
    kOut,
    kToCursor,
    kRestart,
    kBreakpoint,
    kWatchByte,
    kWatchWord,
    kClear,
    kShowPc,
    kShowTarget,
    kTargetMemory,
    kFollowWord,
    kCodeEdit,
    kMemoryEdit,
    kOpenDebugger,
    kOpenLoad,
    kMemoryStack = 200,
    kMemoryRegion = 201
};
struct Region
{
    const wchar_t* name;
    uint32_t address;
};
const Region kRegions[] = { { L"&Flash (00000000)", 0 },
                            { L"&EEPROM (14000000)", 0x14000000 },
                            { L"S&RAM (1FFF0000)", Cpu::kSramBase },
                            { L"&Peripheral registers (40000000)", 0x40000000 },
                            { L"S&DRAM (70000000)", Cpu::kSdramBase },
                            { L"System &control (E000E000)", 0xE000E000 } };

constexpr COLORREF kBack = RGB(24, 25, 28), kHead = RGB(44, 46, 52), kText = RGB(214, 216, 220), kDim = RGB(128, 132, 140),
                   kAccent = RGB(255, 176, 64), kStop = RGB(224, 72, 72), kPcLine = RGB(70, 62, 30),
                   kSelected = RGB(48, 56, 72), kGood = RGB(120, 200, 130), kBar = RGB(76, 144, 226),
                   kTrack = RGB(38, 40, 45);

HWND window, codeEdit, memoryEdit, loadWindow;
HFONT font;
HBRUSH editBrush;
HACCEL accelerators, loadAccelerators;
HMENU runMenu;
int cw = 8, ch = 16; // size of a character
DebugHost host;
DebugSnapshot now, before; // before: the last one that differs in its registers, to mark changes
bool haveSnapshot = false;
uint32_t selectedCode = 1, selectedByte = Cpu::kSramBase;
int icScroll = 0;

// Rates come from two snapshots about a second of machine time apart.
struct Rate
{
    double perSecond = 0, busy = 0;
};
std::vector<Soc::IcState> rateStart;
uint64_t rateCycles = 0;
std::vector<Rate> rates;

RECT codeArea, registerArea, memoryArea, icArea, statusArea; // with their heading lines

// The load has a window of its own; both windows draw from the same snapshots.
RECT loadArea;
int loadScroll = 0;
POINT mouse = { -1, -1 };
struct LoadRow
{
    std::string name, detail;
    double value = 0; // 0 to 1
    bool estimated = false, warning = false;
};
constexpr uint64_t kLoadStep = 45000000; // cycles between two samples: 0.25 s
constexpr size_t kLoadSamples = 240;     // 60 s
std::vector<LoadRow> loadRows, loadHandlers;
std::vector<std::vector<float>> loadHistory; // of each row, the newest last
DebugSnapshot loadStart;                     // where the current sample began
bool haveLoadStart = false;
int memoryRows() { return std::max(1, (int)(memoryArea.bottom - memoryArea.top) / ch - 2); }
int codeRows() { return std::max(1, (int)(codeArea.bottom - codeArea.top) / ch - 2); }

std::string text(const char* format, ...)
{
    char t[400];
    va_list args;
    va_start(args, format);
    vsnprintf(t, sizeof(t), format, args);
    va_end(args);
    return t;
}
// 1234567 -> 1 234 567
std::string grouped(uint64_t v)
{
    std::string s = std::to_string(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3)
        s.insert((size_t)i, " ");
    return s;
}
std::string frequency(double hz)
{
    if (hz <= 0)
        return "";
    return hz >= 1e6 ? text("%.3f MHz", hz / 1e6) : hz >= 1e3 ? text("%.2f kHz", hz / 1e3) : text("%.1f Hz", hz);
}

void post(std::function<void(Soc&, Debugger&)> f)
{
    if (host.post)
        host.post(std::move(f));
}
void showMemory(uint32_t address)
{
    selectedByte = address;
    SetWindowTextA(memoryEdit, text("%08X", address).c_str());
    uint32_t length = (uint32_t)memoryRows() * 16;
    post([=](Soc&, Debugger& d) {
        d.view.memoryAddress = address & ~15u;
        d.view.memoryLength = length;
    });
}
void scrollMemory(int rows)
{
    post([=](Soc&, Debugger& d) { d.view.memoryAddress += (uint32_t)(rows * 16); });
}
void showCode(uint32_t address)
{
    selectedCode = address & ~1u;
    SetWindowTextA(codeEdit, text("%08X", selectedCode).c_str());
    post([=](Soc&, Debugger& d) {
        d.view.codeAddress = address & ~1u;
        d.view.codeScroll = -4;
        d.view.followPc = false;
    });
}
void scrollCode(int lines)
{
    post([=](Soc&, Debugger& d) { d.view.codeScroll += lines; });
}
const DebugSnapshot::Line* selectedLine()
{
    for (const auto& l : now.code)
        if (l.address == selectedCode)
            return &l;
    return nullptr;
}

//---------------------------------------------------------------- drawing

void put(HDC dc, int x, int y, const std::string& s, COLORREF color, int maxChars = 1000)
{
    SetTextColor(dc, color);
    if ((int)s.size() > maxChars && maxChars > 2)
    {
        std::string cut = s.substr(0, (size_t)maxChars - 2) + "..";
        TextOutA(dc, x, y, cut.c_str(), (int)cut.size());
    }
    else
        TextOutA(dc, x, y, s.c_str(), std::min((int)s.size(), std::max(0, maxChars)));
}
void fill(HDC dc, int l, int t, int r, int b, COLORREF color)
{
    RECT rect = { l, t, r, b };
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, (HBRUSH)GetStockObject(DC_BRUSH));
}
void heading(HDC dc, const RECT& area, const std::string& title)
{
    fill(dc, area.left, area.top, area.right, area.top + ch + ch / 2, kHead);
    put(dc, area.left + cw, area.top + ch / 4, title, kText);
}

void drawCode(HDC dc)
{
    heading(dc, codeArea, "CODE      address:");
    int y = codeArea.top + ch * 2;
    int chars = (int)(codeArea.right - codeArea.left) / cw;
    for (const auto& l : now.code)
    {
        if (y + ch > codeArea.bottom)
            break;
        // While it runs, the place is only where the snapshot happened to be taken.
        bool current = l.address == now.pc && now.paused;
        if (current || l.address == selectedCode)
            fill(dc, codeArea.left, y, codeArea.right, y + ch, current ? kPcLine : kSelected);
        if (l.breakpoint)
        {
            SetDCBrushColor(dc, kStop);
            SelectObject(dc, GetStockObject(DC_BRUSH));
            SelectObject(dc, GetStockObject(NULL_PEN));
            int d = ch * 2 / 3;
            Ellipse(dc, codeArea.left + cw / 2, y + (ch - d) / 2, codeArea.left + cw / 2 + d, y + (ch - d) / 2 + d);
        }
        int x = codeArea.left + cw * 2;
        if (current)
            put(dc, x, y, ">", kAccent);
        x += cw * 2;
        put(dc, x, y, text("%08X", l.address), l.breakpoint ? kStop : kDim);
        x += cw * 10;
        if (!l.readable)
            put(dc, x, y, "no memory", kDim);
        else
        {
            put(dc, x, y, l.length == 4 ? text("%04X %04X", l.code[0], l.code[1]) : text("%04X", l.code[0]), kDim);
            x += cw * 11;
            using Kind = decltype(l.instruction.kind);
            COLORREF color = l.instruction.kind == Kind::kPlain ? kText : kAccent;
            std::string code = l.instruction.text;
            if (size_t tab = code.find('\t'); tab != std::string::npos)
                code.replace(tab, 1, std::string(tab < 7 ? 8 - tab : 1, ' '));
            put(dc, x, y, code, color, chars - 25);
            int used = std::max(28, (int)code.size() + 2);
            if (!l.note.empty())
                put(dc, x + used * cw, y, l.note, kDim, chars - 26 - used);
        }
        y += ch;
    }
}

void drawRegisters(HDC dc)
{
    heading(dc, registerArea, "CPU REGISTERS");
    int left = registerArea.left + cw, y = registerArea.top + ch * 2;
    auto changed = [&](bool different) { return now.paused && different ? kAccent : kText; };
    for (int i = 0; i < 16; i++)
    {
        int x = left + (i % 4) * cw * 16, line = y + i / 4 * ch;
        const char* const names[] = { "SP", "LR", "PC" };
        uint32_t value = i == 15 ? now.pc : now.r[i], old = i == 15 ? before.pc : before.r[i];
        put(dc, x, line, i < 13 ? text("R%d", i) : names[i - 13], kDim);
        put(dc, x + cw * 4, line, text("%08X", value), changed(value != old));
    }
    y += ch * 4 + ch / 2;
    auto pair = [&](int column, int row, const char* name, uint32_t value, uint32_t old) {
        put(dc, left + column * cw * 18, y + row * ch, name, kDim);
        put(dc, left + column * cw * 18 + cw * 8, y + row * ch, text("%08X", value), changed(value != old));
    };
    pair(0, 0, "xPSR", now.xpsr, before.xpsr);
    std::string flags;
    for (int i = 0; i < 5; i++)
        flags += now.xpsr >> (31 - i) & 1 ? "NZCVQ"[i] : '-';
    uint32_t it = (now.xpsr >> 25 & 3) | (now.xpsr >> 8 & 0xFC);
    flags += text("  %s%s", now.exception ? text("exception %u", now.exception).c_str() : "thread mode",
                  it ? text("  IT %02X", it).c_str() : "");
    put(dc, left + cw * 18, y, flags, kText);
    pair(0, 1, "MSP", now.msp, before.msp);
    pair(1, 1, "PSP", now.psp, before.psp);
    pair(2, 1, "CONTROL", now.control, before.control);
    pair(0, 2, "PRIMASK", now.primask, before.primask);
    pair(1, 2, "BASEPRI", now.basepri, before.basepri);
    pair(2, 2, "FAULTM.", now.faultmask, before.faultmask);
    pair(0, 3, "CFSR", now.cfsr, before.cfsr);
    pair(1, 3, "HFSR", now.hfsr, before.hfsr);
    pair(2, 3, "FPSCR", now.fpscr, before.fpscr);
    pair(0, 4, "MMFAR", now.mmfar, before.mmfar);
    pair(1, 4, "BFAR", now.bfar, before.bfar);
    // floating point: beside the others when there is room, else below
    int wide = (int)(registerArea.right - registerArea.left) / cw, fx = left + cw * 66, fy = registerArea.top + ch * 2;
    int columns = (wide - 67) / 28;
    if (columns < 1)
        return;
    columns = std::min(columns, 4);
    int rows = (32 + columns - 1) / columns;
    for (int i = 0; i < 32; i++)
    {
        int x = fx + i / rows * cw * 28, line = fy + i % rows * ch;
        if (line + ch > registerArea.bottom)
            continue;
        put(dc, x, line, text("S%d", i), kDim);
        put(dc, x + cw * 4, line, text("%08X", now.s[i]), changed(now.s[i] != before.s[i]));
        put(dc, x + cw * 13, line, text("%.6g", (double)std::bit_cast<float>(now.s[i])), kDim, 14);
    }
}

void drawMemory(HDC dc)
{
    heading(dc, memoryArea, "MEMORY    address:");
    int left = memoryArea.left + cw * 2, y = memoryArea.top + ch * 2;
    bool sameView = before.memoryAddress == now.memoryAddress && before.memory.size() == now.memory.size();
    for (size_t i = 0; i < now.memory.size(); i++)
    {
        int row = (int)(i / 16), column = (int)(i % 16), line = y + row * ch;
        if (line + ch > memoryArea.bottom)
            break;
        uint32_t address = now.memoryAddress + (uint32_t)i;
        if (!column)
            put(dc, left, line, text("%08X", address), kDim);
        int v = now.memory[i];
        int x = left + cw * (10 + column * 3 + (column >= 8)), tx = left + cw * (60 + column);
        if (address == selectedByte)
        {
            fill(dc, x, line, x + cw * 2, line + ch, kSelected);
            fill(dc, tx, line, tx + cw, line + ch, kSelected);
        }
        COLORREF color = v < 0 ? kDim : sameView && now.paused && before.memory[i] != v ? kAccent : kText;
        for (const Cpu::Watch& w : now.watches)
            if (address - w.address < w.length)
                color = kStop;
        put(dc, x, line, v < 0 ? "--" : text("%02X", v), color);
        put(dc, tx, line, std::string(1, v >= 0x20 && v < 0x7F ? (char)v : '.'), v < 0 || v < 0x20 ? kDim : color);
    }
}

int icRows() { return std::max(1, (int)(icArea.bottom - icArea.top) / ch - 3); }
void drawIcs(HDC dc)
{
    heading(dc, icArea, "CHIPS AND MODULES   (cycles: clocks of the work that was emulated)");
    // name, function, state, clock, cycles, per second, busy, operations
    int chars = (int)(icArea.right - icArea.left) / cw - 2;
    int state = std::max(16, chars - (11 + 23 + 12 + 18 + 12 + 7 + 24));
    int at[8] = { 0, 11, 34, 34 + state, 46 + state, 64 + state, 76 + state, 83 + state };
    auto cell = [&](int column, int y, const std::string& s, COLORREF color, bool right) {
        int width = (column == 7 ? chars : at[column + 1]) - at[column] - 1;
        int shift = right ? std::max(0, width - (int)s.size()) : 0;
        put(dc, icArea.left + cw * (1 + at[column] + shift), y, s, color, width);
    };
    const char* const kTitles[8] = { "Part", "Function", "State", "Clock", "Cycles", "Cycles/s", "Busy", "Operations" };
    int y = icArea.top + ch * 2 - ch / 4;
    for (int i = 0; i < 8; i++)
        cell(i, y, kTitles[i], kAccent, i > 2);
    y += ch;
    icScroll = std::clamp(icScroll, 0, std::max(0, (int)now.ics.size() - icRows()));
    for (size_t i = (size_t)icScroll; i < now.ics.size(); i++, y += ch)
    {
        if (y + ch > icArea.bottom)
            break;
        const Soc::IcState& s = now.ics[i];
        cell(0, y, s.name, kText, false);
        cell(1, y, s.function, kDim, false);
        cell(2, y, s.state, s.state.find("FAULT") != std::string::npos || s.state.starts_with("locked") ? kStop : kGood, false);
        if (s.clock > 0)
            cell(3, y, frequency(s.clock), kDim, true);
        bool counts = s.cycles || s.clock > 0;
        cell(4, y, counts ? grouped(s.cycles) : "-", counts ? kText : kDim, true);
        Rate r = i < rates.size() ? rates[i] : Rate{};
        cell(5, y, counts ? grouped((uint64_t)r.perSecond) : "-", counts ? kText : kDim, true);
        cell(6, y, s.hasBusy ? text("%s%.1f%%", s.estimated ? "~" : "", r.busy * 100) : "-", s.hasBusy ? kText : kDim, true);
        if (*s.unit)
            cell(7, y, grouped(s.operations) + " " + s.unit, kText, true);
    }
}

//---------------------------------------------------------------- load

// Takes a sample when the last one is old enough. A gap (the window was closed)
// or another machine starts the history again.
void sampleLoad()
{
    uint64_t span = now.cycles - loadStart.cycles;
    if (!haveLoadStart || now.cycles < loadStart.cycles || span > 8 * kLoadStep || now.ics.size() != loadStart.ics.size())
    {
        loadRows.clear();
        loadHandlers.clear();
        loadHistory.clear();
        loadStart = now;
        haveLoadStart = true;
        return;
    }
    if (span < kLoadStep)
        return;
    auto share = [&](uint64_t v, uint64_t old) { return v > old ? std::min(1.0, (double)(v - old) / (double)span) : 0.0; };
    loadRows.clear();
    loadHandlers.clear();
    std::vector<std::pair<double, int>> handlers;
    double interrupts = 0;
    for (size_t i = 1; i < now.exceptionCycles.size(); i++)
        if (double v = share(now.exceptionCycles[i], loadStart.exceptionCycles[i]); v > 0)
        {
            interrupts += v;
            handlers.push_back({ v, (int)i });
        }
    loadRows.push_back({ "Processor", "not asleep; waiting in a loop counts as work", 1 - share(now.sleepCycles, loadStart.sleepCycles) });
    loadRows.push_back({ "  Main program", "outside of interrupts", share(now.exceptionCycles[0], loadStart.exceptionCycles[0]) });
    loadRows.push_back({ "  Interrupts", "all handlers together, see below", std::min(1.0, interrupts) });
    bool full = now.listPeak > 1945; // 95 %
    loadRows.push_back({ "Display list", text("%u of 2048 words, longest %u%s", now.listWords, now.listPeak, full ? ", NEARLY FULL" : ""),
                         now.listWords / 2048.0, false, full });
    for (size_t i = 1; i < now.ics.size(); i++)
        if (const Soc::IcState& s = now.ics[i]; s.hasBusy)
            loadRows.push_back({ s.name, s.function + std::string(s.estimated ? " (estimated)" : ""), share(s.busy, loadStart.ics[i].busy),
                                 s.estimated });
    std::sort(handlers.rbegin(), handlers.rend());
    for (auto [v, exception] : handlers)
        loadHandlers.push_back({ Soc::exceptionName(exception), "", v });
    loadHistory.resize(loadRows.size());
    for (size_t i = 0; i < loadRows.size(); i++)
    {
        auto& h = loadHistory[i];
        h.push_back((float)loadRows[i].value);
        if (h.size() > kLoadSamples)
            h.erase(h.begin());
    }
    loadStart = now;
}

void drawLoad(HDC dc)
{
    heading(dc, loadArea, now.paused ? "CPU/IC LOAD   STOPPED by the debugger" : "CPU/IC LOAD");
    int left = loadArea.left + cw, chars = (int)(loadArea.right - loadArea.left) / cw - 2;
    // name, detail, bar, now, highest, history; a narrow window has no history
    int detail = 47, rest = chars - 16 - detail - 18;
    bool wide = rest >= 40;
    int bar = std::max(4, wide ? rest * 2 / 5 : rest);
    int xDetail = left + 16 * cw, xBar = xDetail + detail * cw, xNow = xBar + bar * cw, xHistory = xNow + 18 * cw;
    int historyWidth = (rest - bar) * cw;
    auto right = [&](int x, int width, int y, const std::string& s, COLORREF color) {
        put(dc, x + (width - (int)s.size()) * cw, y, s, color);
    };
    int y = loadArea.top + ch * 2;
    put(dc, left, y, "Part", kAccent);
    right(xNow, 8, y, "Now", kAccent);
    right(xNow, 16, y, "Highest", kAccent);
    if (wide)
        put(dc, xHistory, y, "Last 60 s, 0 to 100 %", kAccent, rest - bar);
    y += ch + ch / 2;
    if (loadRows.empty())
    {
        put(dc, left, y, !haveSnapshot ? "No firmware is running." : now.paused ? "Nothing measured yet." : "Measuring...", kDim);
        return;
    }
    // One height for all, so that nothing jumps when a handler comes or goes
    int rowHeight = std::clamp((int)(loadArea.bottom - y) / ((int)loadRows.size() + 9), ch + 2, ch * 2);
    int total = (int)(loadRows.size() + 1 + loadHandlers.size()), fits = std::max(1, (int)(loadArea.bottom - y) / rowHeight);
    loadScroll = std::clamp(loadScroll, 0, std::max(0, total - fits));
    int inset = (rowHeight - ch) / 2, barHeight = std::max(4, ch * 5 / 8);
    auto percent = [](double v, bool estimated) { return text("%s%.1f%%", estimated ? "~" : "", v * 100); };
    for (int i = loadScroll; i < total && y + rowHeight <= loadArea.bottom; i++, y += rowHeight)
    {
        int line = y + inset, known = (int)loadRows.size();
        if (i == known)
        {
            put(dc, left, line, "Interrupts in detail", kAccent);
            continue;
        }
        const LoadRow& row = i < known ? loadRows[(size_t)i] : loadHandlers[(size_t)(i - known - 1)];
        COLORREF color = row.warning ? kStop : kBar;
        put(dc, left, line, i < known ? row.name : "  " + row.name, kText, 15);
        put(dc, xDetail, line, row.detail, row.warning ? kText : kDim, detail - 1);
        int top = y + (rowHeight - barHeight) / 2, width = bar * cw;
        fill(dc, xBar, top, xBar + width, top + barHeight, kTrack);
        fill(dc, xBar, top, xBar + (int)(row.value * width + 0.5), top + barHeight, color);
        right(xNow, 8, line, percent(row.value, row.estimated), kText);
        if (i > known)
            continue;
        const auto& h = loadHistory[(size_t)i];
        right(xNow, 16, line, percent(*std::max_element(h.begin(), h.end()), row.estimated), kDim);
        if (!wide)
            continue;
        RECT box = { xHistory, y + 2, xHistory + historyWidth, y + rowHeight - 2 };
        fill(dc, box.left, box.top, box.right, box.bottom, kTrack);
        auto at = [&](size_t n) {
            float v = h[n];
            return POINT{ box.right - 1 - (LONG)((h.size() - 1 - n) * (size_t)(historyWidth - 2) / (kLoadSamples - 1)),
                          box.bottom - 2 - (LONG)(v * (float)(box.bottom - box.top - 3)) };
        };
        std::vector<POINT> points;
        for (size_t n = 0; n < h.size(); n++)
            points.push_back(at(n));
        HPEN pen = CreatePen(PS_SOLID, std::max(1, ch / 10), color);
        HGDIOBJ old = SelectObject(dc, pen);
        if (points.size() > 1)
            Polyline(dc, points.data(), (int)points.size());
        SelectObject(dc, old);
        DeleteObject(pen);
        if (PtInRect(&box, mouse)) // the sample below the mouse
        {
            size_t ago = (size_t)((box.right - 1 - mouse.x) * (LONG)(kLoadSamples - 1) + (historyWidth - 2) / 2) / (size_t)(historyWidth - 2);
            if (ago < h.size())
            {
                POINT p = at(h.size() - 1 - ago);
                fill(dc, p.x, box.top, p.x + 1, box.bottom, kText);
                std::string s = " " + percent(h[h.size() - 1 - ago], row.estimated) + text(", %.1f s ago ", (double)ago / 4);
                int w = (int)s.size() * cw, x = p.x - w - 4 >= box.left ? (int)p.x - w - 4 : (int)p.x + 5;
                fill(dc, x, line, x + w, line + ch, kHead);
                put(dc, x, line, s, kText);
            }
        }
    }
}

void drawStatus(HDC dc)
{
    fill(dc, statusArea.left, statusArea.top, statusArea.right, statusArea.bottom, kHead);
    int y = statusArea.top + ch / 4;
    if (!haveSnapshot)
    {
        put(dc, cw, y, "No firmware is running.", kText);
        return;
    }
    std::string state = now.paused ? "STOPPED: " + now.reason : "RUNNING";
    put(dc, cw, y, state, now.paused ? kAccent : kGood);
    std::string right = text("%.3f s   %s cycles   %s instructions   %zu breakpoints, %zu watches", (double)now.cycles / 180e6,
                             grouped(now.cycles).c_str(), grouped(now.instructions).c_str(), now.breakpoints.size(),
                             now.watches.size());
    put(dc, std::max((int)state.size() + 4, (int)(statusArea.right / cw) - (int)right.size() - 1) * cw, y, right, kText);
}

void drawDebugger(HDC dc)
{
    // Each part is drawn within its area.
    auto part = [&](const RECT& area, void (*draw)(HDC)) {
        HRGN clip = CreateRectRgnIndirect(&area);
        SelectClipRgn(dc, clip);
        draw(dc);
        SelectClipRgn(dc, nullptr);
        DeleteObject(clip);
    };
    part(statusArea, drawStatus);
    part(codeArea, drawCode);
    part(memoryArea, drawMemory);
    part(registerArea, drawRegisters);
    part(icArea, drawIcs);
}

void paint(HWND w, void (*draw)(HDC))
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(w, &ps);
    RECT r;
    GetClientRect(w, &r);
    if (r.right > 0 && r.bottom > 0)
    {
        HDC memory = CreateCompatibleDC(dc);
        HBITMAP bitmap = CreateCompatibleBitmap(dc, r.right, r.bottom);
        HGDIOBJ old = SelectObject(memory, bitmap);
        SelectObject(memory, font);
        SetBkMode(memory, TRANSPARENT);
        fill(memory, 0, 0, r.right, r.bottom, kBack);
        draw(memory);
        BitBlt(dc, 0, 0, r.right, r.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old);
        DeleteObject(bitmap);
        DeleteDC(memory);
    }
    EndPaint(w, &ps);
}

void layout()
{
    RECT r;
    GetClientRect(window, &r);
    int gap = cw, bar = ch + ch / 2, bottom = r.bottom;
    statusArea = { 0, 0, r.right, bar };
    int left = std::min((LONG)(79 * cw), r.right / 2);
    int memoryHeight = std::min(ch * 18, bottom / 3);
    int registerHeight = std::min(ch * 13, bottom / 3);
    codeArea = { 0, bar + gap, left, bottom - memoryHeight - gap };
    memoryArea = { 0, bottom - memoryHeight, left, bottom };
    registerArea = { left + gap, bar + gap, r.right, bar + gap + registerHeight };
    icArea = { left + gap, bar + 2 * gap + registerHeight, r.right, bottom };
    MoveWindow(codeEdit, codeArea.left + cw * 20, codeArea.top + ch / 4, cw * 12, ch, TRUE);
    MoveWindow(memoryEdit, memoryArea.left + cw * 20, memoryArea.top + ch / 4, cw * 12, ch, TRUE);
}
// Tells the machine thread how much fits, when that is not what it sends.
void matchView()
{
    int lines = codeRows();
    uint32_t length = (uint32_t)memoryRows() * 16;
    if ((int)now.code.size() == lines && now.memory.size() == length)
        return;
    post([=](Soc&, Debugger& d) {
        d.view.codeLines = lines;
        d.view.memoryLength = length;
    });
}

//---------------------------------------------------------------- input

// A hexadecimal address or the name of a register
bool parseAddress(HWND edit, uint32_t& address)
{
    wchar_t t[40];
    GetWindowTextW(edit, t, 40);
    std::string s;
    for (const wchar_t* p = t; *p; p++)
        if (*p != ' ' && *p != '_')
            s += (char)towlower((wint_t)*p);
    if (s == "pc")
        address = now.pc;
    else if (s == "sp")
        address = now.r[13];
    else if (s == "lr")
        address = now.r[14];
    else if (s.size() >= 2 && s[0] == 'r' && isdigit((unsigned char)s[1]) && atoi(s.c_str() + 1) < 15)
        address = now.r[atoi(s.c_str() + 1)];
    else
    {
        char* end;
        unsigned long long v = strtoull(s.c_str(), &end, 16);
        if (s.empty() || *end || v > 0xFFFFFFFF)
            return false;
        address = (uint32_t)v;
    }
    return true;
}
bool selectedWord(uint32_t& value)
{
    uint32_t at = (selectedByte & ~3u) - now.memoryAddress;
    if (at + 4 > now.memory.size())
        return false;
    value = 0;
    for (uint32_t i = 0; i < 4; i++)
    {
        if (now.memory[at + i] < 0)
            return false;
        value |= (uint32_t)now.memory[at + i] << (i * 8);
    }
    return true;
}

void command(int id)
{
    uint32_t a = selectedCode, b = selectedByte;
    const DebugSnapshot::Line* line = selectedLine();
    switch (id)
    {
        case kRun: post([](Soc& s, Debugger& d) { d.paused() ? d.resume(s) : d.pause(s); }); break;
        case kInto: post([](Soc& s, Debugger& d) { d.stepInto(s); }); break;
        case kOver: post([](Soc& s, Debugger& d) { d.stepOver(s); }); break;
        case kOut: post([](Soc& s, Debugger& d) { d.stepOut(s); }); break;
        case kToCursor:
            if (line)
                post([=](Soc& s, Debugger& d) { d.runTo(s, a); });
            break;
        case kRestart: host.restartStopped(); break;
        case kBreakpoint:
            if (line)
                post([=](Soc& s, Debugger& d) { d.toggleBreakpoint(s, a); });
            break;
        case kWatchByte: post([=](Soc& s, Debugger& d) { d.toggleWatch(s, b, 1); }); break;
        case kWatchWord: post([=](Soc& s, Debugger& d) { d.toggleWatch(s, b & ~3u, 4); }); break;
        case kClear: post([](Soc& s, Debugger& d) { d.clearStops(s); }); break;
        case kShowPc: post([](Soc&, Debugger& d) { d.view.followPc = true; }); break;
        case kShowTarget:
            if (line && line->instruction.target)
                showCode(line->instruction.target);
            break;
        case kTargetMemory:
            if (line && line->instruction.target)
                showMemory(line->instruction.target);
            break;
        case kFollowWord:
            if (uint32_t v; selectedWord(v))
                showMemory(v);
            break;
        case kMemoryStack: showMemory(now.r[13]); break;
        case kOpenDebugger: openDebugWindow(GetModuleHandleW(nullptr), DebugHost(host)); break;
        case kOpenLoad: openLoadWindow(GetModuleHandleW(nullptr), DebugHost(host)); break;
        default:
            if (id >= kMemoryRegion && id < kMemoryRegion + (int)std::size(kRegions))
                showMemory(kRegions[id - kMemoryRegion].address);
            break;
    }
}

bool hitCode(POINT p, uint32_t& address)
{
    int row = (p.y - codeArea.top - ch * 2) / ch;
    if (!PtInRect(&codeArea, p) || p.y < codeArea.top + ch * 2 || row >= (int)now.code.size())
        return false;
    address = now.code[(size_t)row].address;
    return true;
}
bool hitMemory(POINT p, uint32_t& address)
{
    int row = (p.y - memoryArea.top - ch * 2) / ch, x = (p.x - memoryArea.left) / cw - 2;
    if (!PtInRect(&memoryArea, p) || p.y < memoryArea.top + ch * 2)
        return false;
    int column = -1;
    if (x >= 60 && x < 76)
        column = x - 60;
    else if (x >= 10 && x < 59)
        column = (x - 10 - (x >= 34)) / 3;
    if (column < 0 || column > 15 || (size_t)(row * 16 + column) >= now.memory.size())
        return false;
    address = now.memoryAddress + (uint32_t)(row * 16 + column);
    return true;
}
void contextMenu(POINT p)
{
    HMENU m = CreatePopupMenu();
    if (hitCode(p, selectedCode))
    {
        const DebugSnapshot::Line* line = selectedLine();
        bool target = line && line->instruction.target;
        AppendMenuW(m, MF_STRING, kBreakpoint, L"&Breakpoint on / off\tF9");
        AppendMenuW(m, MF_STRING | (now.paused ? 0 : MF_GRAYED), kToCursor, L"&Run to here\tCtrl+F10");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (target ? 0 : MF_GRAYED), kShowTarget, L"Show the branch &target");
        AppendMenuW(m, MF_STRING | (target ? 0 : MF_GRAYED), kTargetMemory, L"Show the target in the &memory");
    }
    else if (hitMemory(p, selectedByte))
    {
        AppendMenuW(m, MF_STRING, kWatchByte, L"Stop when this &byte is written, on / off");
        AppendMenuW(m, MF_STRING, kWatchWord, L"Stop when this &word is written, on / off");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, kFollowWord, L"&Go to the address in this word");
    }
    InvalidateRect(window, nullptr, FALSE);
    if (GetMenuItemCount(m) > 0)
    {
        ClientToScreen(window, &p);
        TrackPopupMenu(m, TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, window, nullptr);
    }
    DestroyMenu(m);
}

LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
        case WM_SIZE:
            if (codeEdit)
            {
                layout();
                matchView();
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = { 700, 420 }; return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(w, drawDebugger); return 0;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)wp, kText);
            SetBkColor((HDC)wp, kBack);
            return (LRESULT)editBrush;
        case WM_COMMAND:
            if (!lp)
                command(LOWORD(wp));
            return 0;
        case WM_INITMENUPOPUP:
            if ((HMENU)wp == runMenu)
            {
                ModifyMenuW(runMenu, kRun, MF_BYCOMMAND | MF_STRING, kRun, now.paused ? L"&Run\tF5" : L"&Stop\tF5");
                for (int id : { kInto, kOver, kOut, kToCursor })
                    EnableMenuItem(runMenu, (UINT)id, now.paused ? MF_ENABLED : MF_GRAYED);
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        {
            SetFocus(w);
            POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            // The bar in front of a line, or a double click on it: breakpoint
            if (hitCode(p, selectedCode))
            {
                if (msg == WM_LBUTTONDBLCLK || p.x < codeArea.left + cw * 3)
                    command(kBreakpoint);
            }
            else
                hitMemory(p, selectedByte);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_RBUTTONUP: contextMenu({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }); return 0;
        case WM_MOUSEWHEEL:
        {
            static int rest = 0;
            rest += GET_WHEEL_DELTA_WPARAM(wp);
            int steps = -(rest / WHEEL_DELTA) * 3;
            rest %= WHEEL_DELTA;
            POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(w, &p);
            if (!steps)
                return 0;
            if (PtInRect(&codeArea, p))
                scrollCode(steps);
            else if (PtInRect(&memoryArea, p))
                scrollMemory(steps);
            else if (PtInRect(&icArea, p))
            {
                icScroll += steps;
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN: // the code, or with Shift the memory
        {
            bool memory = GetKeyState(VK_SHIFT) & 0x8000;
            int n = wp == VK_UP ? -1 : wp == VK_DOWN ? 1 : 0;
            if (wp == VK_PRIOR || wp == VK_NEXT)
                n = (wp == VK_PRIOR ? -1 : 1) * std::max(1, (memory ? memoryRows() : codeRows()) - 1);
            if (n)
                memory ? scrollMemory(n) : scrollCode(n);
            return 0;
        }
        case WM_CLOSE: // the machine goes on; a breakpoint opens the window again
            ShowWindow(w, SW_HIDE);
            host.opened(debugWindowsOpen());
            post([](Soc& s, Debugger& d) { d.resume(s); });
            return 0;
        default: break;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

LRESULT CALLBACK loadProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
        case WM_SIZE:
            GetClientRect(w, &loadArea);
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = { 100 * cw, 12 * ch }; return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(w, drawLoad); return 0;
        case WM_COMMAND: command(LOWORD(wp)); return 0;
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        {
            TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, w, 0 };
            if (msg == WM_MOUSEMOVE)
                TrackMouseEvent(&track);
            mouse = msg == WM_MOUSEMOVE ? POINT{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) } : POINT{ -1, -1 };
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL:
        {
            static int rest = 0;
            rest += GET_WHEEL_DELTA_WPARAM(wp);
            loadScroll -= rest / WHEEL_DELTA * 3;
            rest %= WHEEL_DELTA;
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
            loadScroll += wp == VK_UP ? -1 : wp == VK_DOWN ? 1 : wp == VK_PRIOR ? -8 : wp == VK_NEXT ? 8 : 0;
            InvalidateRect(w, nullptr, FALSE);
            return 0;
        case WM_CLOSE:
            ShowWindow(w, SW_HIDE);
            host.opened(debugWindowsOpen());
            return 0;
        default: break;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void registerWindow(HINSTANCE instance, const wchar_t* name, WNDPROC proc)
{
    WNDCLASSW wc = {};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1)); // res\ptemu.rc
    wc.lpszClassName = name;
    RegisterClassW(&wc);
}

// The font of both windows, made with the first of them
void createFont()
{
    if (font)
        return;
    HDC screen = GetDC(nullptr);
    int dpi = GetDeviceCaps(screen, LOGPIXELSY);
    font = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    HGDIOBJ old = SelectObject(screen, font);
    TEXTMETRICW tm;
    GetTextMetricsW(screen, &tm);
    cw = tm.tmAveCharWidth;
    ch = tm.tmHeight + 1;
    SelectObject(screen, old);
    ReleaseDC(nullptr, screen);
}

void create(HINSTANCE instance)
{
    registerWindow(instance, L"PtEmulatorDebugger", windowProc);
    createFont();
    editBrush = CreateSolidBrush(kBack);

    HMENU bar = CreateMenu(), stops = CreatePopupMenu(), memory = CreatePopupMenu();
    runMenu = CreatePopupMenu();
    AppendMenuW(runMenu, MF_STRING, kRun, L"&Stop\tF5");
    AppendMenuW(runMenu, MF_STRING, kInto, L"Step &into\tF11");
    AppendMenuW(runMenu, MF_STRING, kOver, L"Step &over\tF10");
    AppendMenuW(runMenu, MF_STRING, kOut, L"Step o&ut\tShift+F11");
    AppendMenuW(runMenu, MF_STRING, kToCursor, L"Run to the selected &line\tCtrl+F10");
    AppendMenuW(runMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(runMenu, MF_STRING, kShowPc, L"Show the &program counter\tCtrl+P");
    AppendMenuW(runMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(runMenu, MF_STRING, kRestart, L"&Power on again and stop at the first instruction\tCtrl+Shift+F5");
    AppendMenuW(stops, MF_STRING, kBreakpoint, L"&Breakpoint on the selected line\tF9");
    AppendMenuW(stops, MF_STRING, kWatchByte, L"Stop when the selected b&yte is written");
    AppendMenuW(stops, MF_STRING, kWatchWord, L"Stop when the selected &word is written\tCtrl+F9");
    AppendMenuW(stops, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(stops, MF_STRING, kClear, L"&Remove all\tCtrl+Shift+F9");
    for (size_t i = 0; i < std::size(kRegions); i++)
        AppendMenuW(memory, MF_STRING, kMemoryRegion + i, kRegions[i].name);
    AppendMenuW(memory, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(memory, MF_STRING, kMemoryStack, L"&Stack (SP)");
    AppendMenuW(memory, MF_STRING, kFollowWord, L"&Address in the selected word");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)runMenu, L"&Run");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)stops, L"&Breakpoints");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)memory, L"&Memory");
    ACCEL accel[] = { { FVIRTKEY, VK_F5, kRun },
                      { FVIRTKEY, VK_F9, kBreakpoint },
                      { FVIRTKEY, VK_F10, kOver },
                      { FVIRTKEY, VK_F11, kInto },
                      { FVIRTKEY | FSHIFT, VK_F11, kOut },
                      { FVIRTKEY | FCONTROL, VK_F10, kToCursor },
                      { FVIRTKEY | FCONTROL, VK_F9, kWatchWord },
                      { FVIRTKEY | FCONTROL | FSHIFT, VK_F9, kClear },
                      { FVIRTKEY | FCONTROL | FSHIFT, VK_F5, kRestart },
                      { FVIRTKEY | FCONTROL, 'P', kShowPc },
                      { FVIRTKEY | FCONTROL, 'L', kOpenLoad } };
    accelerators = CreateAcceleratorTableW(accel, (int)std::size(accel));

    RECT work = { 0, 0, 1600, 900 };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = std::min((int)(work.right - work.left), 238 * cw), height = std::min((int)(work.bottom - work.top), 52 * ch);
    window = CreateWindowExW(0, L"PtEmulatorDebugger", L"PT Emulator - Debugger", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2,
                             width, height, nullptr, bar, instance, nullptr);
    memoryEdit = CreateWindowExW(0, L"EDIT", L"1FFF0000", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_UPPERCASE, 0, 0, 10, 10,
                                 window, (HMENU)(INT_PTR)kMemoryEdit, instance, nullptr);
    codeEdit = CreateWindowExW(0, L"EDIT", L"PC", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_UPPERCASE, 0, 0, 10, 10, window,
                               (HMENU)(INT_PTR)kCodeEdit, instance, nullptr);
    SendMessageW(codeEdit, WM_SETFONT, (WPARAM)font, FALSE);
    SendMessageW(memoryEdit, WM_SETFONT, (WPARAM)font, FALSE);
    layout();
}

void createLoad(HINSTANCE instance)
{
    registerWindow(instance, L"PtEmulatorLoad", loadProc);
    createFont();
    ACCEL accel[] = { { FVIRTKEY | FCONTROL, 'B', kOpenDebugger }, { FVIRTKEY | FCONTROL, 'L', kOpenLoad } };
    loadAccelerators = CreateAcceleratorTableW(accel, (int)std::size(accel));
    // At the bottom right, to leave the other windows on view
    RECT work = { 0, 0, 1600, 900 };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = std::min((int)(work.right - work.left), 165 * cw), height = std::min((int)(work.bottom - work.top), 33 * ch);
    loadWindow = CreateWindowExW(0, L"PtEmulatorLoad", L"PT Emulator - CPU/IC Load", WS_OVERLAPPEDWINDOW, work.right - width,
                                 work.bottom - height, width, height, nullptr, nullptr, instance, nullptr);
}

void bringUp(HWND w)
{
    ShowWindow(w, IsIconic(w) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(w);
}
} // namespace

bool debugWindowOpen() { return window && IsWindowVisible(window); }
bool debugWindowsOpen() { return debugWindowOpen() || (loadWindow && IsWindowVisible(loadWindow)); }

void openLoadWindow(HINSTANCE instance, const DebugHost& h)
{
    host = h;
    if (!loadWindow)
        createLoad(instance);
    host.opened(true);
    bringUp(loadWindow);
}

void openDebugWindow(HINSTANCE instance, const DebugHost& h)
{
    host = h;
    if (!window)
        create(instance);
    if (!IsWindowVisible(window))
    {
        post([](Soc&, Debugger& d) { d.view.followPc = true; });
        host.opened(true);
    }
    bringUp(window);
    matchView();
}

void refreshDebugWindow()
{
    DebugSnapshot next;
    if ((!window && !loadWindow) || !host.take || !host.take(next))
        return;
    // What changed is marked against the stop before this one.
    if (next.cycles != now.cycles || !haveSnapshot)
        before = haveSnapshot ? now : next;
    now = std::move(next);
    haveSnapshot = true;
    sampleLoad();
    if (now.cycles < rateCycles || rateStart.size() != now.ics.size())
    {
        rateStart = now.ics;
        rateCycles = now.cycles;
        rates.assign(now.ics.size(), {});
    }
    else if (now.cycles - rateCycles >= 90000000)
    {
        double span = (double)(now.cycles - rateCycles);
        for (size_t i = 0; i < now.ics.size(); i++)
        {
            rates[i].perSecond = (double)(now.ics[i].cycles - rateStart[i].cycles) * 180e6 / span;
            rates[i].busy = std::min(1.0, (double)(now.ics[i].busy - rateStart[i].busy) / span);
        }
        rateStart = now.ics;
        rateCycles = now.cycles;
    }
    if (window)
    {
        matchView();
        InvalidateRect(window, nullptr, FALSE);
    }
    if (loadWindow)
        InvalidateRect(loadWindow, nullptr, FALSE);
}

bool debugWindowMessage(MSG& msg)
{
    if (loadWindow && msg.hwnd == loadWindow)
    {
        if (!TranslateAcceleratorW(loadWindow, loadAccelerators, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return true;
    }
    if (!window || (msg.hwnd != window && !IsChild(window, msg.hwnd)))
        return false;
    if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && (msg.hwnd == codeEdit || msg.hwnd == memoryEdit))
    {
        uint32_t address;
        if (!parseAddress(msg.hwnd, address))
            MessageBeep(MB_ICONWARNING);
        else if (msg.hwnd == codeEdit)
            showCode(address);
        else
            showMemory(address);
        return true;
    }
    if (TranslateAcceleratorW(window, accelerators, &msg))
        return true;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
    return true;
}
