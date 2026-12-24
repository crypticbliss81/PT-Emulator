// Headless runner: boots a .ptf image and reports what it did.
#include "panel.h"
#include "remote.h"
#include "soc.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace fs = std::filesystem;

static void writeWav(const std::string& path, const std::vector<int16_t>& samples)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f)
        return;
    uint32_t bytes = (uint32_t)samples.size() * 2, rate = 44118;
    uint32_t header[11] = { 0x46464952, bytes + 36, 0x45564157, 0x20746D66, 16, 2u << 16 | 1, rate, rate * 4, 16u << 16 | 4,
                            0x61746164, bytes };
    fwrite(header, 4, 11, f);
    fwrite(samples.data(), 2, samples.size(), f);
    fclose(f);
}

// Reads a 16-bit PCM file as stereo frames. The sample rate is not converted.
static bool readWav(const std::string& path, std::vector<int16_t>& samples)
{
    std::ifstream f(path, std::ios::binary);
    char id[4];
    uint32_t size = 0, riff[3];
    uint16_t format[8] = {};
    if (!f.read((char*)riff, 12) || riff[0] != 0x46464952 || riff[2] != 0x45564157)
        return false;
    while (f.read(id, 4) && f.read((char*)&size, 4))
    {
        auto next = f.tellg() + (std::streamoff)(size + (size & 1));
        if (!memcmp(id, "fmt ", 4) && size >= 16)
            f.read((char*)format, 16);
        else if (!memcmp(id, "data", 4))
        {
            int channels = format[1];
            if (format[7] != 16 || channels < 1 || channels > 2)
                return false;
            std::vector<int16_t> data(size / 2);
            f.read((char*)data.data(), (std::streamsize)data.size() * 2);
            data.resize((size_t)f.gcount() / 2);
            for (size_t i = 0; i + channels <= data.size(); i += channels)
            {
                samples.push_back(data[i]);
                samples.push_back(data[i + channels - 1]);
            }
            return !samples.empty();
        }
        f.seekg(next);
    }
    return false;
}

// Something to do at a given time, for scripted runs
struct Action
{
    uint64_t ms;
    std::function<void(Soc&)> run;
};

