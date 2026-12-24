// Reads files from the FAT32 file system on the emulated SD card, for the
// parts of the board that read the card on their own (the bootloader chip), and
// puts files onto it (samples dropped onto the window).
#pragma once
#include "sdcard.h"

#include <string>
#include <vector>

struct CardEntry
{
    std::string name; // long name if there is one
    bool folder = false;
    uint32_t size = 0, cluster = 0;
};

// Lists a folder such as "/Firmware". Names are compared without case.
bool listCardFolder(SdCard& card, const std::string& path, std::vector<CardEntry>& entries, std::string& error);
bool readCardFile(SdCard& card, const std::string& path, std::vector<uint8_t>& data, std::string& error);

// Puts a file into a folder such as "/Samples/Dropped", making the folders that
// are missing. The name has to be plain ASCII without / \ : * ? " < > |. When
// a file of that name is there already, the same content is used as it is,
// and other content gets a new name ("kick 2.wav"); `path` tells which.
// Only while the firmware leaves the card alone: it caches what it read.
bool writeCardFile(SdCard& card, const std::string& folder, const std::string& name,
                   const std::vector<uint8_t>& data, std::string& path, std::string& error);
