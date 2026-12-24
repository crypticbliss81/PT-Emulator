// Windows front end: the panel of the Tracker, sound output and key mapping.
// The machine runs on its own thread, paced by the sound card.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define UNICODE
#define _UNICODE
#include "cardfs.h"
#include "firmware_library.h"
#include "firmware_probe.h"
#include "firmware_writer.h"
#include "gui_debug.h"
#include "remote.h"
#include "soc.h"
#include "panel.h"

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <algorithm>
namespace Gdiplus
{
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>
#include <atomic>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace
{
// The front of the real Tracker, to scale (1 unit = 1 display pixel)
constexpr int kDesignWidth = 1390, kDesignHeight = 985;
constexpr uint64_t kCyclesPerMs = 180000;
constexpr UINT kMsgFrame = WM_APP + 1, kMsgProblem = WM_APP + 2, kMsgFlashed = WM_APP + 3,
               kMsgDebug = WM_APP + 4;

enum Menu
{
    kMenuOpen = 100,
    kMenuReload,
    kMenuCard,
    kMenuEject,
    kMenuScreenshot,
    kMenuExit,
    kMenuKeys,
    kMenuUsbCable,
    kMenuFullScreen,
    kMenuDisplayOnly,
    kMenuExtended,
    kMenuFirmwareFolder,
    kMenuBootloader,
    kMenuWriteTracker,
    kMenuDebugger,
    kMenuLoad,
    kMenuScreen = 200, // + button number (panel.h): the screens of the Tracker
    kMenuMidiIn = 1000, // first entry is "none"
    kMenuMidiOut = 1100,
    kMenuAudioIn = 1200,
    kMenuUsbMidiIn = 1300,
    kMenuUsbMidiOut = 1400,
    kMenuFirmware = 1500 // the firmware library, up to 99 entries
};

std::wstring widen(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    w.resize(wcslen(w.c_str()));
    return w;
}
std::string narrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    s.resize(strlen(s.c_str()));
    return s;
}

//---------------------------------------------------------------- sound

class SoundOut
{
  public:
    static constexpr int kBuffers = 10, kFrames = 256; // 58 ms in total

    bool open()
    {
        done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (DWORD rate : { 44118u, 44100u })
        {
            WAVEFORMATEX f = {};
            f.wFormatTag = WAVE_FORMAT_PCM;
            f.nChannels = 2;
            f.nSamplesPerSec = rate;
            f.wBitsPerSample = 16;
            f.nBlockAlign = 4;
            f.nAvgBytesPerSec = rate * 4;
            if (waveOutOpen(&device, WAVE_MAPPER, &f, (DWORD_PTR)done, 0, CALLBACK_EVENT) == MMSYSERR_NOERROR)
                break;
            device = nullptr;
        }
        if (!device)
            return false;
        for (int i = 0; i < kBuffers; i++)
        {
            headers[i] = {};
            headers[i].lpData = (LPSTR)data[i];
            headers[i].dwBufferLength = kFrames * 4;
            waveOutPrepareHeader(device, &headers[i], sizeof(WAVEHDR));
            headers[i].dwFlags |= WHDR_DONE;
        }
        return true;
    }
    void close()
    {
        if (!device)
            return;
        waveOutReset(device);
        for (WAVEHDR& h : headers)
            waveOutUnprepareHeader(device, &h, sizeof(WAVEHDR));
        waveOutClose(device);
        device = nullptr;
    }
    bool ready() const { return device; }

    // Blocks while all buffers are queued; that keeps the machine in real time.
    void push(int16_t l, int16_t r)
    {
        data[current][fill * 2] = l;
        data[current][fill * 2 + 1] = r;
        if (++fill < kFrames)
            return;
        fill = 0;
        headers[current].dwFlags &= ~WHDR_DONE;
        waveOutWrite(device, &headers[current], sizeof(WAVEHDR));
        current = (current + 1) % kBuffers;
        for (int tries = 0; tries < 20 && !(*(volatile DWORD*)&headers[current].dwFlags & WHDR_DONE); tries++)
            WaitForSingleObject(done, 50);
    }

  private:
    HWAVEOUT device = nullptr;
    HANDLE done = nullptr;
    WAVEHDR headers[kBuffers];
    int16_t data[kBuffers][kFrames * 2];
    int current = 0, fill = 0;
};

// Records from a device of the PC and hands it to the machine frame by frame.
// The two clocks differ slightly, so the playing speed follows the fill level.
class SoundIn
{
  public:
    std::wstring name;

    SoundIn()
    {
        // Windowed sinc for the positions between two samples
        constexpr double kPi = 3.14159265358979;
        for (int row = 0; row <= kPhases; row++)
        {
            double sum = 0;
            for (int i = 0; i < kTaps; i++)
            {
                double x = i - (kTaps / 2 - 1) - (double)row / kPhases, u = x / (kTaps / 2);
                double w = std::fabs(u) >= 1 ? 0 : 0.42 + 0.5 * std::cos(kPi * u) + 0.08 * std::cos(2 * kPi * u);
                double v = std::fabs(x) < 1e-9 ? 1 : std::sin(kPi * x) / (kPi * x) * w;
                filter[row][i] = (float)v;
                sum += v;
            }
            for (float& v : filter[row])
                v = (float)(v / sum);
        }
    }
    static std::vector<std::wstring> inputs()
    {
        std::vector<std::wstring> names;
        for (UINT i = 0; i < waveInGetNumDevs(); i++)
        {
            WAVEINCAPSW c = {};
            waveInGetDevCapsW(i, &c, sizeof(c));
            names.push_back(c.szPname);
        }
        return names;
    }
    // An empty name closes the device. False when it cannot be opened.
    bool open(const std::wstring& newName)
    {
        std::lock_guard lock(mutex);
        if (device)
        {
            waveInReset(device);
            for (WAVEHDR& h : headers)
                waveInUnprepareHeader(device, &h, sizeof(WAVEHDR));
            waveInClose(device);
            device = nullptr;
        }
        name = newName;
        if (name.empty())
            return true;
        auto names = inputs();
        for (size_t i = 0; i < names.size() && !device; i++)
            if (names[i] == name)
                openDevice((UINT)i);
        if (!device)
            return false;
        current = 0;
        written = 0;
        position = 0;
        playing = false;
        for (int i = 0; i < kBuffers; i++)
        {
            headers[i] = {};
            headers[i].lpData = (LPSTR)data[i];
            headers[i].dwBufferLength = kFrames * 2 * channels;
            waveInPrepareHeader(device, &headers[i], sizeof(WAVEHDR));
            waveInAddBuffer(device, &headers[i], sizeof(WAVEHDR));
        }
        return waveInStart(device) == MMSYSERR_NOERROR;
    }
    void pull(int16_t& l, int16_t& r)
    {
        std::lock_guard lock(mutex);
        l = r = 0;
        if (!device)
            return;
        collect();
        double level = (double)written - position;
        if (!playing)
        {
            if (level < kTarget)
                return;
            position = (double)written - kTarget;
            average = kTarget;
            playing = true;
        }
        else if (level < kTaps) // ran dry: wait until there is a reserve again
        {
            playing = false;
            return;
        }
        else if (level > kRing / 2) // the machine was held up: drop the old part
        {
            position = (double)written - kTarget;
            average = level = kTarget;
        }
        uint64_t at = (uint64_t)position;
        double phase = (position - (double)at) * kPhases;
        int row = (int)phase;
        float t = (float)(phase - row), left = 0, right = 0;
        for (int i = 0; i < kTaps; i++)
        {
            float w = filter[row][i] + t * (filter[row + 1][i] - filter[row][i]);
            left += w * ring[(at + i) % kRing][0];
            right += w * ring[(at + i) % kRing][1];
        }
        l = (int16_t)std::lrint(std::clamp(left, -32768.0f, 32767.0f));
        r = (int16_t)std::lrint(std::clamp(right, -32768.0f, 32767.0f));
        average += (level - average) / 44100;
        position += 1 + std::clamp((average - kTarget) * 4e-6, -0.004, 0.004);
    }

  private:
    static constexpr int kBuffers = 16, kFrames = 256, kTarget = 1536, kRing = 16384; // target: 35 ms
    static constexpr int kTaps = 24, kPhases = 256;
    float filter[kPhases + 1][kTaps];
    HWAVEIN device = nullptr;
    std::mutex mutex;
    WAVEHDR headers[kBuffers];
    int16_t data[kBuffers][kFrames * 2];
    int16_t ring[kRing][2];
    uint64_t written = 0;
    double position = 0, average = 0;
    int current = 0, channels = 2;
    bool playing = false;

