#include "sdcard.h"

#include <algorithm>
#include <cstring>

namespace
{
constexpr uint32_t kRca = 0x1234;
enum State
{
    kIdle = 0,
    kReady = 1,
    kIdent = 2,
    kStandby = 3,
    kTransfer = 4,
    kSending = 5,
    kReceiving = 6
};

// Registers are written down MSB first, CMDRSP holds bits 127..8.
void longResponse(SdCard::Reply& r, const uint8_t (&reg)[16])
{
    r.isLong = true;
    uint32_t w[4];
    for (int i = 0; i < 4; i++)
        w[3 - i] = (uint32_t)reg[i * 4] << 24 | reg[i * 4 + 1] << 16 | reg[i * 4 + 2] << 8 | reg[i * 4 + 3];
    for (int i = 0; i < 4; i++)
        r.response[i] = w[i] >> 8 | (i < 3 ? w[i + 1] << 24 : 0);
}
} // namespace

bool SdCard::open(const std::string& path, std::string& error)
{
    close();
    file = fopen(path.c_str(), "r+b");
    if (!file)
    {
        error = "cannot open the card image " + path + " for reading and writing";
        return false;
    }
    fseeko64(file, 0, SEEK_END);
    int64_t size = ftello64(file);
    char cookie[8] = {};
    if (size >= 512)
    {
        fseeko64(file, size - 512, SEEK_SET);
        if (fread(cookie, 1, 8, file) == 8 && !memcmp(cookie, "conectix", 8))
            size -= 512;
    }
    // The capacity field of the card counts in units of 512 KB.
    blocks = (uint32_t)std::min<int64_t>(size / 512, 0xFFFFFC00) & ~1023u;
    if (!blocks)
    {
        close();
        error = "the card image " + path + " is too small";
        return false;
    }
    powerUp();
    return true;
}

void SdCard::close()
{
    if (file)
        fclose(file);
    file = nullptr;
    blocks = 0;
}

void SdCard::powerUp()
{
    state = kIdle;
    application = false;
    highSpeed = 0;
    fixed.clear();
    fixedPos = 0;
    expected = ~0u;
}

bool SdCard::seek(uint32_t block)
{
    sequential = block == expected;
    position = block;
    return fseeko64(file, (int64_t)block * 512, SEEK_SET) == 0;
}

