// USB0 of the MK66 in device mode, and a virtual PC on the other end of the
// cable. The host enumerates the Tracker like Windows does, polls its IN
// endpoints every frame and moves USB-MIDI event packets to and from MIDI
// bytes. Transactions are complete packets; bit timing and errors are not modelled.
#include "soc.h"

#include <algorithm>
#include <cstdio>

namespace
{
constexpr int kIrqUsb = 53;
constexpr uint32_t kBase = 0x40072000;
constexpr uint32_t kIstat = 0x80, kInten = 0x84, kErrstat = 0x88, kStat = 0x90, kCtl = 0x94, kAddr = 0x98,
                   kBdtPage1 = 0x9C, kFrameLow = 0xA0, kFrameHigh = 0xA4, kBdtPage2 = 0xB0, kBdtPage3 = 0xB4,
                   kEndpoint0 = 0xC0, kControl = 0x108, kTransceiver = 0x10C;
constexpr uint8_t kIstatReset = 0x01, kIstatSof = 0x04, kIstatTokenDone = 0x08, kIstatStall = 0x80;
constexpr uint8_t kCtlOddReset = 0x02, kCtlTokenBusy = 0x20;
constexpr uint64_t kTokenTime = 3600;   // 20 us between the host's packets
constexpr uint64_t kFrameTime = 180000; // 1 ms
constexpr int kPidOut = 0x1, kPidIn = 0x9, kPidSetup = 0xD;

// Bytes of a USB-MIDI event packet that carry MIDI, by code index number
int midiLength(int cin)
{
    static const int kLength[16] = { 0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1 };
    return kLength[cin & 15];
}
} // namespace

uint8_t Soc::usbReg(uint32_t off) const { return (uint8_t)raw(kBase + off, 1); }
void Soc::setUsbReg(uint32_t off, uint8_t v) { setRaw(kBase + off, v, 1); }

void Soc::usbUpdateIrq() { cpu.setIrqLevel(kIrqUsb, (usbReg(kIstat) & usbReg(kInten)) != 0); }

void Soc::usbRaise(uint8_t bits)
{
    setUsbReg(kIstat, usbReg(kIstat) | bits);
    usbUpdateIrq();
}

uint32_t Soc::usbRead(uint32_t off)
{
    switch (off)
    {
        case 0x00: return 0x04; // PERID
        case 0x04: return 0xFB; // IDCOMP
        case 0x08: return 0x33; // REV
        case kTransceiver: return usbReg(off) & 0x7F; // the module reset finishes at once
        default: return usbReg(off);
    }
}

void Soc::usbWrite(uint32_t off, uint8_t v)
{
    switch (off)
    {
        case kIstat:
        case kErrstat:
            setUsbReg(off, usbReg(off) & ~v); // cleared by writing 1
            usbUpdateIrq();
            if (off == kIstat && (v & kIstatTokenDone))
                usbKick();
            return;
        case kInten:
            setUsbReg(off, v);
            usbUpdateIrq();
            return;
        case kCtl:
            if (v & kCtlOddReset)
                memset(usb.odd, 0, sizeof(usb.odd));
            setUsbReg(off, v & ~kCtlOddReset);
            if (!(v & kCtlTokenBusy))
                usbKick();
            return;
        case kControl:
            setUsbReg(off, v);
            usbCheckAttach();
            return;
        case kTransceiver:
            if (v & 0x80) // module reset
            {
                for (uint32_t r : { kIstat, kInten, kErrstat, kStat, kCtl, kAddr, kControl })
                    setUsbReg(r, 0);
                for (int i = 0; i < 16; i++)
                    setUsbReg(kEndpoint0 + i * 4, 0);
                memset(usb.odd, 0, sizeof(usb.odd));
                usbUpdateIrq();
                usbCheckAttach();
            }
            setUsbReg(off, v & 0x7F);
            return;
        default: setUsbReg(off, v); return;
    }
}

// The PC sees the device while its D+ pull-up is on.
void Soc::usbCheckAttach()
{
    bool visible = usbCable && (usbReg(kControl) & 0x10);
    if (visible == (usb.phase != UsbPhase::kDetached))
        return;
    usb.controls.clear();
    usb.polls.clear();
    usb.configured = false;
    usb.address = 0;
    cancel(kEvUsbFrame);
    if (visible)
    {
        usb.phase = UsbPhase::kDebounce;
        schedule(kEvUsb, 100 * kFrameTime); // the host waits for the connection to settle
    }
    else
    {
        usb.phase = UsbPhase::kDetached;
        cancel(kEvUsb);
    }
}

