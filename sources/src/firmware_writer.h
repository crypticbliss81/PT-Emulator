// Puts a firmware onto the SD card of a real Original Tracker, the safe way:
// only as a file in /Firmware. The Tracker's own bootloader chip flashes it
// later (Config > Firmware > Firmware update, or the recessed button), so
// nothing here ever touches the flash of the device.
//
// The card is reached either through the USB Storage mode of the Community
// Edition (Config > USB > Storage; the drive answers "Polyend Tracker SD") or
// through a card reader.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

// ---- the image (no Windows calls; tested in tests/writer_test.cpp)

struct ImageCheck
{
    bool ok = false;
    std::string problem; // why it must not be written
    size_t bytes = 0;    // data bytes in the flash
    uint32_t stack = 0, reset = 0;
    uint8_t flashSecurity = 0xFF; // FSEC at 0x40C
};

// Reads the whole Intel HEX text: every record and checksum, only addresses in
// the 1 MB flash of the MK66, a vector table that can start, and a flash
// configuration that leaves the chip unsecured (a secured MK66 can no longer
// be read or programmed normally).
ImageCheck checkFirmwareImage(const std::string& hexText);

// A file name that the Tracker lists and its bootloader can take:
// "PolyendTrac..." with 15 to 31 characters, ending in ".ptf".
std::string suggestFirmwareName(const std::string& fileName);

// ---- the card

// Update files in <root>/Firmware that the Tracker would list.
std::vector<std::string> listUpdateFiles(const std::filesystem::path& root);

// True when <root>/Firmware/<name> holds exactly these bytes.
bool sameFileOnCard(const std::filesystem::path& root, const std::string& name, const std::string& data);

// Writes <root>/Firmware/<name> under a temporary name that the Tracker does
// not list, flushes it, reads it back from the medium and compares, and only
// then gives it its name. On any error the old state of the card stays.
bool writeFirmwareFile(const std::filesystem::path& root, const std::string& name, const std::string& data,
                       std::string& error);

// ---- Windows drives

struct TrackerDrive
{
    wchar_t letter = 0;
    std::string label, vendor, product;
    bool tracker = false;    // a Tracker in USB Storage mode
    bool trackerCard = false; // a removable drive with the folders of a Tracker card
    unsigned long long freeBytes = 0;
    std::filesystem::path root() const { return std::wstring{ letter, L':', L'\\' }; }
    std::string describe() const; // "E: Polyend Tracker SD (TRACKER)"
};

// Trackers and Tracker cards; never fixed disks that are not a Tracker.
std::vector<TrackerDrive> findTrackerDrives();

// Flushes, locks and dismounts the volume, then removes the device like
// "Safely remove hardware" (a Tracker) or only ejects the medium (a card reader).
bool ejectDrive(const TrackerDrive& drive, std::string& error);
