// The firmware folder: every kind of firmware gets a folder of its own
// (firmware\OpenTracker, firmware\Polyend Tracker CE, ...) with its .ptf files
// and its own eeprom.bin, because each firmware keeps its settings differently.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

struct FirmwareInfo
{
    std::string family;  // "OpenTracker", "Polyend Tracker CE", ...
    std::string version; // "2.2.8", or empty when it is not known
};

struct LibraryEntry
{
    std::filesystem::path file;
    FirmwareInfo info;
    std::string label; // for menus
};

// Tells the kind and version from the contents and the file name.
FirmwareInfo identifyFirmware(const std::filesystem::path& file);

// All .ptf and .hex files in the folders below the library, sorted by family and version.
std::vector<LibraryEntry> listLibrary(const std::filesystem::path& library);

// Returns the file to start: the file itself when it is in the library already,
// otherwise a copy in the folder of its family. The original path is noted, so
// that refresh() can fetch a newer build of it later.
std::filesystem::path importFirmware(const std::filesystem::path& library, const std::filesystem::path& source,
                                     std::string& error);

// Keeps an image that the bootloader flashed from the card (HEX text) in the
// folder of its family, so that it is still "in the flash" after a restart.
std::filesystem::path storeFirmwareImage(const std::filesystem::path& library, const std::string& fileName,
                                         const std::string& hexText, std::string& error);

// The original of a firmware in the library when it has changed since it was
// copied (a newer build); empty otherwise.
std::filesystem::path newerBuild(const std::filesystem::path& library, const std::filesystem::path& file);
// Copies the original again if it has changed since. True when it did.
bool refreshFirmware(const std::filesystem::path& library, const std::filesystem::path& file);

// eeprom.bin next to a firmware in the library; empty for a file outside of it.
std::filesystem::path eepromFor(const std::filesystem::path& library, const std::filesystem::path& file);

// "OpenTracker 2.2.8"
std::string firmwareLabel(const std::filesystem::path& file);