void Soc::setUsbCable(bool plugged)
{
    usbCable = plugged;
    usbCheckAttach();
}

void Soc::usbKick()
{
    if (usb.phase == UsbPhase::kRunning && eventTime[kEvUsb] == Cpu::kNever)
        schedule(kEvUsb, kTokenTime);
}

// One packet between host and device. Returns the bytes moved, or kNak / kStall.
int Soc::usbTransaction(int ep, int pid, uint8_t* data, int length)
{
    if ((usbReg(kAddr) & 0x7F) != usb.address)
        return kUsbNak; // nobody answers; the host would time out and retry
    bool tx = pid == kPidIn; // the device transmits
    uint8_t control = usbReg(kEndpoint0 + ep * 4);
    if (!(control & (tx ? 0x04 : 0x08)))
        return kUsbNak;
    if (control & 0x02)
    {
        usbRaise(kIstatStall);
        return kUsbStall;
    }
    uint32_t table = (usbReg(kBdtPage1) & 0xFE) << 8 | usbReg(kBdtPage2) << 16 | (uint32_t)usbReg(kBdtPage3) << 24;
    int odd = usb.odd[ep][tx];
    uint32_t entry = table + (uint32_t)(ep * 4 + tx * 2 + odd) * 8;
    Cpu::DmaScope scope(cpu);
    uint32_t desc = cpu.read<uint32_t>(entry), buffer = cpu.read<uint32_t>(entry + 4);
    if (!(desc & 0x80))
        return kUsbNak;
    if (desc & 0x04)
    {
        usbRaise(kIstatStall);
        return kUsbStall;
    }
    int room = (int)(desc >> 16 & 0x3FF), moved;
    if (tx)
    {
        moved = std::min(room, 64);
        for (int i = 0; i < moved; i++)
            data[i] = cpu.read<uint8_t>(buffer + i);
    }
    else
    {
        moved = std::min(room, length);
        for (int i = 0; i < moved; i++)
            cpu.write<uint8_t>(buffer + i, data[i]);
    }
    cpu.write<uint32_t>(entry, (uint32_t)moved << 16 | (desc & 0x40) | pid << 2);
    usb.odd[ep][tx] = !odd;
    // Full speed, 12 Mbit/s: the data, and about 110 bits for token, frame,
    // handshake and the pauses between them. Unanswered polls are not counted.
    uint64_t bits = 110 + (uint64_t)moved * 8;
    countActivity(kIcUsb, bits, bits * 15);
    usbBytes[tx] += moved;
    setUsbReg(kStat, (uint8_t)(ep << 4 | tx << 3 | odd << 2));
    if (pid == kPidSetup)
        setUsbReg(kCtl, usbReg(kCtl) | kCtlTokenBusy);
    usbRaise(kIstatTokenDone);
    return moved;
}

void Soc::usbControl(uint8_t requestType, uint8_t request, uint16_t value, uint16_t index, uint16_t length,
                     std::function<void(bool, const std::vector<uint8_t>&)> done)
{
    UsbControlTransfer t;
    uint8_t setup[8] = { requestType, request, (uint8_t)value, (uint8_t)(value >> 8),
                         (uint8_t)index, (uint8_t)(index >> 8), (uint8_t)length, (uint8_t)(length >> 8) };
    memcpy(t.setup, setup, 8);
    t.done = std::move(done);
    usb.controls.push_back(std::move(t));
}

void Soc::usbEnumerate()
{
    usbControl(0x80, 6, 0x0100, 0, 64, [this](bool ok, const std::vector<uint8_t>& d) {
        if (!ok || d.size() < 18)
            return usbFail("the device descriptor");
        usb.vendor = (uint16_t)(d[8] | d[9] << 8);
        usb.product = (uint16_t)(d[10] | d[11] << 8);
        usbControl(0x00, 5, 1, 0, 0, [this](bool ok, const std::vector<uint8_t>&) {
            if (!ok)
                return usbFail("SET_ADDRESS");
            usb.address = 1;
            usb.wait = 2 * kFrameTime; // recovery time after SET_ADDRESS
            usbControl(0x80, 6, 0x0200, 0, 9, [this](bool ok, const std::vector<uint8_t>& d) {
                if (!ok || d.size() < 9)
                    return usbFail("the configuration descriptor");
                usbControl(0x80, 6, 0x0200, 0, (uint16_t)(d[2] | d[3] << 8),
                           [this](bool ok, const std::vector<uint8_t>& d) {
                               if (!ok)
                                   return usbFail("the configuration descriptor");
                               usbReadConfiguration(d);
                               usbControl(0x00, 9, d[5], 0, 0, [this](bool ok, const std::vector<uint8_t>&) {
                                   if (!ok)
                                       return usbFail("SET_CONFIGURATION");
                                   usb.configured = true;
                                   fprintf(stderr, "[usb] configured %04X:%04X, MIDI %s\n", usb.vendor, usb.product,
                                           usb.midiIn ? "present" : "absent");
                               });
                           });
            });
        });
    });
}

