// Commands for the CE with "_EP", and samples dropped onto the window; see remote.h.
#include "remote.h"

#include "cardfs.h"
#include "soc.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace remote
{
namespace
{
constexpr uint8_t kHeader[] = { 0xF0, 0x7D, 0x50, 0x54 };
}

std::vector<uint8_t> message(uint8_t command, const std::string& text)
{
    std::vector<uint8_t> m(kHeader, kHeader + sizeof(kHeader));
    m.push_back(command & 0x7F);
    for (char c : text)
        m.push_back(c >= 0x20 && c < 0x7F ? (uint8_t)c : (uint8_t)'_');
    m.push_back(0xF7);
    return m;
}

const char* statusText(uint8_t status)
{
    switch (status)
    {
        case kDone: return "done";
        case kBusy: return "the Tracker is busy (recording, saving or a dialog is open)";
        case kNoFreeSlot: return "all instrument slots are used";
        case kCannotImport: return "the Tracker cannot load it (no WAV it can read, or not enough sample memory)";
        case kNoCard: return "there is no SD card in the Tracker";
        default: return "the Tracker gave an unknown answer";
    }
}

bool SysExReader::take(uint8_t v)
{
    if (v >= 0xF8)
        return false; // real-time bytes may come in between
    if (v == 0xF0)
    {
        inside = true;
        complete = false;
        bytes.assign(1, v);
        return true;
    }
    if (!inside)
        return false;
    if (v & 0x80 && v != 0xF7) // another status ends it unfinished
    {
        inside = false;
        bytes.clear();
        return false;
    }
    if (bytes.size() < 512)
        bytes.push_back(v);
    if (v == 0xF7)
    {
        inside = false;
        complete = true;
    }
    return true;
}

bool SysExReader::answer(uint8_t& command, uint8_t& status, uint8_t& slot) const
{
    if (bytes.size() < 7 || bytes.size() > 8 || !std::equal(kHeader, kHeader + 4, bytes.begin()) ||
        bytes.back() != 0xF7)
        return false;
    command = bytes[4];
    status = bytes[5];
    slot = bytes.size() == 8 ? bytes[6] : 0;
    return true;
}
} // namespace remote

//---------------------------------------------------------------- dropped samples

namespace
{
constexpr const char* kFolder = "/Samples/Dropped";
// The emulated Tracker answers within a few milliseconds when it runs the
// CE with "_EP"; an import of a long sample takes a while.
constexpr uint64_t kAnswerMs = 3000, kLoadMs = 120000;

std::string plainName(const std::string& name)
{
    std::string s;
    for (char c : name)
        s += c >= 0x20 && c < 0x7F && !strchr("/\\:*?\"<>|", c) ? c : '_';
    return s.substr(0, 80);
}
} // namespace

void SampleDrop::add(const std::string& name, std::vector<uint8_t> data)
{
    std::lock_guard lock(mutex);
    waiting.push_back({ plainName(name), std::move(data) });
}

bool SampleDrop::fromFirmware(uint8_t v)
{
    if (!reader.take(v))
        return false;
    if (reader.complete)
    {
        reader.complete = false;
        if (answers.size() < 16)
            answers.push_back(reader.bytes);
    }
    return true;
}

void SampleDrop::step(Soc& soc, uint64_t ms)
{
    auto send = [&](uint8_t command, const std::string& text) {
        std::vector<uint8_t> m = remote::message(command, text);
        soc.usbMidiInput(m.data(), m.size());
        since = ms;
    };
    auto tell = [&](const std::string& text, bool problem) {
        fprintf(stderr, "[drop] %s\n", text.c_str());
        fflush(stderr);
        if (report)
            report(text, problem);
    };

    if (ms < since) // the Tracker was switched off and on meanwhile
        since = ms;

    // The answers of the firmware, in the order they came
    std::vector<std::vector<uint8_t>> got;
    got.swap(answers);
    for (const std::vector<uint8_t>& bytes : got)
    {
        remote::SysExReader r;
        r.bytes = bytes;
        uint8_t command, status, slot;
        if (!r.answer(command, status, slot))
            continue;
        if (stage == kLending && command == remote::kLendCard)
        {
            if (status != remote::kDone)
            {
                tell(current.name + " is not loaded: " + remote::statusText(status), true);
                stage = kIdle;
                continue;
            }
            // The firmware leaves the card alone now and reads it anew afterwards.
            std::string path, error;
            if (writeCardFile(soc.card, kFolder, current.name, current.data, path, error))
            {
                send(remote::kImportSample, path);
                stage = kImporting;
            }
            else
            {
                tell(current.name + " is not loaded: " + error, true);
                send(remote::kImportSample, {}); // the card goes back
                stage = kReturning;
            }
        }
        else if (stage == kImporting && command == remote::kImportSample)
        {
            if (status == remote::kDone)
            {
                stage = kLoading;
                since = ms;
            }
            else
            {
                tell(current.name + " is not loaded: " + remote::statusText(status), true);
                stage = kIdle;
            }
        }
        else if (stage == kReturning && command == remote::kImportSample)
            stage = kIdle;
        else if (stage == kLoading && command == remote::kImportEnded)
        {
            if (status == remote::kDone)
                tell(current.name + " is in instrument slot " + std::to_string(slot), false);
            else
                tell(current.name + " is not loaded: " + remote::statusText(status), true);
            stage = kIdle;
        }
    }

    if (stage != kIdle && ms - since > (stage == kLoading ? kLoadMs : kAnswerMs))
    {
        std::lock_guard lock(mutex);
        size_t dropped = waiting.size() + 1;
        waiting.clear();
        stage = kIdle;
        tell((dropped == 1 ? current.name + " is not loaded" : std::to_string(dropped) + " samples are not loaded") +
                 ": the emulated Tracker does not answer. Loading dropped samples needs the CE with \"_EP\" in "
                 "its name (sources\\build_ce.ps1), the USB cable plugged in, and the Tracker switched on.",
             true);
        return;
    }
    if (stage != kIdle)
        return;
    {
        std::lock_guard lock(mutex);
        if (waiting.empty())
            return;
        current = std::move(waiting.front());
        waiting.pop_front();
    }
    tell("loading " + current.name, false);
    send(remote::kLendCard, {});
    stage = kLending;
}
