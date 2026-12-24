// Test run of a firmware before it is written to a real Tracker; see firmware_probe.h.
#include "firmware_probe.h"
#include "soc.h"

#include <memory>

ProbeResult probeFirmware(const std::string& hexText, uint32_t ms)
{
    constexpr uint64_t kCyclesPerMs = 180000;
    ProbeResult r;
    auto soc = std::make_unique<Soc>();
    std::string error;
    if (!soc->loadFirmwareText(hexText, "firmware", error))
    {
        r.problem = "the emulator cannot load it: " + error;
        return r;
    }
    r.loaded = true;
    soc->reset();
    soc->setUsbCable(true); // a firmware without a screen of its own shows life over USB
    enum { kWatch, kPressed, kDone } power = kWatch;
    while (soc->cpu.cycles < ms * kCyclesPerMs)
    {
        soc->run(kCyclesPerMs);
        if (soc->cpu.stopRequested && !soc->resetRequested && !soc->bootloaderRequested)
        {
            r.lockup = true;
            break;
        }
        // A Tracker that was switched off waits for its power button.
        if (power == kWatch && soc->cpu.cycles >= 1000 * kCyclesPerMs)
        {
            power = !soc->audioFrames && !soc->display.bytesWritten ? kPressed : kDone;
            if (power == kPressed)
                soc->setPin(2, 3, false);
        }
        else if (power == kPressed && soc->cpu.cycles >= 1200 * kCyclesPerMs)
        {
            power = kDone;
            soc->setPin(2, 3, true);
        }
    }
    r.faults = soc->cpu.faultCount;
    r.displayBytes = soc->display.bytesWritten;
    r.usb = soc->usbConfigured();
    if (r.lockup)
        r.problem = "it locked up in the emulator (a fault inside the fault handler)";
    else if (r.faults)
        r.problem = "it crashed " + std::to_string(r.faults) + " time(s) in the emulator in the first seconds";
    else if (!r.displayBytes && !r.usb)
        r.problem = "it switched neither the display nor USB on in the emulator";
    return r;
}