void Soc::usbFail(const char* what)
{
    fprintf(stderr, "[usb] the host could not read %s\n", what);
    usb.controls.clear();
}

// Finds the endpoints that a PC would poll: MIDI, serial data and HID.
void Soc::usbReadConfiguration(const std::vector<uint8_t>& d)
{
    usb.polls.clear();
    usb.midiIn = usb.midiOut = usb.serialIn = 0;
    int cls = 0, sub = 0;
    for (size_t i = 0; i + 2 <= d.size() && d[i] >= 2; i += d[i])
    {
        if (d[i + 1] == 4 && i + 7 <= d.size()) // interface
        {
            cls = d[i + 5];
            sub = d[i + 6];
        }
        else if (d[i + 1] == 5 && i + 7 <= d.size()) // endpoint
        {
            uint8_t address = d[i + 2], type = d[i + 3] & 3;
            if (type == 1)
                continue; // isochronous audio is not carried
            bool in = address & 0x80;
            int ep = address & 15;
            if (cls == 1 && sub == 3)
                (in ? usb.midiIn : usb.midiOut) = ep;
            else if (cls == 0x0A && in)
                usb.serialIn = ep;
            if (in)
                usb.polls.push_back(ep);
        }
    }
}

void Soc::usbHostStep()
{
    switch (usb.phase)
    {
        case UsbPhase::kDetached: return;
        case UsbPhase::kDebounce:
            usb.phase = UsbPhase::kResetting;
            usb.address = 0;
            memset(usb.odd, 0, sizeof(usb.odd));
            usbRaise(kIstatReset);
            schedule(kEvUsb, 10 * kFrameTime);
            return;
        case UsbPhase::kResetting:
            usb.phase = UsbPhase::kRunning;
            usb.frame = 0;
            schedule(kEvUsbFrame, kFrameTime);
            usbEnumerate();
            schedule(kEvUsb, 10 * kFrameTime);
            return;
        case UsbPhase::kRunning: break;
    }
    if (usb.wait)
    {
        schedule(kEvUsb, std::exchange(usb.wait, 0));
        return;
    }
    // The device has not taken the last packet off its hands yet.
    if ((usbReg(kIstat) & kIstatTokenDone) || (usbReg(kCtl) & kCtlTokenBusy))
    {
        schedule(kEvUsb, kTokenTime);
        return;
    }
    if (!usb.controls.empty())
    {
        usbControlStep();
        if (!usb.controls.empty() || usb.wait)
            schedule(kEvUsb, kTokenTime);
        return;
    }
    if (!usb.configured)
        return;
    // Once per frame: every IN endpoint, then the MIDI that waits for the device
    while (usb.pollIndex < usb.polls.size())
    {
        int ep = usb.polls[usb.pollIndex];
        uint8_t data[64];
        int n = usbTransaction(ep, kPidIn, data, 0);
        if (n < 0 || n < 64 || ++usb.pollRepeat >= 8)
        {
            usb.pollIndex++;
            usb.pollRepeat = 0;
        }
        if (n < 0)
            continue; // NAK costs no time here
        usbReceived(ep, data, n);
        schedule(kEvUsb, kTokenTime);
        return;
    }
    if (usb.midiOut && !usb.midiToDevice.empty())
    {
        uint8_t data[64];
        int n = 0;
        for (size_t i = 0; i < usb.midiToDevice.size() && n < 64; i++, n += 4)
            memcpy(data + n, &usb.midiToDevice[i], 4);
        if (usbTransaction(usb.midiOut, kPidOut, data, n) >= 0)
        {
            usb.midiToDevice.erase(usb.midiToDevice.begin(), usb.midiToDevice.begin() + n / 4);
            if (!usb.midiToDevice.empty())
                schedule(kEvUsb, kTokenTime);
        }
    }
}