    void openDevice(UINT index)
    {
        static const struct
        {
            DWORD rate;
            int channels;
        } kFormats[] = { { 44118, 2 }, { 44100, 2 }, { 44118, 1 }, { 44100, 1 } };
        for (auto& format : kFormats)
        {
            WAVEFORMATEX f = {};
            f.wFormatTag = WAVE_FORMAT_PCM;
            f.nChannels = (WORD)format.channels;
            f.nSamplesPerSec = format.rate;
            f.wBitsPerSample = 16;
            f.nBlockAlign = (WORD)(format.channels * 2);
            f.nAvgBytesPerSec = format.rate * f.nBlockAlign;
            channels = format.channels;
            if (waveInOpen(&device, index, &f, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
                return;
            device = nullptr;
        }
    }
    void collect()
    {
        for (int n = 0; n < kBuffers && (*(volatile DWORD*)&headers[current].dwFlags & WHDR_DONE); n++)
        {
            const int16_t* p = data[current];
            int frames = (int)headers[current].dwBytesRecorded / (2 * channels);
            for (int i = 0; i < frames; i++, written++)
            {
                ring[written % kRing][0] = p[i * channels];
                ring[written % kRing][1] = p[i * channels + channels - 1];
            }
            waveInAddBuffer(device, &headers[current], sizeof(WAVEHDR));
            current = (current + 1) % kBuffers;
        }
    }
};

//---------------------------------------------------------------- MIDI

// A whole system exclusive message to an open MIDI output; waits until it is out.
bool sendLongMessage(HMIDIOUT out, const std::vector<uint8_t>& bytes)
{
    std::vector<char> buffer(bytes.begin(), bytes.end());
    MIDIHDR h = {};
    h.lpData = buffer.data();
    h.dwBufferLength = h.dwBytesRecorded = (DWORD)buffer.size();
    if (midiOutPrepareHeader(out, &h, sizeof(h)) != MMSYSERR_NOERROR)
        return false;
    bool ok = midiOutLongMsg(out, &h, sizeof(h)) == MMSYSERR_NOERROR;
    for (int i = 0; ok && !(h.dwFlags & MHDR_DONE) && i < 100; i++)
        Sleep(10);
    midiOutUnprepareHeader(out, &h, sizeof(h));
    return ok;
}

// Connects the MIDI jacks, or the USB MIDI interface, to devices of the PC. SysEx is not passed on.
class MidiPorts
{
  public:
    std::function<void(const uint8_t*, size_t)> received; // called on a system thread
    std::wstring inputName, outputName;

    static std::vector<std::wstring> inputs()
    {
        std::vector<std::wstring> names;
        for (UINT i = 0; i < midiInGetNumDevs(); i++)
        {
            MIDIINCAPSW c = {};
            midiInGetDevCapsW(i, &c, sizeof(c));
            names.push_back(c.szPname);
        }
        return names;
    }
    static std::vector<std::wstring> outputs()
    {
        std::vector<std::wstring> names;
        for (UINT i = 0; i < midiOutGetNumDevs(); i++)
        {
            MIDIOUTCAPSW c = {};
            midiOutGetDevCapsW(i, &c, sizeof(c));
            names.push_back(c.szPname);
        }
        return names;
    }
    // An empty name closes the port. False when the device cannot be opened.
    bool openInput(const std::wstring& name)
    {
        if (in)
        {
            midiInReset(in);
            midiInClose(in);
            in = nullptr;
        }
        inputName = name;
        if (name.empty())
            return true;
        auto names = inputs();
        for (size_t i = 0; i < names.size(); i++)
            if (names[i] == name &&
                midiInOpen(&in, (UINT)i, (DWORD_PTR)callback, (DWORD_PTR)this, CALLBACK_FUNCTION) == MMSYSERR_NOERROR)
                return midiInStart(in) == MMSYSERR_NOERROR;
        in = nullptr;
        return false;
    }
    bool openOutput(const std::wstring& name)
    {
        std::lock_guard lock(mutex);
        if (out)
        {
            midiOutReset(out);
            midiOutClose(out);
            out = nullptr;
        }
        status = 0;
        count = 0;
        outputName = name;
        if (name.empty())
            return true;
        auto names = outputs();
        for (size_t i = 0; i < names.size(); i++)
            if (names[i] == name && midiOutOpen(&out, (UINT)i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
                return true;
        out = nullptr;
        return false;
    }
    void close()
    {
        openInput({});
        openOutput({});
    }
    // A command for a real Tracker on this output (remote.h)
    bool sendSysEx(const std::vector<uint8_t>& bytes)
    {
        std::lock_guard lock(mutex);
        return out && sendLongMessage(out, bytes);
    }
    // One byte from the MIDI out jack
    void send(uint8_t v)
    {
        std::lock_guard lock(mutex);
        if (!out)
            return;
        if (v >= 0xF8)
        {
            midiOutShortMsg(out, v);
            return;
        }
        if (v & 0x80)
        {
            status = v == 0xF0 || v == 0xF7 ? 0 : v;
            count = 0;
        }
        else if (status)
            data[count++] = v;
        if (!status || count < dataBytes(status))
            return;
        midiOutShortMsg(out, status | (count > 0 ? data[0] << 8 : 0) | (count > 1 ? data[1] << 16 : 0));
        count = 0;
        if (status >= 0xF0)
            status = 0; // no running status for system messages
    }

  private:
    HMIDIIN in = nullptr;
    HMIDIOUT out = nullptr;
    std::mutex mutex;
    uint8_t status = 0, data[2] = {};
    int count = 0;

    static int dataBytes(uint8_t s)
    {
        if (s >= 0xF0)
            return s == 0xF2 ? 2 : s == 0xF1 || s == 0xF3 ? 1 : 0;
        return (s & 0xE0) == 0xC0 ? 1 : 2; // program change and channel pressure
    }
    static void CALLBACK callback(HMIDIIN, UINT msg, DWORD_PTR self, DWORD_PTR message, DWORD_PTR)
    {
        if (msg != MIM_DATA)
            return;
        uint8_t bytes[3] = { (uint8_t)message, (uint8_t)(message >> 8), (uint8_t)(message >> 16) };
        ((MidiPorts*)self)->received(bytes, 1 + dataBytes(bytes[0]));
    }
};

//---------------------------------------------------------------- machine thread

struct Picture
{
    Ft812 display;
    uint8_t pads[kPadCount] = {}; // LED brightness
};

class Machine
{
  public:
    HWND window = nullptr;
    std::string firmware, card, eepromPath;
    // Each firmware in the library keeps its settings next to it; others use this one.
    fs::path library, defaultEeprom;
    std::atomic<int> speed{ 0 }; // per cent of real time that would be possible
    std::atomic<uint64_t> faults{ 0 };
    MidiPorts midi, usbMidi;
    SoundIn recording;
    std::atomic<bool> usbCable{ true };
    SampleDrop drop; // samples dropped onto the window
    std::atomic<bool> extended{ false }; // the extended panel (soc.h), from the next start

    void start()
    {
        drop.report = [this](const std::string& text, bool problem) {
            if (problem)
                report(text);
            std::lock_guard lock(mutex);
            dropText = problem ? std::string() : text;
        };
        thread = std::thread([this] { loop(); });
    }
    // What became of the last dropped sample, for the title
    std::string dropStatus()
    {
        std::lock_guard lock(mutex);
        return dropText;
    }
    void stop()
    {
        quit = true;
        if (thread.joinable())
            thread.join();
    }
    void post(std::function<void(Soc&)> f)
    {
        std::lock_guard lock(mutex);
        commands.push_back(std::move(f));
    }
    // Switches off and on again, with the files that are set now
    void powerCycle(std::string newFirmware, std::string newCard)
    {
        std::lock_guard lock(mutex);
        nextFirmware = std::move(newFirmware);
        nextCard = std::move(newCard);
        commands.clear();
        restart = true;
    }
    bool takePicture(std::unique_ptr<Picture>& mine)
    {
        std::lock_guard lock(mutex);
        if (!fresh)
            return false;
        std::swap(mine, shared);
        fresh = false;
        return true;
    }
    // --- the debugger (debug.h); its window only sees snapshots
    std::atomic<bool> debugOpen{ false };
    bool debugPaused() const { return debugger.paused(); }
    void postDebug(std::function<void(Soc&, Debugger&)> f)
    {
        post([this, f = std::move(f)](Soc& soc) { f(soc, debugger); });
    }
    bool takeSnapshot(DebugSnapshot& mine)
    {
        std::lock_guard lock(mutex);
        if (!snapshotFresh)
            return false;
        std::swap(mine, snapshot);
        snapshotFresh = false;
        return true;
    }
    std::atomic<bool> stopAtStart{ false }; // the next start waits before the first instruction

    std::string takeProblem()
    {
        std::lock_guard lock(mutex);
        return std::exchange(problem, {});
    }

  private:
    std::thread thread;
    std::mutex mutex;
    std::vector<std::function<void(Soc&)>> commands;
    std::unique_ptr<Picture> shared = std::make_unique<Picture>();
    bool fresh = false, restart = true, justFlashed = false;
    std::string nextFirmware, nextCard, problem, dropText;
    std::atomic<bool> quit{ false };
    SoundOut sound;
    Debugger debugger;
    DebugSnapshot snapshot;
    bool snapshotFresh = false;

    void publishDebug(Soc& soc)
    {
        DebugSnapshot s;
        debugger.snapshot(soc, s);
        {
            std::lock_guard lock(mutex);
            snapshot = std::move(s);
            snapshotFresh = true;
        }
        PostMessageW(window, kMsgDebug, 0, 0);
    }
    void report(const std::string& text)
    {
        fprintf(stderr, "%s\n", text.c_str());
        fflush(stderr);
        {
            std::lock_guard lock(mutex);
            problem = text;
        }
        PostMessageW(window, kMsgProblem, 0, 0);
    }
    void saveEeprom(const Soc& soc)
    {
        std::ofstream f(fs::path(widen(eepromPath)), std::ios::binary);
        f.write((const char*)soc.eeprom.data(), (std::streamsize)soc.eeprom.size());
    }
    std::unique_ptr<Soc> powerOn()
    {
        std::string cardPath;
        {
            std::lock_guard lock(mutex);
            restart = false;
            firmware = nextFirmware;
            cardPath = card = nextCard;
        }
        auto soc = std::make_unique<Soc>();
        std::string error;
        if (firmware.empty())
            return nullptr;
        if (!soc->loadFirmware(firmware, error))
        {
            report(error);
            return nullptr;
        }
        if (!cardPath.empty() && !soc->insertCard(cardPath, error))
            report(error);
        fs::path own = eepromFor(library, fs::path(widen(firmware)));
        eepromPath = narrow((own.empty() ? defaultEeprom : own).wstring());
        std::ifstream f(fs::path(widen(eepromPath)), std::ios::binary);
        f.read((char*)soc->eeprom.data(), (std::streamsize)soc->eeprom.size());
        Soc* s = soc.get();
        soc->audioSink = [this, s](int16_t l, int16_t r) {
            if (!sound.ready())
                return;
            float gl, gr;
            s->codec.gain(gl, gr);
            auto scale = [](int16_t v, float g) { return (int16_t)std::clamp(v * g, -32768.0f, 32767.0f); };
            sound.push(scale(l, gl), scale(r, gr));
        };
        soc->audioSource = [this](int16_t& l, int16_t& r) { recording.pull(l, r); };
        // The bootloader flashed a new firmware from the card: it stays in the
        // library like in the flash of the device, and brings its own EEPROM.
        soc->onFlashed = [this, s] {
            const Soc::Flashed& f = s->flashed.back();
            saveEeprom(*s); // what the old firmware left, e.g. its start state
            std::string error;
            fs::path stored = storeFirmwareImage(library, f.name, f.image, error);
            if (stored.empty())
            {
                report(error);
                return;
            }
            firmware = narrow(stored.wstring());
            fs::path own = eepromFor(library, stored);
            eepromPath = narrow((own.empty() ? defaultEeprom : own).wstring());
            std::fill(s->eeprom.begin(), s->eeprom.end(), 0xFF);
            std::ifstream e(fs::path(widen(eepromPath)), std::ios::binary);
            e.read((char*)s->eeprom.data(), (std::streamsize)s->eeprom.size());
            justFlashed = true;
            fprintf(stderr, "[gui] the bootloader flashed %s\n", firmware.c_str());
            PostMessageW(window, kMsgFlashed, 0, (LPARAM) new std::string(firmware));
        };
        soc->midiSink = [this](uint8_t v) { midi.send(v); };
        soc->usbMidiSink = [this](uint8_t v) {
            if (!drop.fromFirmware(v)) // the answers of the CE to the emulator stay here
                usbMidi.send(v);
        };
        soc->extendedHeight = extended ? Ft812::kMaxHeight : 0;
        soc->reset();
        soc->setUsbCable(usbCable);
        fprintf(stderr, "[gui] started %s\n", firmware.c_str());
        fflush(stderr);
        return soc;
    }
    void publish(Soc& soc)
    {
        {
            std::lock_guard lock(mutex);
            shared->display.copyPicture(soc.display);
            for (int i = 0; i < kPadCount; i++)
                shared->pads[i] = soc.leds.brightness(i + 4 * (i / 12));
            fresh = true;
        }
        PostMessageW(window, kMsgFrame, 0, 0);
    }

    void loop()
    {
        timeBeginPeriod(1);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        if (!sound.open())
            report("No sound output is available; the emulation runs without sound.");
        using Clock = std::chrono::steady_clock;
        std::unique_ptr<Soc> soc;
        Clock::time_point base = Clock::now();
        uint64_t baseCycles = 0, lastAudio = 0, lastFrame = 0, seenWrites = ~0ull, seenLeds = ~0ull;
        uint64_t measured = 0;
        Clock::duration busy{};
        std::vector<uint8_t> savedEeprom;
        // The Tracker remembers that it was off and then waits for its power
        // button, so it gets one short press when nothing happened for a second.
        enum { kWatch, kPressed, kDone } autoPower = kWatch;
        Clock::time_point lastSnapshot{};
        bool wasPaused = false;
        uint64_t onCycles = 0, onAudio = 0, onWrites = 0; // at power-on, or when the bootloader started a firmware
        while (!quit)
        {
            bool again;
            std::vector<std::function<void(Soc&)>> todo;
            {
                std::lock_guard lock(mutex);
                again = restart;
                todo.swap(commands);
            }
            if (again)
            {
                if (soc)
                    saveEeprom(*soc);
                soc.reset(); // closes the card image before it is opened again
                soc = powerOn();
                if (soc)
                {
                    savedEeprom = soc->eeprom;
                    debugger.attach(*soc);
                    if (stopAtStart.exchange(false))
                        debugger.pause(*soc, "before the first instruction");
                }
                base = Clock::now();
                baseCycles = lastAudio = lastFrame = 0;
                seenWrites = seenLeds = ~0ull;
                faults = 0;
                autoPower = kWatch;
                onCycles = onAudio = onWrites = 0;
            }
            if (!soc)
            {
                Sleep(20);
                continue;
            }
            for (auto& f : todo)
                f(*soc);

            auto before = Clock::now();
            debugger.run(*soc, kCyclesPerMs);
            bool paused = debugger.paused();
            // A breakpoint is shown also when the window was closed.
            if ((debugOpen && (paused != wasPaused || !todo.empty() || before - lastSnapshot >= std::chrono::milliseconds(100))) ||
                (paused && !wasPaused))
            {
                lastSnapshot = before;
                publishDebug(*soc);
                if (paused && !wasPaused)
                    publish(*soc);
            }
            wasPaused = paused;
            if (paused)
            {
                Sleep(5);
                base = Clock::now();
                baseCycles = soc->cpu.cycles;
                continue;
            }
            if (soc->cpu.stopRequested && !soc->resetRequested)
            {
                if (debugOpen) // keep it, to look at what happened
                {
                    debugger.pause(*soc, "locked up: a fault inside the fault handler");
                    continue;
                }
                report("The processor has locked up: a fault happened inside the fault handler. See ptemu.log.");
                soc->cpu.stopRequested = false;
                publish(*soc);
                soc.reset();
                continue;
            }
            faults = soc->cpu.faultCount;
            drop.step(*soc, soc->cpu.cycles / kCyclesPerMs);
            if (!soc->bootloaderMessage.empty())
                report("The bootloader did not flash: " + std::exchange(soc->bootloaderMessage, {}) +
                       ". The old firmware starts again.");
            if (justFlashed)
            {
                justFlashed = false;
                savedEeprom = soc->eeprom;
                autoPower = kWatch;
                onCycles = soc->cpu.cycles;
                onAudio = soc->audioFrames;
                onWrites = soc->display.bytesWritten;
            }
            if (autoPower == kWatch && soc->cpu.cycles - onCycles >= 1000 * kCyclesPerMs)
            {
                bool asleep = soc->audioFrames == onAudio && soc->display.bytesWritten == onWrites;
                autoPower = asleep ? kPressed : kDone;
                if (asleep)
                    soc->setPin(2, 3, false);
            }
            else if (autoPower == kPressed && soc->cpu.cycles - onCycles >= 1200 * kCyclesPerMs)
            {
                autoPower = kDone;
                soc->setPin(2, 3, true);
            }
            if (soc->display.frames != lastFrame)
            {
                lastFrame = soc->display.frames;
                if (soc->display.bytesWritten != seenWrites || soc->leds.writes != seenLeds)
                {
                    seenWrites = soc->display.bytesWritten;
                    seenLeds = soc->leds.writes;
                    publish(*soc);
                }
            }

            // Without sound output the wall clock sets the pace.
            bool soundPaced = sound.ready() && soc->audioFrames != lastAudio;
            lastAudio = soc->audioFrames;
            auto now = Clock::now();
            busy += now - before;
            auto target = base + std::chrono::nanoseconds((soc->cpu.cycles - baseCycles) * 1000 / 180);
            if (soundPaced || now > target + std::chrono::milliseconds(100))
            {
                base = now;
                baseCycles = soc->cpu.cycles;
            }
            else if (target > now)
                std::this_thread::sleep_until(target);

            if (soc->cpu.cycles - measured >= 1000 * kCyclesPerMs || soc->cpu.cycles < measured)
            {
                // With sound the time includes waiting, so 100 means "keeps up".
                double seconds = std::chrono::duration<double>(busy).count();
                double guest = (double)(soc->cpu.cycles - std::min(measured, soc->cpu.cycles)) / 180e6;
                speed = seconds > 0 ? (int)std::lround(std::min(guest / seconds, 9.99) * 100) : 0;
                measured = soc->cpu.cycles;
                busy = {};
                if (soc->eeprom != savedEeprom)
                {
                    savedEeprom = soc->eeprom;
                    saveEeprom(*soc);
                }
            }
        }
        if (soc)
            saveEeprom(*soc);
        sound.close();
    }
};

//---------------------------------------------------------------- panel

struct Control
{
    enum Kind
    {
        kButton,
        kPad,
        kPower
    } kind;
    int index;
    RECT rect;
    const wchar_t* label;
    COLORREF tint = 0; // the colored caps of the real Tracker; 0 for the dark ones
    bool held = false, latched = false;
};

Machine machine;
HWND mainWindow;
std::vector<Control> controls;
std::unique_ptr<Picture> picture = std::make_unique<Picture>();
std::vector<uint32_t> shown; // the display picture in the size of the window
float shownScale = 0;
bool pictureFresh = false;
fs::path settingsFile;
std::string firmwarePath, cardPath;
// Full screen without frame and menu, and the display alone without the panel
// (each works without the other).
bool fullScreen = false, displayOnly = false;
WINDOWPLACEMENT windowedPlacement = {};
HMENU menuBar;
extern HMENU machineMenu;
SIZE displaySize = { Ft812::kWidth, Ft812::kHeight }; // of the last picture
SIZE designSize()
{
    // The display alone has the size the firmware gave it (larger for the extended panel)
    return displayOnly ? displaySize : SIZE{ kDesignWidth, kDesignHeight };
}
int wheelAngle = 0, wheelRest = 0;
int mouseControl = -1;
bool draggingWheel = false;
double dragAngle = 0;
std::map<int, int> heldKeys; // scan code -> control
const RECT kWheel = { 1005, 718, 1243, 956 }; // bottom right, like on the Tracker

// Positions after the front of the real Tracker: the display top left, 8 buttons
// below it and the pads below those; on the right a block of 3 x 5 buttons, after
// a gap 2 x 5 more (the lower row level with the 8 buttons), and the wheel at the
// bottom. The power button sits on the back of the Tracker; here at the corner.
void buildPanel()
{
    static const wchar_t* kLabels[25] = {
        L"Instrument\nParameters", L"Perform", L"File", L"Config", L"Master",
        L"Sample\nLoader", L"Sample\nPlayback", L"Sample\nEditor", L"Sample\nRecorder", L"Song",
        L"Note", L"Instrument", L"FX1", L"FX2", L"Pattern",
        L"Play", L"Copy", L"Insert", L"\x2191", L"Delete",
        L"Rec", L"Shift", L"\x2190", L"\x2193", L"\x2192" };
    static const std::map<int, COLORREF> kTints = { { 18, RGB(104, 216, 200) }, { 19, RGB(226, 222, 152) },
                                                    { 20, RGB(198, 136, 218) }, { 21, RGB(86, 202, 212) },
                                                    { 28, RGB(214, 112, 98) } };
    for (int i = 0; i < 8; i++)
        controls.push_back({ Control::kButton, i, { 29 + i * 100, 553, 111 + i * 100, 633 }, L"" });
    for (int i = 0; i < 25; i++)
    {
        int row = i / 5, x = 883 + (i % 5) * 100;
        int y = row < 3 ? 20 + row * 100 : 453 + (row - 3) * 100;
        Control c = { Control::kButton, 8 + i, { x, y, x + 83, y + 82 }, kLabels[i] };
        if (auto tint = kTints.find(8 + i); tint != kTints.end())
            c.tint = tint->second;
        controls.push_back(c);
    }
    for (int i = 0; i < kPadCount; i++)
    {
        int x = 22 + (int)std::lround((i % 12) * 67.8), y = 708 + (i / 12) * 68;
        controls.push_back({ Control::kPad, i, { x, y, x + 52, y + 52 }, L"" });
    }
    controls.push_back({ Control::kPower, 0, { 1290, 930, 1366, 962 }, L"Power" });
}

int findControl(Control::Kind kind, int index)
{
    for (size_t i = 0; i < controls.size(); i++)
        if (controls[i].kind == kind && controls[i].index == index)
            return (int)i;
    return -1;
}

void setControl(int which, bool pressed)
{
    Control& c = controls[which];
    if (c.held == pressed)
        return;
    c.held = pressed;
    Control::Kind kind = c.kind;
    int index = c.index;
    machine.post([=](Soc& soc) {
        if (kind == Control::kButton)
            soc.buttonKey(buttonKeyNumber(index), pressed);
        else if (kind == Control::kPad)
            soc.padKey(padKeyNumber(index), pressed);
        else
            soc.setPin(2, 3, !pressed);
    });
    InvalidateRect(mainWindow, nullptr, FALSE);
}

// The View menu: a screen of the Tracker opens by pressing its button. The
// button goes up again after a moment, as if by hand.
constexpr UINT kTimerScreen = 2;
int screenControl = -1;
struct Screen
{
    int button; // 0: a separator
    const wchar_t* name;
};
const Screen kScreens[] = { { 22, L"&Pattern" }, { 17, L"&Song" }, { 0, nullptr },
                            { 8, L"&Instrument Parameters" }, { 13, L"Sample &Loader" }, { 14, L"Sample Play&back" },
                            { 15, L"Sample &Editor" }, { 16, L"Sample &Recorder" }, { 0, nullptr },
                            { 9, L"Per&form" }, { 12, L"&Master" }, { 10, L"F&ile" }, { 11, L"&Config" } };
void releaseScreenButton()
{
    KillTimer(mainWindow, kTimerScreen);
    if (int c = std::exchange(screenControl, -1); c >= 0)
        setControl(c, false);
}
void openScreen(int button)
{
    releaseScreenButton();
    int c = findControl(Control::kButton, button);
    if (c < 0 || controls[c].held)
        return;
    screenControl = c;
    setControl(c, true);
    SetTimer(mainWindow, kTimerScreen, 100, nullptr);
}

void turnWheel(int steps)
{
    if (!steps)
        return;
    wheelAngle += steps;
    machine.post([=](Soc& soc) { soc.turnEncoder(steps * 4); });
    InvalidateRect(mainWindow, nullptr, FALSE);
}

// Scan codes, so that the positions stay the same on every keyboard layout.
int controlForKey(int scan, bool extended)
{
    auto button = [](int i) { return findControl(Control::kButton, i); };
    auto pad = [](int i) { return findControl(Control::kPad, i); };
    if (extended)
    {
        switch (scan)
        {
            case 0x48: return button(26); // arrows
            case 0x50: return button(31);
            case 0x4B: return button(30);
            case 0x4D: return button(32);
            case 0x52: return button(25); // Ins
            case 0x53: return button(27); // Del
            case 0x47: return button(22); // Home: Pattern
            case 0x4F: return button(17); // End: Song
            case 0x1D: return button(24); // right Ctrl: Copy
            default: return -1;
        }
    }
    if (scan >= 0x3B && scan <= 0x42)
        return button(scan - 0x3B); // F1..F8
    switch (scan)
    {
        case 0x39: return button(23); // Space: Play
        case 0x1C: return button(28); // Enter: Rec
        case 0x2A: return button(29); // left Shift
        case 0x36: return button(29);
        case 0x0E: return button(27); // Backspace: Delete
        case 0x43: return button(10); // F9: File
        case 0x44: return button(8);  // F10: Params
        case 0x57: return button(13); // F11: Sample Load
        case 0x58: return button(12); // F12: Master
        case 0x2B: return pad(35);
        case 0x56: return pad(36);
        default: break;
    }
    if (scan >= 0x02 && scan <= 0x0D)
        return pad(scan - 0x02);
    if (scan >= 0x10 && scan <= 0x1B)
        return pad(12 + scan - 0x10);
    if (scan >= 0x1E && scan <= 0x28)
        return pad(24 + scan - 0x1E);
    if (scan >= 0x2C && scan <= 0x35)
        return pad(37 + scan - 0x2C);
    return -1;
}

void releaseAll()
{
    heldKeys.clear();
    for (size_t i = 0; i < controls.size(); i++)
    {
        controls[i].latched = false;
        setControl((int)i, false);
    }
    mouseControl = -1;
    draggingWheel = false;
}

//---------------------------------------------------------------- drawing

// The panel keeps its proportions; spare room is left empty on both sides.
struct View
{
    double scale;
    double x, y;
};
View viewFor(int width, int height)
{
    SIZE d = designSize();
    double s = std::max(0.05, std::min((double)width / d.cx, (double)height / d.cy));
    return { s, std::round((width - d.cx * s) / 2), std::round((height - d.cy * s) / 2) };
}

void drawDisplay(HDC dc, const View& v)
{
    // The picture of the extended panel is larger than the display of the
    // design; there it is fitted in. Alone on screen the design is its size.
    int pw = picture->display.width(), ph = picture->display.height();
    double boxW = displayOnly ? pw : Ft812::kWidth, boxH = displayOnly ? ph : Ft812::kHeight;
    double fit = std::min(boxW / pw, boxH / ph);
    double s = v.scale * fit; // window pixels per display pixel
    // Below the real size the picture is drawn once and shrunk.
    float scale = (float)std::max(1.0, s);
    if (pictureFresh || scale != shownScale || shown.size() != (size_t)Ft812::scaled(pw, scale) * Ft812::scaled(ph, scale))
    {
        picture->display.render(shown, scale);
        shownScale = scale;
        pictureFresh = false;
    }
    int w = Ft812::scaled(pw, scale), h = Ft812::scaled(ph, scale);
    int margin = displayOnly ? 0 : 20; // where the display sits in the design
    int left = (int)std::lround(v.x + (margin + (boxW - pw * fit) / 2) * v.scale);
    int top = (int)std::lround(v.y + (margin + (boxH - ph * fit) / 2) * v.scale);
    BITMAPINFO info = {};
    info.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0 };
    if (s >= 1)
        SetDIBitsToDevice(dc, left, top, w, h, 0, 0, 0, h, shown.data(), &info, DIB_RGB_COLORS);
    else
    {
        SetStretchBltMode(dc, HALFTONE);
        StretchDIBits(dc, left, top, Ft812::scaled(pw, (float)s), Ft812::scaled(ph, (float)s), 0, 0, w, h,
                      shown.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    }
}

void drawPanel(HDC dc, int width, int height)
{
    using namespace Gdiplus;
    View v = viewFor(width, height);
    RECT all = { 0, 0, width, height };
    HBRUSH back = CreateSolidBrush(displayOnly ? RGB(0, 0, 0) : RGB(34, 34, 37));
    FillRect(dc, &all, back);
    DeleteObject(back);
    drawDisplay(dc, v);
    if (displayOnly)
        return;

    {
        // Shapes with smooth edges, in design units
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.TranslateTransform((REAL)v.x, (REAL)v.y);
        g.ScaleTransform((REAL)v.scale, (REAL)v.scale);
        Pen edge(Color(70, 70, 76), 1);
        for (const Control& c : controls)
        {
            Color color(52, 52, 57);
            if (c.tint)
                color = Color(GetRValue(c.tint), GetGValue(c.tint), GetBValue(c.tint));
            if (c.kind == Control::kPad)
            {
                BYTE b = (BYTE)(std::pow(picture->pads[c.index] / 255.0, 1 / 2.4) * 200);
                color = Color(44 + b, 44 + b, 48 + b);
            }
            if (c.held)
                color = Color(60, 150, 215);
            REAL l = c.rect.left + 0.5f, t = c.rect.top + 0.5f, r = c.rect.right - 0.5f, b = c.rect.bottom - 0.5f, d = 10;
            GraphicsPath path;
            path.AddArc(l, t, d, d, 180, 90);
            path.AddArc(r - d, t, d, d, 270, 90);
            path.AddArc(r - d, b - d, d, d, 0, 90);
            path.AddArc(l, b - d, d, d, 90, 90);
            path.CloseFigure();
            SolidBrush fill(color);
            g.FillPath(&fill, &path);
            g.DrawPath(&edge, &path);
        }
        SolidBrush wheel(Color(48, 48, 53)), dot(Color(150, 150, 158));
        REAL size = (REAL)(kWheel.right - kWheel.left);
        g.FillEllipse(&wheel, (REAL)kWheel.left, (REAL)kWheel.top, size, size);
        g.DrawEllipse(&edge, (REAL)kWheel.left + 0.5f, (REAL)kWheel.top + 0.5f, size - 1, size - 1);
        double a = wheelAngle * 2 * 3.14159265 / 24;
        REAL cx = (kWheel.left + kWheel.right) / 2.0f, cy = (kWheel.top + kWheel.bottom) / 2.0f;
        REAL reach = size * 0.33f, dotSize = size * 0.137f;
        REAL dx = cx + (REAL)(reach * std::sin(a)), dy = cy - (REAL)(reach * std::cos(a));
        g.FillEllipse(&dot, dx - dotSize / 2, dy - dotSize / 2, dotSize, dotSize);
    }

    // Labels as ClearType text in the size of the window
    HFONT font = CreateFontW(-(int)std::lround(13 * v.scale), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                             CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(225, 225, 230));
    for (const Control& c : controls)
    {
        if (!*c.label)
            continue;
        SetTextColor(dc, c.tint && !c.held ? RGB(30, 30, 34) : RGB(225, 225, 230));
        RECT r = { (LONG)std::lround(v.x + c.rect.left * v.scale), (LONG)std::lround(v.y + c.rect.top * v.scale),
                   (LONG)std::lround(v.x + c.rect.right * v.scale), (LONG)std::lround(v.y + c.rect.bottom * v.scale) };
        RECT size = r;
        DrawTextW(dc, c.label, -1, &size, DT_CENTER | DT_CALCRECT);
        r.top += (r.bottom - r.top - (size.bottom - size.top)) / 2;
        DrawTextW(dc, c.label, -1, &r, DT_CENTER);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
}

void paint(HWND w)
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
        drawPanel(memory, r.right, r.bottom);
        BitBlt(dc, 0, 0, r.right, r.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old);
        DeleteObject(bitmap);
        DeleteDC(memory);
    }
    EndPaint(w, &ps);
}

void updateTitle()
{
    static std::string labelFor, label; // reading the file once per firmware is enough
    if (labelFor != firmwarePath)
    {
        labelFor = firmwarePath;
        label = firmwarePath.empty() ? std::string() : firmwareLabel(fs::path(widen(firmwarePath)));
    }
    std::wstring title = L"PT Emulator";
    if (!label.empty())
        title += L" - " + widen(label);
    if (cardPath.empty())
        title += L" - no SD card";
    int speed = machine.speed;
    if (machine.debugPaused())
        title += L" - stopped by the debugger";
    else if (speed)
        title += L" - " + std::to_wstring(speed) + L" %";
    if (std::string s = machine.dropStatus(); !s.empty())
        title += L" - " + widen(s);
    if (uint64_t n = machine.faults)
        title += L" - " + std::to_wstring(n) + L" CPU FAULT(S), see ptemu.log";
    SetWindowTextW(mainWindow, title.c_str());
}

//---------------------------------------------------------------- files

// Files below the program folder are stored relative to it, so the folder can move.
std::string storedPath(const std::string& path)
{
    fs::path p = fs::path(widen(path)).lexically_relative(settingsFile.parent_path());
    return p.empty() || *p.begin() == ".." ? path : narrow(p.wstring());
}
std::string fullPath(const std::string& stored)
{
    return stored.empty() ? stored : narrow((settingsFile.parent_path() / widen(stored)).wstring());
}
// The MIDI output of a real Tracker on USB; empty when there is none. Only the
// firmware writer asks for it, to switch on the USB storage mode of the device.
std::wstring realTrackerOutput()
{
    for (const std::wstring& name : MidiPorts::outputs())
        if (name.find(L"Tracker") != std::wstring::npos)
            return name;
    return {};
}
// Sends a command of remote.h to the real Tracker. False when there is none
// or the message could not be sent; whether the Tracker understood it (it
// needs the CE with "_EP") shows only in what it does.
bool askRealTracker(uint8_t command)
{
    std::wstring name = realTrackerOutput();
    if (name.empty())
        return false;
    std::vector<uint8_t> m = remote::message(command);
    bool ok = false;
    if (name == machine.usbMidi.outputName) // open already: Windows lets one program in
        ok = machine.usbMidi.sendSysEx(m);
    else if (name == machine.midi.outputName)
        ok = machine.midi.sendSysEx(m);
    else
    {
        auto names = MidiPorts::outputs();
        for (size_t i = 0; i < names.size() && !ok; i++)
        {
            HMIDIOUT out;
            if (names[i] == name && midiOutOpen(&out, (UINT)i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR)
            {
                ok = sendLongMessage(out, m);
                midiOutClose(out);
            }
        }
    }
    fprintf(stderr, "[remote] command %02X to %s: %s\n", command, narrow(name).c_str(), ok ? "sent" : "cannot be sent");
    fflush(stderr);
    return ok;
}

void startFirmware(const std::string& path);
// Files dropped onto the window: WAV files go into the next free instrument
// slots of the emulated Tracker (remote.h); a single other file is taken for
// a firmware to start.
void dropFiles(const std::vector<fs::path>& files)
{
    std::vector<fs::path> samples;
    std::wstring refused;
    for (const fs::path& f : files)
    {
        std::wstring ext = f.extension().wstring();
        for (wchar_t& c : ext)
            c = (wchar_t)towlower(c);
        if (ext == L".wav")
            samples.push_back(f);
        else if (ext == L".aif" || ext == L".aiff" || ext == L".mp3" || ext == L".flac" || ext == L".ogg" ||
                 ext == L".m4a")
            refused += L"\n" + f.filename().wstring();
        else if (files.size() == 1)
        {
            startFirmware(narrow(f.wstring()));
            return;
        }
    }
    if (!refused.empty())
        MessageBoxW(mainWindow, (L"The Tracker loads WAV files only; these are left out:" + refused).c_str(),
                    L"PT Emulator", MB_ICONINFORMATION);
    if (samples.empty())
        return;
    if (cardPath.empty())
    {
        MessageBoxW(mainWindow, L"There is no SD card in the emulated Tracker to put the samples on.",
                    L"PT Emulator", MB_ICONINFORMATION);
        return;
    }
    for (const fs::path& f : samples)
    {
        std::ifstream in(f, std::ios::binary);
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), {});
        if (data.size() < 12 || memcmp(data.data(), "RIFF", 4) != 0 || memcmp(data.data() + 8, "WAVE", 4) != 0)
        {
            MessageBoxW(mainWindow, (f.filename().wstring() + L" is not a WAV file.").c_str(), L"PT Emulator",
                        MB_ICONINFORMATION);
            continue;
        }
        std::string name; // the card gets plain ASCII names
        for (wchar_t c : f.filename().wstring())
            name += c >= 0x20 && c < 0x7F ? (char)c : '_';
        fprintf(stderr, "[drop] %s dropped\n", narrow(f.wstring()).c_str());
        fflush(stderr);
        machine.drop.add(name, std::move(data));
    }
}

void saveSettings()
{
    std::ofstream f(settingsFile);
    f << "firmware=" << storedPath(firmwarePath) << "\ncard=" << storedPath(cardPath)
      << "\nmidiin=" << narrow(machine.midi.inputName) << "\nmidiout=" << narrow(machine.midi.outputName)
      << "\naudioin=" << narrow(machine.recording.name) << "\nusb=" << (machine.usbCable ? 1 : 0)
      << "\nusbmidiin=" << narrow(machine.usbMidi.inputName) << "\nusbmidiout=" << narrow(machine.usbMidi.outputName)
      << "\nfullscreen=" << (fullScreen ? 1 : 0)
      << "\ndisplayonly=" << (displayOnly ? 1 : 0) << "\nextended=" << (machine.extended ? 1 : 0)
      << "\n";
}
void loadSettings()
{
    std::ifstream f(settingsFile);
    std::string line;
    while (std::getline(f, line))
    {
        if (line.starts_with("firmware="))
            firmwarePath = fullPath(line.substr(9));
        else if (line.starts_with("card="))
            cardPath = fullPath(line.substr(5));
        else if (line.starts_with("midiin="))
            machine.midi.inputName = widen(line.substr(7));
        else if (line.starts_with("midiout="))
            machine.midi.outputName = widen(line.substr(8));
        else if (line.starts_with("audioin="))
            machine.recording.name = widen(line.substr(8));
        else if (line.starts_with("usb="))
            machine.usbCable = line.substr(4) != "0";
        else if (line.starts_with("fullscreen="))
            fullScreen = line.substr(11) != "0";
        else if (line.starts_with("displayonly="))
            displayOnly = line.substr(12) != "0";
        else if (line.starts_with("extended="))
            machine.extended = line.substr(9) != "0";
        else if (line.starts_with("usbmidiin="))
            machine.usbMidi.inputName = widen(line.substr(10));
        else if (line.starts_with("usbmidiout="))
            machine.usbMidi.outputName = widen(line.substr(11));
    }
}
std::string askFile(const wchar_t* title, const wchar_t* filter, const std::string& startFrom, bool save)
{
    wchar_t path[MAX_PATH] = L"";
    std::wstring folder = fs::path(widen(startFrom)).parent_path().wstring();
    OPENFILENAMEW o = {};
    o.lStructSize = sizeof(o);
    o.hwndOwner = mainWindow;
    o.lpstrFilter = filter;
    o.lpstrFile = path;
    o.nMaxFile = MAX_PATH;
    o.lpstrTitle = title;
    o.lpstrInitialDir = folder.empty() ? nullptr : folder.c_str();
    o.lpstrDefExt = save ? L"vhd" : nullptr;
    o.Flags = OFN_NOCHANGEDIR | (save ? OFN_PATHMUSTEXIST : OFN_FILEMUSTEXIST);
    BOOL ok = save ? GetSaveFileNameW(&o) : GetOpenFileNameW(&o);
    return ok ? narrow(path) : std::string();
}
void showDebugger();
void showLoad();
void restartMachine()
{
    releaseAll();
    machine.powerCycle(firmwarePath, cardPath);
    saveSettings();
    updateTitle();
}
// Takes a firmware into the library (a copy in the folder of its kind) and starts it.
void startFirmware(const std::string& path)
{
    std::string error;
    fs::path inLibrary = importFirmware(machine.library, fs::path(widen(path)), error);
    if (inLibrary.empty())
    {
        MessageBoxW(mainWindow, widen(error).c_str(), L"PT Emulator", MB_ICONWARNING);
        return;
    }
    firmwarePath = narrow(inLibrary.wstring());
    fprintf(stderr, "[gui] firmware %s is %s\n", path.c_str(), firmwarePath.c_str());
    restartMachine();
}

// Puts the running firmware onto the SD card of a real Tracker (see
// firmware_writer.h). Only a file is written; the Tracker's own bootloader
// flashes it later, when the update is started on the device.
void writeToTracker()
{
    const wchar_t* title = L"Write firmware to a Tracker";
    auto say = [&](const std::string& text, UINT flags) {
        return MessageBoxW(mainWindow, widen(text).c_str(), title, flags);
    };
    if (firmwarePath.empty())
    {
        say("Start the firmware in the emulator first; the running firmware is the one that gets written.",
            MB_ICONINFORMATION);
        return;
    }
    fs::path source = fs::path(widen(firmwarePath));
    // A newer build than the copy in the library (Ctrl+R not pressed yet)
    if (fs::path newer = newerBuild(machine.library, source); !newer.empty())
    {
        int answer = say("There is a newer build of this firmware:\n" + narrow(newer.wstring()) +
                             "\n\nThe emulator still runs the older copy. Fetch the new build and write that one?",
                         MB_ICONQUESTION | MB_YESNOCANCEL);
        if (answer == IDCANCEL)
            return;
        if (answer == IDYES && refreshFirmware(machine.library, source))
        {
            fprintf(stderr, "[gui] copied the new build of %s\n", firmwarePath.c_str());
            restartMachine();
        }
    }
    std::string label = firmwareLabel(source), image;
    {
        std::ifstream f(source, std::ios::binary);
        image.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    ImageCheck check = checkFirmwareImage(image);
    if (!check.ok)
    {
        say(label + " is not written:\n" + check.problem, MB_ICONERROR);
        return;
    }
    {
        HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        ProbeResult probe = probeFirmware(image);
        SetCursor(old);
        if (!probe.problem.empty() &&
            say("Careful: " + label + " fails the test run: " + probe.problem +
                    ".\n\nThe Tracker will probably not start with it either. Then only a card reader, a working "
                    "firmware in /Firmware and the recessed button on the bottom help.\n\nWrite it anyway?",
                MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES)
            return;
    }

    // The drive: a Tracker in USB Storage mode, or its card in a card reader.
    std::vector<TrackerDrive> drives;
    bool asked = false;
    for (;;)
    {
        drives = findTrackerDrives();
        if (!drives.empty())
            break;
        // The CE with "_EP" switches on USB storage itself when asked.
        if (!asked && askRealTracker(remote::kStorageMode))
        {
            asked = true;
            HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            for (int i = 0; i < 30 && drives.empty(); i++)
            {
                Sleep(500);
                drives = findTrackerDrives();
            }
            SetCursor(old);
            if (!drives.empty())
                break;
        }
        if (say("No Tracker was found.\n\n"
                "Community Edition: on the Tracker choose Config > USB > Storage, connect it by USB and wait "
                "until Windows shows the drive (the Community Edition with \"_EP\" does this by itself).\n"
                "Other firmware: put the Tracker's SD card into a card reader.\n\nThen press Retry.",
                MB_ICONINFORMATION | MB_RETRYCANCEL) != IDRETRY)
            return;
    }
    TrackerDrive drive = drives[0];
    if (drives.size() > 1)
    {
        HMENU pick = CreatePopupMenu();
        AppendMenuW(pick, MF_STRING | MF_GRAYED, 0, L"Write to which drive?");
        for (size_t i = 0; i < drives.size(); i++)
            AppendMenuW(pick, MF_STRING, 1 + i, widen(drives[i].describe()).c_str());
        POINT at;
        GetCursorPos(&at);
        SetForegroundWindow(mainWindow);
        int chosen = TrackPopupMenu(pick, TPM_RETURNCMD | TPM_NONOTIFY, at.x, at.y, 0, mainWindow, nullptr);
        DestroyMenu(pick);
        if (chosen <= 0)
            return;
        drive = drives[chosen - 1];
    }

    // What is on the card already, and a fallback if nothing else is.
    std::string sourceName = narrow(source.filename().wstring()), name = suggestFirmwareName(sourceName);
    std::vector<std::string> onCard = listUpdateFiles(drive.root()), others;
    for (const std::string& n : onCard)
        if (n != name)
            others.push_back(n);
    bool same = sameFileOnCard(drive.root(), name, image);
    bool replaces = !same && std::find(onCard.begin(), onCard.end(), name) != onCard.end();
    std::string fallbackImage, fallbackName, fallbackLabel;
    if (others.empty())
        for (const LibraryEntry& e : listLibrary(machine.library))
        {
            std::error_code ec;
            if ((e.info.family != "Polyend Tracker CE" && e.info.family != "Polyend Tracker") ||
                fs::equivalent(e.file, source, ec))
                continue;
            std::ifstream f(e.file, std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::string n = suggestFirmwareName(narrow(e.file.filename().wstring()));
            if (n != name && checkFirmwareImage(data).ok)
            {
                fallbackImage = std::move(data);
                fallbackName = n;
                fallbackLabel = e.label;
                break;
            }
        }
    unsigned long long need = image.size() + fallbackImage.size() + (1 << 20);
    if (drive.freeBytes && drive.freeBytes < need)
    {
        say("There is not enough free space on " + drive.describe() + ".", MB_ICONERROR);
        return;
    }
    std::string text = "Write " + label + "\nas /Firmware/" + name + "\nto " + drive.describe() + "?\n\n";
    if (name != sourceName)
        text += "The name differs from " + sourceName + " so that the Tracker lists it and its bootloader can take it.\n";
    if (same)
        text += "This file is on the card already; it is only checked.\n";
    else if (replaces)
        text += "A different file with this name on the card is replaced.\n";
    if (!drive.tracker)
        text += "This drive is not a Tracker but looks like a Tracker card (card reader).\n";
    if (!fallbackName.empty())
        text += "There is no other firmware on the card. " + fallbackLabel + " is written as well, as /Firmware/" +
                fallbackName + ", to fall back to.\n";
    else if (others.empty())
        text += "There is no other firmware on the card to fall back to.\n";
    else
    {
        text += "Stays on the card to fall back to:";
        for (const std::string& n : others)
            text += " " + n;
        text += "\n";
    }
    text += "\nNothing is flashed now. The Tracker's bootloader flashes it when you start the update on the device.";
    if (say(text, MB_ICONQUESTION | MB_YESNO) != IDYES)
        return;

    std::string error;
    {
        HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        bool ok = (same || writeFirmwareFile(drive.root(), name, image, error)) &&
                  (fallbackName.empty() || sameFileOnCard(drive.root(), fallbackName, fallbackImage) ||
                   writeFirmwareFile(drive.root(), fallbackName, fallbackImage, error));
        SetCursor(old);
        if (!ok)
        {
            say("Writing failed: " + error + "\n\nThe firmware in the Tracker is unchanged.", MB_ICONERROR);
            return;
        }
    }
    fprintf(stderr, "[writer] /Firmware/%s on %s written and read back\n", name.c_str(), drive.describe().c_str());
    std::string ejectError;
    bool ejected = ejectDrive(drive, ejectError);
    if (!ejected)
        fprintf(stderr, "[writer] eject: %s\n", ejectError.c_str());
    text = "/Firmware/" + name + " is on the card and was read back correctly.\n";
    text += ejected ? "The drive is removed from Windows.\n\n"
                    : "Windows could not remove the drive: " + ejectError +
                          ". Use \"Safely remove hardware\" before you go on.\n\n";
    text += "Next, on the Tracker:\n";
    text += drive.tracker ? "1. Press Exit on the USB Storage screen.\n"
                          : "1. Put the card back into the Tracker and switch it on.\n";
    text += "2. Config > Firmware > Firmware update, choose " + name + ", then Yes.\n\n"
            "If the Tracker does not start with it afterwards: leave only a working firmware in /Firmware "
            "(card reader) and press the recessed button on the bottom with a paperclip.";
    say(text, ejected ? MB_ICONINFORMATION : MB_ICONWARNING);
}

std::vector<LibraryEntry> firmwareEntries; // as listed in the Firmware menu
HMENU firmwareMenu;

void setFullScreen(bool on)
{
    if (on)
    {
        windowedPlacement.length = sizeof(windowedPlacement);
        GetWindowPlacement(mainWindow, &windowedPlacement);
        MONITORINFO monitor = {};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(MonitorFromWindow(mainWindow, MONITOR_DEFAULTTONEAREST), &monitor);
        SetMenu(mainWindow, nullptr);
        SetWindowLongPtrW(mainWindow, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        const RECT& m = monitor.rcMonitor;
        SetWindowPos(mainWindow, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    }
    else if (fullScreen)
    {
        SetWindowLongPtrW(mainWindow, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetMenu(mainWindow, menuBar);
        SetWindowPlacement(mainWindow, &windowedPlacement);
        SetWindowPos(mainWindow, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    }
    fullScreen = on;
    CheckMenuItem(machineMenu, kMenuFullScreen, on ? MF_CHECKED : MF_UNCHECKED);
    InvalidateRect(mainWindow, nullptr, FALSE);
}

void setDisplayOnly(bool on)
{
    displayOnly = on;
    releaseAll(); // the controls are gone from the window
    CheckMenuItem(machineMenu, kMenuDisplayOnly, on ? MF_CHECKED : MF_UNCHECKED);
    if (!fullScreen && !IsZoomed(mainWindow))
    {
        // same width, the height of the new proportions
        RECT window, client;
        GetWindowRect(mainWindow, &window);
        GetClientRect(mainWindow, &client);
        SIZE d = designSize();
        int height = (int)((long long)client.right * d.cy / d.cx) + (window.bottom - window.top - client.bottom);
        SetWindowPos(mainWindow, nullptr, 0, 0, window.right - window.left, height, SWP_NOMOVE | SWP_NOZORDER);
    }
    InvalidateRect(mainWindow, nullptr, FALSE);
}

void fillFirmwareMenu()
{
    while (DeleteMenu(firmwareMenu, 0, MF_BYPOSITION))
        ;
    firmwareEntries = listLibrary(machine.library);
    std::string family;
    for (size_t i = 0; i < firmwareEntries.size() && i < 99; i++)
    {
        const LibraryEntry& e = firmwareEntries[i];
        if (i && e.info.family != family)
            AppendMenuW(firmwareMenu, MF_SEPARATOR, 0, nullptr);
        family = e.info.family;
        std::error_code error;
        bool active = !firmwarePath.empty() && fs::equivalent(fs::path(widen(firmwarePath)), e.file, error);
        AppendMenuW(firmwareMenu, MF_STRING | (active ? MF_CHECKED : 0), kMenuFirmware + i, widen(e.label).c_str());
    }
    if (firmwareEntries.empty())
        AppendMenuW(firmwareMenu, MF_STRING | MF_GRAYED, 0, L"(no firmware yet: drop a .ptf on the window)");
    AppendMenuW(firmwareMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(firmwareMenu, MF_STRING, kMenuOpen, L"&Open firmware...\tCtrl+O");
    AppendMenuW(firmwareMenu, MF_STRING, kMenuReload, L"&Reload firmware and restart\tCtrl+R");
    AppendMenuW(firmwareMenu, MF_STRING, kMenuFirmwareFolder, L"Show the firmware &folder");
    AppendMenuW(firmwareMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(firmwareMenu, MF_STRING, kMenuBootloader, L"Press the &bootloader button (flash from /Firmware on the card)");
    AppendMenuW(firmwareMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(firmwareMenu, MF_STRING | (firmwarePath.empty() ? MF_GRAYED : 0), kMenuWriteTracker,
                L"&Write the running firmware to a real Tracker...");
}
void saveScreenshot()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[64];
    snprintf(name, sizeof(name), "screenshot-%04d%02d%02d-%02d%02d%02d.bmp", t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
    fs::path path = settingsFile.parent_path() / name;
    std::vector<uint32_t> pixels;
    picture->display.render(pixels); // in the real resolution
    if (!writeBmp(path.string(), pixels, picture->display.width(), picture->display.height()))
        MessageBoxW(mainWindow, (L"Cannot write " + path.wstring()).c_str(), L"PT Emulator", MB_ICONWARNING);
}

// Lists the devices that are there when the menu opens
void fillDeviceMenu(HMENU menu, int first, const std::vector<std::wstring>& names, const std::wstring& current)
{
    while (DeleteMenu(menu, 0, MF_BYPOSITION))
        ;
    AppendMenuW(menu, MF_STRING | (current.empty() ? MF_CHECKED : 0), first, L"None");
    for (size_t i = 0; i < names.size() && i < 99; i++)
        AppendMenuW(menu, MF_STRING | (names[i] == current ? MF_CHECKED : 0), first + 1 + i, names[i].c_str());
}
HMENU midiInMenu, midiOutMenu, audioInMenu, usbMidiInMenu, usbMidiOutMenu, machineMenu;

void selectAudio(int id)
{
    wchar_t name[256] = L"";
    if (id != kMenuAudioIn)
        GetMenuStringW(audioInMenu, id, name, 256, MF_BYCOMMAND);
    if (!machine.recording.open(name))
        MessageBoxW(mainWindow,
                    (std::wstring(L"Cannot open the recording device ") + name +
                     L".\nCheck the microphone permission in the Windows privacy settings.").c_str(),
                    L"PT Emulator", MB_ICONWARNING);
    saveSettings();
}
void selectMidi(int id)
{
    bool usb = id >= kMenuUsbMidiIn;
    int first = usb ? kMenuUsbMidiIn : kMenuMidiIn;
    bool output = id >= first + 100;
    HMENU menu = usb ? (output ? usbMidiOutMenu : usbMidiInMenu) : (output ? midiOutMenu : midiInMenu);
    MidiPorts& ports = usb ? machine.usbMidi : machine.midi;
    wchar_t name[256] = L"";
    if (id != first && id != first + 100)
        GetMenuStringW(menu, id, name, 256, MF_BYCOMMAND);
    if (!(output ? ports.openOutput(name) : ports.openInput(name)))
        MessageBoxW(mainWindow, (std::wstring(L"Cannot open the MIDI device ") + name).c_str(), L"PT Emulator",
                    MB_ICONWARNING);
    saveSettings();
}

void command(int id)
{
    if (id >= kMenuScreen && id < kMenuScreen + 100)
        return openScreen(id - kMenuScreen);
    if (id >= kMenuFirmware && id < kMenuFirmware + 100)
    {
        size_t i = (size_t)(id - kMenuFirmware);
        if (i < firmwareEntries.size())
        {
            firmwarePath = narrow(firmwareEntries[i].file.wstring());
            restartMachine();
        }
        return;
    }
    if (id >= kMenuUsbMidiIn || (id >= kMenuMidiIn && id < kMenuAudioIn))
        return selectMidi(id);
    if (id >= kMenuAudioIn)
        return selectAudio(id);
    switch (id)
    {
        case kMenuOpen:
        {
            std::string p = askFile(L"Open firmware", L"Tracker firmware (*.ptf;*.hex)\0*.ptf;*.hex\0All files\0*.*\0",
                                    firmwarePath, false);
            if (!p.empty())
                startFirmware(p);
            break;
        }
        case kMenuReload: // after a new build: fetch it again from where it came from
            if (refreshFirmware(machine.library, fs::path(widen(firmwarePath))))
                fprintf(stderr, "[gui] copied the new build of %s\n", firmwarePath.c_str());
            restartMachine();
            break;
        case kMenuBootloader:
            if (cardPath.empty())
                MessageBoxW(mainWindow, L"There is no SD card in the Tracker, so the bootloader has nothing to flash.",
                            L"PT Emulator", MB_ICONINFORMATION);
            else
                machine.post([](Soc& soc) { soc.pressBootloaderButton(); });
            break;
        case kMenuWriteTracker:
            writeToTracker();
            break;
        case kMenuFirmwareFolder:
        {
            std::error_code e;
            fs::create_directories(machine.library, e);
            ShellExecuteW(mainWindow, L"open", machine.library.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case kMenuCard:
        {
            std::string p = askFile(L"Insert SD card image", L"Card images (*.vhd;*.img)\0*.vhd;*.img\0All files\0*.*\0",
                                    cardPath, false);
            if (p.empty())
                break;
            cardPath = p;
            machine.post([p](Soc& soc) {
                std::string error;
                if (!soc.insertCard(p, error))
                    fprintf(stderr, "%s\n", error.c_str());
            });
            saveSettings();
            updateTitle();
            break;
        }
        case kMenuEject:
            cardPath.clear();
            machine.post([](Soc& soc) { soc.ejectCard(); });
            saveSettings();
            updateTitle();
            break;
        case kMenuScreenshot: saveScreenshot(); break;
        case kMenuExit: DestroyWindow(mainWindow); break;
        case kMenuUsbCable:
        {
            bool plugged = !machine.usbCable;
            machine.usbCable = plugged;
            CheckMenuItem(machineMenu, kMenuUsbCable, plugged ? MF_CHECKED : MF_UNCHECKED);
            machine.post([plugged](Soc& soc) { soc.setUsbCable(plugged); });
            saveSettings();
            break;
        }
        case kMenuFullScreen:
            setFullScreen(!fullScreen);
            saveSettings();
            break;
        case kMenuDisplayOnly:
            setDisplayOnly(!displayOnly);
            saveSettings();
            break;
        case kMenuExtended: // the firmware sets its display up when it starts
            machine.extended = !machine.extended;
            CheckMenuItem(machineMenu, kMenuExtended, machine.extended ? MF_CHECKED : MF_UNCHECKED);
            saveSettings();
            restartMachine();
            break;
        case kMenuDebugger: showDebugger(); break;
        case kMenuLoad: showLoad(); break;
        case kMenuKeys:
            MessageBoxW(mainWindow,
                        L"Mouse\n"
                        L"  Left click: press a button or pad\n"
                        L"  Right click: hold it until the next right click (for Shift + ...)\n"
                        L"  Mouse wheel, or dragging the wheel: jog wheel\n\n"
                        L"Keyboard\n"
                        L"  F1 - F8: buttons below the screen\n"
                        L"  Arrow keys, Insert, Delete / Backspace, Shift\n"
                        L"  Space: Play     Enter: Rec     Right Ctrl: Copy\n"
                        L"  Home: Pattern     End: Song\n"
                        L"  F9: File   F10: Params   F11: Sample Load   F12: Master\n"
                        L"  Page Up / Page Down: jog wheel\n"
                        L"  Alt+Enter: full screen (Esc leaves it)     Ctrl+D: display only\n"
                        L"  Ctrl+B: debugger     Ctrl+L: CPU/IC load\n"
                        L"  The four letter and digit rows: pads",
                        L"Controls", MB_OK);
            break;
        default: break;
    }
}

DebugHost debugHost()
{
    DebugHost host;
    host.post = [](std::function<void(Soc&, Debugger&)> f) { machine.postDebug(std::move(f)); };
    host.opened = [](bool open) { machine.debugOpen = open; };
    host.take = [](DebugSnapshot& s) { return machine.takeSnapshot(s); };
    host.restartStopped = [] {
        machine.stopAtStart = true;
        restartMachine();
    };
    return host;
}
void showDebugger() { openDebugWindow(GetModuleHandleW(nullptr), debugHost()); }
void showLoad() { openLoadWindow(GetModuleHandleW(nullptr), debugHost()); }

//---------------------------------------------------------------- window

POINT designPoint(LPARAM l)
{
    RECT r;
    GetClientRect(mainWindow, &r);
    View v = viewFor(r.right, r.bottom);
    return { (LONG)std::floor((GET_X_LPARAM(l) - v.x) / v.scale), (LONG)std::floor((GET_Y_LPARAM(l) - v.y) / v.scale) };
}
double angleAt(POINT p)
{
    return std::atan2(p.x - (kWheel.left + kWheel.right) / 2.0, (kWheel.top + kWheel.bottom) / 2.0 - p.y);
}

LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
        case kMsgFrame:
            if (machine.takePicture(picture))
            {
                SIZE size = { picture->display.width(), picture->display.height() };
                if (size.cx != displaySize.cx || size.cy != displaySize.cy)
                {
                    displaySize = size; // the firmware set up the extended panel, or left it
                    fprintf(stderr, "[gui] display %ldx%ld\n", size.cx, size.cy);
                    if (displayOnly)
                        setDisplayOnly(true); // the window takes the new proportions
                }
                pictureFresh = true; // drawn when the window is painted
                InvalidateRect(w, nullptr, FALSE);
            }
            return 0;
        case kMsgProblem:
        {
            std::string text = machine.takeProblem();
            if (!text.empty())
                MessageBoxW(w, widen(text).c_str(), L"PT Emulator", MB_ICONWARNING);
            return 0;
        }
        case kMsgDebug:
            if (machine.debugPaused() && !debugWindowOpen())
                showDebugger();
            refreshDebugWindow();
            return 0;
        case kMsgFlashed: // the bootloader put a new firmware into the flash
        {
            std::unique_ptr<std::string> path((std::string*)lp);
            firmwarePath = *path;
            saveSettings();
            updateTitle();
            return 0;
        }
        case WM_INITMENUPOPUP:
            if ((HMENU)wp == firmwareMenu)
                fillFirmwareMenu();
            else if ((HMENU)wp == midiInMenu)
                fillDeviceMenu(midiInMenu, kMenuMidiIn, MidiPorts::inputs(), machine.midi.inputName);
            else if ((HMENU)wp == midiOutMenu)
                fillDeviceMenu(midiOutMenu, kMenuMidiOut, MidiPorts::outputs(), machine.midi.outputName);
            else if ((HMENU)wp == audioInMenu)
                fillDeviceMenu(audioInMenu, kMenuAudioIn, SoundIn::inputs(), machine.recording.name);
            else if ((HMENU)wp == usbMidiInMenu)
                fillDeviceMenu(usbMidiInMenu, kMenuUsbMidiIn, MidiPorts::inputs(), machine.usbMidi.inputName);
            else if ((HMENU)wp == usbMidiOutMenu)
                fillDeviceMenu(usbMidiOutMenu, kMenuUsbMidiOut, MidiPorts::outputs(), machine.usbMidi.outputName);
            return 0;
        case WM_TIMER:
            if (wp == kTimerScreen)
                releaseScreenButton();
            else
                updateTitle();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(w); return 0;
        case WM_COMMAND: command(LOWORD(wp)); return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        {
            if (displayOnly) // no controls in the window
                return 0;
            POINT p = designPoint(lp);
            bool right = msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK;
            for (size_t i = 0; i < controls.size(); i++)
            {
                if (!PtInRect(&controls[i].rect, p))
                    continue;
                if (right)
                {
                    controls[i].latched = !controls[i].latched;
                    setControl((int)i, controls[i].latched);
                }
                else
                {
                    mouseControl = (int)i;
                    setControl((int)i, true);
                    SetCapture(w);
                }
                return 0;
            }
            if (!right && PtInRect(&kWheel, p))
            {
                draggingWheel = true;
                dragAngle = angleAt(p);
                SetCapture(w);
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (draggingWheel)
            {
                constexpr double kPi = 3.14159265, kStep = 2 * kPi / 24;
                double d = angleAt(designPoint(lp)) - dragAngle;
                d -= 2 * kPi * std::round(d / (2 * kPi));
                int steps = (int)(d / kStep);
                dragAngle += steps * kStep;
                turnWheel(steps);
            }
            return 0;
        case WM_LBUTTONUP:
            if (mouseControl >= 0)
            {
                controls[mouseControl].latched = false;
                setControl(mouseControl, false);
            }
            mouseControl = -1;
            draggingWheel = false;
            ReleaseCapture();
            return 0;
        case WM_MOUSEWHEEL:
            wheelRest += GET_WHEEL_DELTA_WPARAM(wp);
            turnWheel(-(wheelRest / WHEEL_DELTA)); // rolling towards you turns clockwise, like scrolling down
            wheelRest %= WHEEL_DELTA;
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        {
            int scan = (lp >> 16) & 0xFF;
            bool extended = lp >> 24 & 1, repeat = lp >> 30 & 1;
            if (msg == WM_SYSKEYDOWN && scan != 0x44)
                break;
            if (scan == 0x01 && fullScreen) // Esc
            {
                setFullScreen(false);
                saveSettings();
                return 0;
            }
            if (extended && (scan == 0x49 || scan == 0x51)) // Page Up, Page Down
            {
                turnWheel(scan == 0x49 ? -1 : 1);
                return 0;
            }
            // Left Ctrl belongs to the menu shortcuts.
            if (repeat || (GetKeyState(VK_LCONTROL) & 0x8000))
                return 0;
            int c = controlForKey(scan, extended);
            if (c >= 0)
            {
                heldKeys[scan | extended << 8] = c;
                setControl(c, true);
            }
            return 0;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP:
        {
            auto it = heldKeys.find(((lp >> 16) & 0xFF) | (int)(lp >> 24 & 1) << 8);
            if (it != heldKeys.end())
            {
                int c = it->second;
                heldKeys.erase(it);
                setControl(c, false);
                return 0;
            }
            if (msg == WM_SYSKEYUP)
                break;
            return 0;
        }
        case WM_KILLFOCUS: releaseAll(); return 0;
        case WM_DROPFILES:
        {
            HDROP dropped = (HDROP)wp;
            std::vector<fs::path> files;
            for (UINT i = 0, n = DragQueryFileW(dropped, 0xFFFFFFFF, nullptr, 0); i < n; i++)
            {
                wchar_t path[MAX_PATH];
                if (DragQueryFileW(dropped, i, path, MAX_PATH))
                    files.push_back(path);
            }
            DragFinish(dropped);
            dropFiles(files);
            return 0;
        }
        case WM_SIZING: // keep the proportions
        {
            RECT* r = (RECT*)lp;
            SIZE d = designSize();
            const int kDesignWidth = d.cx, kDesignHeight = d.cy; // of the panel or of the display alone
            RECT frame = { 0, 0, 0, 0 };
            AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, TRUE);
            int fw = frame.right - frame.left, fh = frame.bottom - frame.top;
            if (wp == WMSZ_TOP || wp == WMSZ_BOTTOM)
                r->right = r->left + (r->bottom - r->top - fh) * kDesignWidth / kDesignHeight + fw;
            else if (wp == WMSZ_TOPLEFT || wp == WMSZ_TOPRIGHT)
                r->top = r->bottom - (r->right - r->left - fw) * kDesignHeight / kDesignWidth - fh;
            else
                r->bottom = r->top + (r->right - r->left - fw) * kDesignHeight / kDesignWidth + fh;
            return TRUE;
        }
        case WM_DESTROY: PostQuitMessage(0); return 0;
        default: break;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
} // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show)
{
    setlocale(LC_CTYPE, ".UTF8"); // file names are passed on as UTF-8
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    fs::path home = fs::path(exe).parent_path();
    settingsFile = home / "ptemu.ini";
    _wfreopen((home / "ptemu.log").c_str(), L"w", stderr);
    loadSettings();

    int argc;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++)
    {
        std::wstring arg = argv[i];
        if (arg == L"--card" && i + 1 < argc)
            cardPath = narrow(fs::absolute(argv[++i]).wstring());
        else
            firmwarePath = narrow(fs::absolute(arg).wstring());
    }
    LocalFree(argv);

    SetProcessDPIAware();
    Gdiplus::GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken;
    Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr);
    WNDCLASSW wc = {};
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW; // everything scales with the window
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1)); // res\ptemu.rc
    wc.lpszClassName = L"PtEmulator";
    RegisterClassW(&wc);

    HMENU file = CreatePopupMenu(), help = CreatePopupMenu(), bar = CreateMenu();
    firmwareMenu = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, kMenuCard, L"&Insert SD card...");
    AppendMenuW(file, MF_STRING, kMenuEject, L"&Eject SD card");
    AppendMenuW(file, MF_STRING | (machine.usbCable ? MF_CHECKED : 0), kMenuUsbCable, L"&USB cable connected");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, kMenuFullScreen, L"&Full screen\tAlt+Enter");
    AppendMenuW(file, MF_STRING | (displayOnly ? MF_CHECKED : 0), kMenuDisplayOnly, L"&Display only\tCtrl+D");
    AppendMenuW(file, MF_STRING | (machine.extended ? MF_CHECKED : 0), kMenuExtended,
                L"E&xtended panel: more rows (Community Edition \"_EP\")");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, kMenuScreenshot, L"Save &screenshot\tCtrl+S");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, kMenuExit, L"E&xit");
    AppendMenuW(help, MF_STRING, kMenuKeys, L"&Controls");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, L"&Machine");
    machineMenu = file;
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)firmwareMenu, L"&Firmware");
    HMENU view = CreatePopupMenu();
    for (const Screen& s : kScreens)
        AppendMenuW(view, s.button ? MF_STRING : MF_SEPARATOR, s.button ? kMenuScreen + s.button : 0, s.name);
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(view, MF_STRING, kMenuDebugger, L"&Debugger\tCtrl+B");
    AppendMenuW(view, MF_STRING, kMenuLoad, L"CPU/IC &Load\tCtrl+L");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)view, L"&View");
    HMENU midi = CreatePopupMenu();
    midiInMenu = CreatePopupMenu();
    midiOutMenu = CreatePopupMenu();
    usbMidiInMenu = CreatePopupMenu();
    usbMidiOutMenu = CreatePopupMenu();
    fillDeviceMenu(usbMidiInMenu, kMenuUsbMidiIn, {}, {});
    fillDeviceMenu(usbMidiOutMenu, kMenuUsbMidiOut, {}, {});
    audioInMenu = CreatePopupMenu();
    fillDeviceMenu(midiInMenu, kMenuMidiIn, {}, {});
    fillDeviceMenu(midiOutMenu, kMenuMidiOut, {}, {});
    fillDeviceMenu(audioInMenu, kMenuAudioIn, {}, {});
    HMENU audio = CreatePopupMenu();
    AppendMenuW(audio, MF_POPUP, (UINT_PTR)audioInMenu, L"&Line / microphone input");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)audio, L"&Audio");
    AppendMenuW(midi, MF_POPUP, (UINT_PTR)midiInMenu, L"&Input (MIDI jack)");
    AppendMenuW(midi, MF_POPUP, (UINT_PTR)midiOutMenu, L"&Output (MIDI jack)");
    AppendMenuW(midi, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(midi, MF_POPUP, (UINT_PTR)usbMidiInMenu, L"USB i&nput (PC to Tracker)");
    AppendMenuW(midi, MF_POPUP, (UINT_PTR)usbMidiOutMenu, L"USB o&utput (Tracker to PC)");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)midi, L"M&IDI");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"&Help");
    ACCEL accel[] = { { FCONTROL | FVIRTKEY, 'O', kMenuOpen },
                      { FCONTROL | FVIRTKEY, 'R', kMenuReload },
                      { FCONTROL | FVIRTKEY, 'S', kMenuScreenshot },
                      { FCONTROL | FVIRTKEY, 'D', kMenuDisplayOnly },
                      { FCONTROL | FVIRTKEY, 'B', kMenuDebugger },
                      { FCONTROL | FVIRTKEY, 'L', kMenuLoad },
                      { FALT | FVIRTKEY, VK_RETURN, kMenuFullScreen } };
    HACCEL accelerators = CreateAcceleratorTableW(accel, (int)std::size(accel));

    buildPanel();
    SIZE design = designSize(); // the panel, or the display alone
    RECT r = { 0, 0, design.cx, design.cy };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    RECT work;
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0))
    {
        // the frame stays, the panel inside shrinks with its proportions
        int frameW = (r.right - r.left) - design.cx, frameH = (r.bottom - r.top) - design.cy;
        double fit = std::min(1.0, std::min((double)(work.right - work.left - frameW) / design.cx,
                                            (double)(work.bottom - work.top - frameH) / design.cy) * 0.95);
        r = { 0, 0, (LONG)(design.cx * fit) + frameW, (LONG)(design.cy * fit) + frameH };
    }
    mainWindow = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"PT Emulator", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                 CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, bar, instance, nullptr);
    menuBar = bar;
    ShowWindow(mainWindow, show);
    if (fullScreen) // as it was left
    {
        fullScreen = false;
        setFullScreen(true);
    }
    machine.window = mainWindow;
    machine.library = home / "firmware";
    machine.defaultEeprom = home / "eeprom.bin"; // for a firmware outside of the library
    machine.midi.received = [](const uint8_t* bytes, size_t n) {
        machine.post([v = std::vector<uint8_t>(bytes, bytes + n)](Soc& soc) { soc.midiInput(v.data(), v.size()); });
    };
    // A device that is missing today stays selected in the settings.
    machine.usbMidi.received = [](const uint8_t* bytes, size_t n) {
        machine.post([v = std::vector<uint8_t>(bytes, bytes + n)](Soc& soc) { soc.usbMidiInput(v.data(), v.size()); });
    };
    machine.midi.openInput(std::wstring(machine.midi.inputName));
    machine.midi.openOutput(std::wstring(machine.midi.outputName));
    machine.usbMidi.openInput(std::wstring(machine.usbMidi.inputName));
    machine.usbMidi.openOutput(std::wstring(machine.usbMidi.outputName));
    machine.recording.open(std::wstring(machine.recording.name));
    if (firmwarePath.empty())
        command(kMenuOpen);
    else
        startFirmware(firmwarePath); // also files from older settings or the command line
    machine.start();
    SetTimer(mainWindow, 1, 1000, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (debugWindowMessage(msg) || TranslateAcceleratorW(mainWindow, accelerators, &msg))
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    machine.stop();
    machine.midi.close();
    machine.usbMidi.close();
    machine.recording.open({});
    Gdiplus::GdiplusShutdown(gdiplusToken);
    return 0;
}