int main(int argc, char** argv)
{
    if (argc == 5 && std::string(argv[1]) == "--make-card")
    {
        std::string error;
        if (!createCardImage(argv[2], argv[3], (uint32_t)atoi(argv[4]), error))
        {
            fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        printf("created %s\n", argv[3]);
        return 0;
    }
    if (argc < 2)
    {
        fprintf(stderr, "usage: ptemu-headless --make-card <folder> <image.vhd> <MB>\n       ptemu-headless <firmware.ptf> [--card image] [--ms N] [--screenshot file.bmp [--scale N]] [--dump-list] [--trace]\n"
                "         [--eeprom file] [--wav file] [--audio-in file.wav] [--press ms:b<button>|p<pad>|w] [--hold ms:length:b<button>|p<pad>|w] [--turn ms:steps] [--midi ms:hexbytes] [--usb [--usb-midi ms:hexbytes] [--drop ms:file.wav]] [--bootloader ms] [--extended height]\n");
        return 2;
    }
    auto soc = std::make_unique<Soc>();
    uint64_t ms = 1000;
    std::string screenshot, cardPath;
    bool dumpList = false;
    float scale = 1;
    std::string wavPath, eepromPath;
    std::vector<int16_t> input;
    size_t inputPos = 0;
    std::vector<int16_t> samples16;
    std::vector<Action> actions;
    auto addPress = [&](uint64_t at, uint64_t length, const std::string& key) {
        int n = atoi(key.c_str() + 1);
        for (bool down : { true, false })
            actions.push_back({ at + (down ? 0 : length), [=](Soc& s) {
                                   if (key[0] == 'p')
                                       s.padKey(padKeyNumber(n), down);
                                   else if (key[0] == 'w')
                                       s.setPin(2, 3, !down); // power button
                                   else
                                       s.buttonKey(buttonKeyNumber(n), down);
                               } });
    };
    std::string midiOut, usbMidiOut;
    int clocks = 0, usbClocks = 0;
    SampleDrop drop; // --drop: as dropped onto the window
    soc->usbMidiSink = [&](uint8_t v) {
        if (drop.fromFirmware(v))
            return;
        char t[8];
        snprintf(t, sizeof(t), v & 0x80 ? "\n  %02X" : " %02X", v);
        if (v < 0xF8 && usbMidiOut.size() < 4000)
            usbMidiOut += t;
        usbClocks += v == 0xF8;
    };
    soc->midiSink = [&](uint8_t v) {
        char t[8];
        snprintf(t, sizeof(t), v & 0x80 ? "\n  %02X" : " %02X", v);
        if (v < 0xF8 && midiOut.size() < 4000)
            midiOut += t;
        clocks += v == 0xF8;
    };
    for (int i = 2; i < argc; i++)
    {
        std::string arg = argv[i];
        if (arg == "--ms" && i + 1 < argc)
            ms = strtoull(argv[++i], nullptr, 10);
        else if (arg == "--card" && i + 1 < argc)
            cardPath = argv[++i];
        else if (arg == "--screenshot" && i + 1 < argc)
            screenshot = argv[++i];
        else if (arg == "--scale" && i + 1 < argc)
            scale = std::clamp((float)atof(argv[++i]), 1.0f, 8.0f);
        else if (arg == "--eeprom" && i + 1 < argc)
            eepromPath = argv[++i];
        else if (arg == "--wav" && i + 1 < argc)
            wavPath = argv[++i];
        else if (arg == "--audio-in" && i + 1 < argc)
        {
            if (!readWav(argv[++i], input))
            {
                fprintf(stderr, "cannot read %s: a 16-bit PCM WAV file is needed\n", argv[i]);
                return 2;
            }
            soc->audioSource = [&](int16_t& l, int16_t& r) { // repeats the file
                l = input[inputPos];
                r = input[inputPos + 1];
                inputPos = (inputPos + 2) % input.size();
            };
        }
        else if ((arg == "--press" || arg == "--hold" || arg == "--turn") && i + 1 < argc)
        {
            std::string v = argv[++i], rest = v.substr(v.find(':') + 1);
            uint64_t at = strtoull(v.c_str(), nullptr, 10);
            if (arg == "--press")
                addPress(at, 80, rest);
            else if (arg == "--hold")
                addPress(at, strtoull(rest.c_str(), nullptr, 10), rest.substr(rest.find(':') + 1));
            else
                actions.push_back({ at, [n = atoi(rest.c_str())](Soc& s) { s.turnEncoder(n * 4); } });
        }
        else if (arg == "--bootloader" && i + 1 < argc) // the recessed reset button
            actions.push_back({ strtoull(argv[++i], nullptr, 10), [](Soc& s) { s.pressBootloaderButton(); } });
        else if (arg == "--usb")
            soc->setUsbCable(true);
        else if (arg == "--extended" && i + 1 < argc) // the extended panel, up to this high
            soc->extendedHeight = (uint16_t)std::clamp(atoi(argv[++i]), 0, (int)Ft812::kMaxHeight);
        else if ((arg == "--midi" || arg == "--usb-midi") && i + 1 < argc)
        {
            bool overUsb = arg == "--usb-midi";
            std::string v = argv[++i], hex = v.substr(v.find(58) + 1);
            std::vector<uint8_t> bytes;
            for (size_t k = 0; k + 1 < hex.size(); k += 2)
                bytes.push_back((uint8_t)strtoul(hex.substr(k, 2).c_str(), nullptr, 16));
            actions.push_back({ strtoull(v.c_str(), nullptr, 10),
                                [=](Soc& s) {
                                    overUsb ? s.usbMidiInput(bytes.data(), bytes.size()) : s.midiInput(bytes.data(), bytes.size());
                                } });
        }
        else if (arg == "--drop" && i + 1 < argc)
        {
            std::string v = argv[++i];
            fs::path file = v.substr(v.find(58) + 1);
            std::ifstream f(file, std::ios::binary);
            std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
            actions.push_back({ strtoull(v.c_str(), nullptr, 10),
                                [&drop, name = file.filename().string(), data](Soc&) { drop.add(name, data); } });
        }
        else if (arg == "--dump-list")
            dumpList = true;
        else if (arg == "--trace")
            soc->trace = true;
        else
        {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }
    std::string error;
    if (!soc->loadFirmware(argv[1], error))
    {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!cardPath.empty() && !soc->insertCard(cardPath, error))
    {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!eepromPath.empty())
    {
        std::ifstream f(eepromPath, std::ios::binary);
        f.read((char*)soc->eeprom.data(), (std::streamsize)soc->eeprom.size());
    }
    if (!wavPath.empty())
        soc->audioSink = [&, s = soc.get()](int16_t l, int16_t r) {
            float gl, gr;
            s->codec.gain(gl, gr);
            samples16.push_back((int16_t)std::clamp(l * gl, -32768.0f, 32767.0f));
            samples16.push_back((int16_t)std::clamp(r * gr, -32768.0f, 32767.0f));
        };
    std::stable_sort(actions.begin(), actions.end(), [](const Action& a, const Action& b) { return a.ms < b.ms; });
    size_t nextAction = 0;
    soc->reset();

    // Sample the program counter once per emulated 100 us to find hot loops.
    std::map<uint32_t, uint64_t> samples;
    auto start = std::chrono::steady_clock::now();
    uint64_t total = ms * 180000;
    while (soc->cpu.cycles < total)
    {
        while (nextAction < actions.size() && soc->cpu.cycles >= actions[nextAction].ms * 180000)
            actions[nextAction++].run(*soc);
        soc->run(18000);
        drop.step(*soc, soc->cpu.cycles / 180000);
        samples[soc->cpu.npc & ~15u]++;
        if (soc->cpu.stopRequested && !soc->resetRequested)
            break;
    }
    double host = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!eepromPath.empty())
    {
        std::ofstream f(eepromPath, std::ios::binary);
        f.write((const char*)soc->eeprom.data(), (std::streamsize)soc->eeprom.size());
    }
    Cpu& c = soc->cpu;
    double guest = c.cycles / 180e6;
    printf("emulated %.3f s in %.3f s (%.2fx real time), %.1f M instructions, %llu faults\n", guest, host,
           guest / host, c.instructions / 1e6, (unsigned long long)c.faultCount);
    printf("pc %08X lr %08X sp %08X exception %u\n", c.npc, c.r[14], c.r[13], c.ipsr);
    printf("display: %llu bytes written, %llu swaps, %llu command words\n",
           (unsigned long long)soc->display.bytesWritten, (unsigned long long)soc->display.swaps,
           (unsigned long long)soc->display.commandWords);
    if (!soc->display.commandCounts.empty())
    {
        printf("coprocessor commands (opcode:count, * without a model):");
        for (auto [op, n] : soc->display.commandCounts)
            printf(" %02X%s:%llu", op & 0xFF, op & 0x100 ? "*" : "", (unsigned long long)n);
        printf("%s\n", soc->display.coprocessorFault ? ", FAULT" : "");
    }
    if (dumpList)
    {
        printf("active display list:");
        for (uint32_t w : soc->display.activeList)
        {
            printf(" %08X", w);
            if (!w)
                break;
        }
        printf("\nbacklight %u, pclk %u\n", soc->display.mem[Ft812::kRegs + 0xD4], soc->display.mem[Ft812::kPclk]);
    }
    if (!screenshot.empty())
    {
        std::vector<uint32_t> pixels;
        auto begin = std::chrono::steady_clock::now();
        soc->display.render(pixels, scale);
        double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        bool ok = writeBmp(screenshot, pixels, Ft812::scaled(soc->display.width(), scale), Ft812::scaled(soc->display.height(), scale));
        printf("screenshot: %s, drawn in %.1f ms, unsupported display list opcodes: %llX\n",
               ok ? screenshot.c_str() : "FAILED", took, (unsigned long long)soc->display.unsupported);
    }
    printf("MIDI out (without real-time messages):%s\n", midiOut.c_str());
    printf("MIDI clock ticks out: %d on the jack, %d over USB\n", clocks, usbClocks);
    printf("USB: %s%s\n", soc->usbConfigured() ? "configured" : "not configured",
           soc->usbHasMidi() ? ", MIDI interface present" : "");
    printf("USB MIDI out (without real-time messages):%s\n", usbMidiOut.c_str());
    printf("pad lights:");
    for (int i = 0; i < kPadCount; i++)
        if (int v = soc->leds.brightness(i + 4 * (i / 12)))
            printf(" %d:%d", i, v);
    printf("\n");
    if (!wavPath.empty())
        writeWav(wavPath, samples16);
    printf("codec: DAC %04X, headphones %04X, analog control %04X, routing %04X, ADC %04X, microphone %04X\n",
           soc->codec.regs[0x10 >> 1], soc->codec.regs[0x22 >> 1], soc->codec.regs[0x24 >> 1],
           soc->codec.regs[0x0A >> 1], soc->codec.regs[0x20 >> 1], soc->codec.regs[0x2A >> 1]);
    for (const Soc::Flashed& f : soc->flashed)
        printf("bootloader flashed /Firmware/%s\n", f.name.c_str());
    if (!soc->bootloaderMessage.empty())
        printf("bootloader: %s\n", soc->bootloaderMessage.c_str());
    printf("audio: %llu frames, card: %llu blocks read, %llu written\n", (unsigned long long)soc->audioFrames,
           (unsigned long long)soc->card.blocksRead, (unsigned long long)soc->card.blocksWritten);

    std::vector<std::pair<uint64_t, uint32_t>> hot;
    for (auto& [pc, n] : samples)
        hot.push_back({ n, pc });
    std::sort(hot.rbegin(), hot.rend());
    printf("hot spots (16-byte blocks):");
    for (size_t i = 0; i < hot.size() && i < 8; i++)
        printf(" %08X:%llu", hot[i].second, (unsigned long long)hot[i].first);
    printf("\nregisters without a model:\n%s", soc->unknownReport().c_str());
    return c.faultCount ? 3 : 0;
}