void Soc::usbControlStep()
{
    UsbControlTransfer& t = usb.controls.front();
    uint16_t length = (uint16_t)(t.setup[6] | t.setup[7] << 8);
    bool dataIn = (t.setup[0] & 0x80) && length;
    int n;
    uint8_t data[64];
    switch (t.stage)
    {
        case 0: n = usbTransaction(0, kPidSetup, t.setup, 8); break;
        case 1: n = usbTransaction(0, kPidIn, data, 0); break;
        default: n = dataIn ? usbTransaction(0, kPidOut, data, 0) : usbTransaction(0, kPidIn, data, 0); break;
    }
    if (n == kUsbNak)
    {
        if (++t.naks > 250000) // 5 s, as USB allows for a request
            n = kUsbStall;
        else
            return;
    }
    t.naks = 0;
    if (n == kUsbStall)
    {
        auto done = std::move(t.done);
        std::vector<uint8_t> none;
        usb.controls.pop_front();
        done(false, none);
        return;
    }
    if (t.stage == 0)
    {
        t.stage = dataIn ? 1 : 2;
        return;
    }
    if (t.stage == 1)
    {
        t.data.insert(t.data.end(), data, data + n);
        if (n == 64 && t.data.size() < length)
            return;
        t.data.resize(std::min<size_t>(t.data.size(), length));
        t.stage = 2;
        return;
    }
    auto done = std::move(t.done);
    std::vector<uint8_t> result = std::move(t.data);
    usb.controls.pop_front();
    done(true, result);
}

void Soc::usbReceived(int ep, const uint8_t* data, int n)
{
    if (ep == usb.midiIn)
    {
        for (int i = 0; i + 4 <= n; i += 4)
            for (int k = 0; k < midiLength(data[i]); k++)
                if (usbMidiSink)
                    usbMidiSink(data[i + 1 + k]);
    }
    else if (ep == usb.serialIn && n > 0)
    {
        for (int i = 0; i < n; i++)
        {
            if (data[i] == '\n' || usb.serialLine.size() > 300)
            {
                fprintf(stderr, "[usb serial] %s\n", usb.serialLine.c_str());
                usb.serialLine.clear();
            }
            else if (data[i] != '\r')
                usb.serialLine += (char)data[i];
        }
        fflush(stderr);
    }
}

void Soc::usbFrame()
{
    if (usb.phase != UsbPhase::kRunning)
        return;
    schedule(kEvUsbFrame, kFrameTime);
    usb.frame = (usb.frame + 1) & 0x7FF;
    setUsbReg(kFrameLow, (uint8_t)usb.frame);
    setUsbReg(kFrameHigh, (uint8_t)(usb.frame >> 8));
    usbRaise(kIstatSof);
    usb.pollIndex = 0;
    usb.pollRepeat = 0;
    usbKick();
}

// Whole MIDI messages from the PC, as USB-MIDI event packets for cable 0
void Soc::usbMidiInput(const uint8_t* bytes, size_t count)
{
    if (!usb.configured || !usb.midiOut || !count)
        return;
    uint8_t status = bytes[0];
    if (status == 0xF0) // a whole system exclusive message: 3 bytes a packet, the last one says how many
    {
        if (count < 2 || bytes[count - 1] != 0xF7 || usb.midiToDevice.size() + count / 3 + 1 > 1024)
            return;
        for (size_t i = 0; i < count; i += 3)
        {
            size_t n = std::min<size_t>(3, count - i);
            uint8_t cin = i + 3 < count ? 4 : (uint8_t)(4 + n); // 4 goes on, 5/6/7 end with 1/2/3 bytes
            uint8_t packet[4] = { cin, bytes[i], n > 1 ? bytes[i + 1] : (uint8_t)0, n > 2 ? bytes[i + 2] : (uint8_t)0 };
            uint32_t word;
            memcpy(&word, packet, 4);
            usb.midiToDevice.push_back(word);
        }
        usbKick();
        return;
    }
    if (status < 0x80 || status == 0xF7)
        return;
    int cin = status < 0xF0 ? status >> 4 : status >= 0xF8 ? 0xF : status == 0xF2 ? 3 : status == 0xF6 ? 5 : 2;
    uint8_t packet[4] = { (uint8_t)cin, status, count > 1 ? bytes[1] : (uint8_t)0, count > 2 ? bytes[2] : (uint8_t)0 };
    uint32_t word;
    memcpy(&word, packet, 4);
    if (usb.midiToDevice.size() < 1024)
        usb.midiToDevice.push_back(word);
    usbKick();
}
