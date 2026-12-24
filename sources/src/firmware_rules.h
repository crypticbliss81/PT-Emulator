// Rules of the Original Tracker for update files, shared by the emulated
// bootloader chip and the firmware writer for the real device.
#pragma once

#include <string>

// The bootloader reads /Firmware/_fwinfo into char[32]: 31 characters and the end mark.
constexpr size_t kMaxFirmwareName = 31;

// The firmware lists a file in Config > Firmware > Firmware update only if it
// ends with ".ptf", is at least 15 characters long and starts with "PolyendTrac",
// all case-sensitive (enListFileFilter_firmware in platforms/mk66/3rdparty/SD/SD.cpp).
inline bool isUpdateFileName(const std::string& name)
{
    return name.size() >= 15 && name.starts_with("PolyendTrac") && name.ends_with(".ptf");
}

// Also short enough for the bootloader.
inline bool isWritableFirmwareName(const std::string& name)
{
    return isUpdateFileName(name) && name.size() <= kMaxFirmwareName;
}
