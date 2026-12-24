// Commands of the PT Emulator for a Tracker that runs the CE with "_EP"
// (interfaceRemote.cpp in the CE), as USB MIDI system exclusive messages:
//   F0 7D 50 54 <command> [text] F7, answered with F0 7D 50 54 <command> <status> [slot] F7
// They go to the emulated Tracker (samples dropped onto the window) and, for the
// firmware writer, to a real one (switching on its USB storage mode).
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct Soc;

namespace remote
{
enum Command : uint8_t
{
    kStorageMode = 0x01,  // as Config > USB > Storage
    kLendCard = 0x10,     // the Tracker leaves its card alone for a while
    kImportSample = 0x11, // takes the card back and imports the WAV file named in the text
    kImportEnded = 0x12,  // the import has ended: status and slot (1 for the first)
};
enum Status : uint8_t
{
    kDone = 0,
    kBusy = 1,
    kNoFreeSlot = 2,
    kCannotImport = 3,
    kNoCard = 4,
};

// The message of a command; the text is plain ASCII, other bytes become '_'.
std::vector<uint8_t> message(uint8_t command, const std::string& text = {});
const char* statusText(uint8_t status);

// Picks the system exclusive messages out of a stream of MIDI bytes.
class SysExReader
{
  public:
    // True when the byte belongs to a system exclusive message (a real-time
    // byte in between does not). `complete` then holds a whole one.
    bool take(uint8_t v);
    bool complete = false;
    std::vector<uint8_t> bytes;
    // The command, status and slot of an answer, when `bytes` is one
    bool answer(uint8_t& command, uint8_t& status, uint8_t& slot) const;

  private:
    bool inside = false;
};
} // namespace remote

// Samples dropped onto the window, one after the other: each is put onto the
// emulated card, in /Samples/Dropped, and the firmware loads it into the
// first free instrument slot, as it does for its own sample loader.
class SampleDrop
{
  public:
    // Called on the emulation thread with what happened; problem: it failed
    std::function<void(const std::string& text, bool problem)> report;

    // Any thread. The name is used on the card, made plain ASCII.
    void add(const std::string& name, std::vector<uint8_t> data);
    // Emulation thread: a byte of the firmware's USB MIDI out. True when it was
    // part of a system exclusive message, which is not passed on.
    bool fromFirmware(uint8_t v);
    // Emulation thread, every few emulated milliseconds: the next step.
    void step(Soc& soc, uint64_t ms);

  private:
    struct File
    {
        std::string name;
        std::vector<uint8_t> data;
    };
    std::mutex mutex;
    std::deque<File> waiting;
    File current;
    enum Stage
    {
        kIdle,
        kLending,   // asked for the card
        kImporting, // put the file onto the card, asked for the import
        kLoading,   // the firmware imports
        kReturning, // the file could not be put onto the card; the card goes back
    } stage = kIdle;
    uint64_t since = 0;
    remote::SysExReader reader;
    std::vector<std::vector<uint8_t>> answers;
};
