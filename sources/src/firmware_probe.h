// A short test run of a firmware in an emulated Tracker of its own, before the
// firmware writer puts it onto a real device.
#pragma once
#include <cstdint>
#include <string>

struct ProbeResult
{
    bool loaded = false, lockup = false, usb = false; // usb: a PC could talk to it
    uint64_t faults = 0, displayBytes = 0;
    std::string problem; // empty when the firmware started fine
};

// Runs the image without a card and with a USB cable to a PC for the given
// emulated time (and presses the power button once if it waits for it, like
// the window does). It passes when it neither crashes nor locks up and either
// draws on the display or is set up by the PC over USB.
ProbeResult probeFirmware(const std::string& hexText, uint32_t ms = 4000);
