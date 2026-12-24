// SD card (SDHC type, 512-byte blocks) backed by an image file.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct SdCard
{
    enum class Data
    {
        kNone,
        kRead,   // the card sends bytes from `fixed` or from the image
        kWrite   // the card receives blocks for the image
    };
    struct Reply
    {
        bool valid = false;        // false: the card did not answer
        bool isLong = false;       // 136-bit response
        uint32_t response[4] = {}; // laid out like the CMDRSP registers
        Data data = Data::kNone;
    };

    SdCard() = default;
    SdCard(const SdCard&) = delete;
    SdCard& operator=(const SdCard&) = delete;
    ~SdCard() { close(); }

    // Accepts raw images and fixed-size VHD files.
    bool open(const std::string& path, std::string& error);
    void close();
    bool inserted() const { return file != nullptr; }
    uint32_t blockCount() const { return blocks; }

    void powerUp(); // back to the idle state
    Reply command(uint32_t index, uint32_t argument);
    bool readData(uint8_t* out, uint32_t bytes);
    bool writeData(const uint8_t* in, uint32_t bytes);
    void finishTransfer();
    // Reads a block for someone other than the host controller (the bootloader
    // chip), without disturbing a transfer in progress.
    bool peek(uint32_t block, uint8_t* out);
    // Writes a block in the same way (a file put onto the card by the emulator,
    // see cardfs.h); only while the firmware leaves the card alone.
    bool poke(uint32_t block, const uint8_t* in);
    // True when the last data command continued where the one before ended.
    bool wasSequential() const { return sequential; }

    uint64_t blocksRead = 0, blocksWritten = 0;

  private:
    FILE* file = nullptr;
    uint32_t blocks = 0;
    uint32_t state = 0; // CURRENT_STATE field of the card status
    bool application = false, sequential = false;
    uint32_t position = 0, expected = ~0u, written = 0;
    uint32_t highSpeed = 0;
    std::vector<uint8_t> fixed; // answer of commands that send a register
    size_t fixedPos = 0;
    uint32_t status() const { return state << 9 | 1u << 8 | (application ? 1u << 5 : 0); }
    bool seek(uint32_t block);
};

// Creates a FAT32 card image (as a fixed VHD, which Windows can mount) and
// copies the content of a folder onto it.
bool createCardImage(const std::string& folder, const std::string& image, uint32_t megabytes,
                     std::string& error);