SdCard::Reply SdCard::command(uint32_t index, uint32_t arg)
{
    Reply r;
    if (!file)
        return r;
    bool app = application;
    application = false;
    fixed.clear();
    fixedPos = 0;
    r.valid = true;
    r.response[0] = status();

    auto sendFixed = [&](size_t bytes) {
        fixed.assign(bytes, 0);
        r.data = Data::kRead;
    };

    if (app)
    {
        switch (index)
        {
            case 6: return r; // bus width
            case 13: // SD status
                sendFixed(64);
                fixed[0] = 0x80; // four data lines
                fixed[8] = 4;    // speed class 10
                fixed[10] = 0x90; // allocation unit 4 MB
                return r;
            case 22:
                sendFixed(4);
                for (int i = 0; i < 4; i++)
                    fixed[i] = written >> (24 - i * 8);
                return r;
            case 23:
            case 42: return r;
            case 41:
                r.response[0] = 0x80FF8000 | (arg & 0x40000000); // powered up, high capacity
                if (state == kIdle)
                    state = kReady;
                return r;
            case 51:
            {
                sendFixed(8);
                const uint8_t scr[8] = { 0x02, 0x35, 0x80, 0x00 }; // version 3.0, 1 and 4 data lines
                std::copy(scr, scr + 8, fixed.begin());
                return r;
            }
            default: break; // the rest are normal commands
        }
    }

    switch (index)
    {
        case 0: powerUp(); return r;
        case 2:
        {
            static const uint8_t cid[16] = { 0x7F, 'P', 'T', 'E', 'M', 'U', 'S', 'D', 0x10, 0, 0, 0, 1, 0x01, 0xAC, 1 };
            longResponse(r, cid);
            state = kIdent;
            return r;
        }
        case 3:
            state = kStandby;
            r.response[0] = kRca << 16 | (status() & 0x1FFF);
            return r;
        case 6:
        {
            uint32_t wanted = arg & 15;
            uint32_t result = wanted == 15 ? highSpeed : wanted <= 1 ? wanted : 15;
            if ((arg >> 31) && result <= 1)
                highSpeed = result;
            sendFixed(64);
            fixed[1] = 100; // maximum current in mA
            for (int i = 2; i < 12; i += 2)
                fixed[i] = 0x80, fixed[i + 1] = 0x01;
            fixed[12] = 0x80;
            fixed[13] = 0x03; // default and high speed
            fixed[16] = (uint8_t)result;
            return r;
        }
        case 7:
            state = (arg >> 16) == kRca ? kTransfer : kStandby;
            return r;
        case 8: r.response[0] = arg & 0xFFF; return r;
        case 9:
        {
            uint32_t size = blocks / 1024 - 1;
            const uint8_t csd[16] = { 0x40, 0x0E, 0x00, 0x5A, 0x5B, 0x59, 0x00, (uint8_t)(size >> 16 & 63),
                                      (uint8_t)(size >> 8), (uint8_t)size, 0x7F, 0x80, 0x0A, 0x40, 0x00, 0x01 };
            longResponse(r, csd);
            return r;
        }
        case 10:
        case 13:
        case 16:
        case 23: return r;
        case 12: finishTransfer(); return r;
        case 17:
        case 18:
        case 24:
        case 25:
            if (arg >= blocks || !seek(arg))
            {
                r.response[0] |= 0x80000000; // OUT_OF_RANGE
                return r;
            }
            r.data = index < 20 ? Data::kRead : Data::kWrite;
            state = index < 20 ? kSending : kReceiving;
            written = 0;
            return r;
        case 55:
            application = true;
            r.response[0] = status();
            return r;
        default:
            r = Reply{}; // illegal commands are not answered
            return r;
    }
}

bool SdCard::readData(uint8_t* out, uint32_t bytes)
{
    if (!fixed.empty())
    {
        uint32_t n = (uint32_t)std::min<size_t>(bytes, fixed.size() - fixedPos);
        memcpy(out, &fixed[0] + fixedPos, n);
        memset(out + n, 0, bytes - n);
        fixedPos += n;
        return n == bytes;
    }
    uint32_t count = bytes / 512;
    if (!file || bytes % 512 || count > blocks - position)
        return false;
    size_t got = fread(out, 1, bytes, file);
    if (got != bytes)
        return false;
    position += count;
    blocksRead += count;
    return true;
}

bool SdCard::writeData(const uint8_t* in, uint32_t bytes)
{
    uint32_t count = bytes / 512;
    if (!file || bytes % 512 || count > blocks - position)
        return false;
    if (fwrite(in, 1, bytes, file) != bytes || fflush(file) != 0)
        return false;
    position += count;
    written += count;
    blocksWritten += count;
    return true;
}

bool SdCard::peek(uint32_t block, uint8_t* out)
{
    if (!file || block >= blocks)
        return false;
    int64_t at = ftello64(file);
    bool ok = fseeko64(file, (int64_t)block * 512, SEEK_SET) == 0 && fread(out, 1, 512, file) == 512;
    fseeko64(file, at, SEEK_SET);
    return ok;
}

bool SdCard::poke(uint32_t block, const uint8_t* in)
{
    if (!file || block >= blocks)
        return false;
    int64_t at = ftello64(file);
    bool ok = fseeko64(file, (int64_t)block * 512, SEEK_SET) == 0 && fwrite(in, 1, 512, file) == 512;
    fflush(file);
    fseeko64(file, at, SEEK_SET);
    return ok;
}

void SdCard::finishTransfer()
{
    if (state == kSending || state == kReceiving)
    {
        state = kTransfer;
        expected = position;
    }
}
