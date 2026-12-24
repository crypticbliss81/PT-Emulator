// SDHC host controller of the K66: command sequencing, ADMA2 and the data port.
#include "soc.h"

#include <algorithm>
#include <cstdio>

namespace
{
constexpr int kIrqSdhc = 81;
constexpr uint32_t kBase = 0x400B1000;
enum Reg : uint32_t
{
    kBlkAttr = 0x04,
    kCmdArg = 0x08,
    kXferTyp = 0x0C,
    kCmdRsp = 0x10,
    kDatPort = 0x20,
    kPrsStat = 0x24,
    kProCtl = 0x28,
    kSysCtl = 0x2C,
    kIrqStat = 0x30,
    kIrqStatEn = 0x34,
    kIrqSigEn = 0x38,
    kAc12Err = 0x3C,
    kHtCapBlt = 0x40,
    kAdsAddr = 0x58,
    kHostVer = 0xFC
};
enum Irq : uint32_t
{
    kCommandDone = 1u << 0,
    kTransferDone = 1u << 1,
    kWriteReady = 1u << 4,
    kReadReady = 1u << 5,
    kCommandTimeout = 1u << 16,
    kDataTimeout = 1u << 20,
    kDmaError = 1u << 28
};
} // namespace

void Soc::sdReset()
{
    sdStatus = 0;
    sdCommandBusy = sdDataBusy = sdPio = sdReady = false;
    sdBuffer.clear();
    sdPos = 0;
    setRaw(kBase + kProCtl, 0x20, 4);
    setRaw(kBase + kSysCtl, 0x8008, 4);
    setRaw(kBase + kIrqStatEn, 0x117F013F, 4);
    setRaw(kBase + kIrqSigEn, 0, 4);
    cancel(kEvSdCommand);
    cancel(kEvSdData);
    sdUpdateIrq();
}

void Soc::sdUpdateIrq() { cpu.setIrqLevel(kIrqSdhc, sdStatus & raw(kBase + kIrqSigEn, 4)); }

void Soc::sdRaise(uint32_t bits)
{
    sdStatus |= bits & raw(kBase + kIrqStatEn, 4);
    sdUpdateIrq();
}

// Length of one SD clock in core cycles
uint64_t Soc::sdClock() const
{
    uint32_t ctl = raw(kBase + kSysCtl, 4), prescale = ctl >> 8 & 255, divide = ctl >> 4 & 15;
    return (prescale ? prescale * 2 : 1) * (divide + 1ull);
}

uint32_t Soc::sdRead(uint32_t off)
{
    switch (off)
    {
        case kDatPort:
        {
            uint32_t v = 0;
            if (sdReady && !sdToCard && sdPos + 4 <= sdBuffer.size())
            {
                memcpy(&v, &sdBuffer[sdPos], 4);
                sdPos += 4;
                if (sdPos >= sdBuffer.size())
                    sdFinishData(true);
            }
            return v;
        }
        case kPrsStat:
        {
            uint32_t v = 0xFF800008; // clock stable, all lines high
            if (sdCommandBusy)
                v |= 1;
            if (sdDataBusy)
                v |= 2 | 4;
            if (card.inserted())
                v |= 1u << 16;
            if (sdReady)
                v |= sdToCard ? 1u << 10 : 1u << 11; // buffer ready
            return v;
        }
        case kSysCtl: return raw(kBase + off, 4) & 0x00FFFFFF; // resets and INITA finish at once
        case kIrqStat: return sdStatus;
        case kHtCapBlt: return 0x07F30000;
        case kHostVer: return 0x1201;
        case kAc12Err: return 0;
        default: return raw(kBase + off, 4);
    }
}

void Soc::sdWrite(uint32_t off, uint32_t v)
{
    switch (off)
    {
        case kDatPort:
            if (sdReady && sdToCard && sdPos + 4 <= sdBuffer.size())
            {
                memcpy(&sdBuffer[sdPos], &v, 4);
                sdPos += 4;
                if (sdPos >= sdBuffer.size())
                    sdFinishData(card.writeData(sdBuffer.data(), (uint32_t)sdBuffer.size()));
            }
            return;
        case kPrsStat:
        case kHtCapBlt:
        case kHostVer: return;
        case kIrqStat:
            sdStatus &= ~v;
            // The buffer flags come back while there is still data to move.
            if (sdReady)
                sdRaise(sdToCard ? kWriteReady : kReadReady);
            sdUpdateIrq();
            return;
        case kIrqSigEn:
        case kIrqStatEn:
            setRaw(kBase + off, v, 4);
            sdUpdateIrq();
            return;
        case kSysCtl:
            if (v & (1u << 24))
            {
                sdReset();
                setRaw(kBase + kSysCtl, v & 0x00FFFFFF, 4);
                return;
            }
            if (v & (1u << 25))
            {
                sdCommandBusy = false;
                cancel(kEvSdCommand);
            }
            if (v & (1u << 26))
            {
                sdDataBusy = sdPio = sdReady = false;
                cancel(kEvSdData);
                card.finishTransfer();
            }
            setRaw(kBase + off, v & 0x00FFFFFF, 4);
            return;
        case kXferTyp:
        {
            setRaw(kBase + off, v, 4);
            sdCommandBusy = true;
            if (v & (1u << 21))
                sdDataBusy = true;
            uint32_t answer = (v >> 16 & 3) == 0 ? 0 : (v >> 16 & 3) == 1 ? 136 : 48;
            schedule(kEvSdCommand, (48 + 8 + answer) * sdClock());
            countActivity(kIcSdCard, 48 + 8 + answer, (48 + 8 + answer) * sdClock());
            return;
        }
        default: setRaw(kBase + off, v, 4); return;
    }
}

void Soc::sdCommandDone()
{
    uint32_t type = raw(kBase + kXferTyp, 4), index = type >> 24 & 63;
    SdCard::Reply r = card.command(index, raw(kBase + kCmdArg, 4));
    if (trace)
        fprintf(stderr, "[sd] CMD%u arg %08X -> %s %08X\n", index, raw(kBase + kCmdArg, 4), r.valid ? "ok" : "none",
                r.response[0]);
    sdCommandBusy = false;
    if (!r.valid)
    {
        sdDataBusy = false;
        sdRaise(kCommandTimeout);
        return;
    }
    for (int i = 0; i < (r.isLong ? 4 : 1); i++)
        setRaw(kBase + kCmdRsp + i * 4, r.response[i], 4);

    bool wantsData = type & (1u << 21);
    uint32_t done = kCommandDone;
    if (!wantsData && (type >> 16 & 3) == 3)
        done |= kTransferDone; // end of the busy phase
    if (wantsData)
    {
        uint32_t attr = raw(kBase + kBlkAttr, 4), size = attr & 0x1FFF;
        uint32_t count = (type & (1u << 5)) && (type & 2) ? attr >> 16 : 1;
        sdToCard = !(type & (1u << 4));
        sdBuffer.assign((size_t)size * count, 0);
        sdPos = 0;
        sdPio = !(type & 1);
        if (r.data != (sdToCard ? SdCard::Data::kWrite : SdCard::Data::kRead))
        {
            sdPio = false;
            sdDataBusy = false;
            sdRaise(done | kDataTimeout);
            return;
        }
        uint32_t lines = (raw(kBase + kProCtl, 4) >> 1 & 3) == 1 ? 4 : 1;
        uint64_t time = (uint64_t)(size * 8 / lines + 20) * count * sdClock();
        // Typical access time of a card: short when reading on, longer after a jump.
        time += card.wasSequential() ? 180 * 20 : 180 * 150;
        schedule(kEvSdData, time);
        countActivity(kIcSdCard, (uint64_t)(size * 8 / lines + 20) * count, time);
    }
    sdRaise(done);
}

void Soc::sdFinishData(bool ok)
{
    card.finishTransfer();
    sdDataBusy = sdPio = sdReady = false;
    sdRaise(ok ? kTransferDone : kDataTimeout);
}

void Soc::sdDataDone()
{
    if (!sdToCard && !card.readData(sdBuffer.data(), (uint32_t)sdBuffer.size()))
    {
        sdFinishData(false);
        return;
    }
    if (sdPio)
    {
        sdReady = true;
        sdRaise(sdToCard ? kWriteReady : kReadReady);
        return;
    }
    if ((raw(kBase + kProCtl, 4) >> 8 & 3) != 2)
    {
        fprintf(stderr, "[sd] only ADMA2 is modelled: PROCTL %08X, XFERTYP %08X, DSADDR %08X, ADSADDR %08X, pc %08X\n",
                raw(kBase + kProCtl, 4), raw(kBase + kXferTyp, 4), raw(kBase, 4), raw(kBase + kAdsAddr, 4), cpu.npc);
        sdRaise(kDmaError);
        return;
    }
    Cpu::DmaScope scope(cpu);
    uint32_t table = raw(kBase + kAdsAddr, 4);
    size_t done = 0;
    for (int i = 0; i < 1024 && done < sdBuffer.size(); i++, table += 8)
    {
        uint32_t attr = cpu.read<uint32_t>(table), address = cpu.read<uint32_t>(table + 4);
        if (!(attr & 1))
            break;
        uint32_t action = attr >> 4 & 3;
        if (action == 3)
        {
            table = address - 8;
            continue;
        }
        if (action == 2)
        {
            uint32_t length = attr >> 16 ? attr >> 16 : 65536;
            length = (uint32_t)std::min<size_t>(length, sdBuffer.size() - done);
            uint8_t* host = cpu.hostPointer(address, length);
            if (!host || (!sdToCard && address < Cpu::kFlashSize))
                break;
            if (sdToCard)
                memcpy(&sdBuffer[done], host, length);
            else
            {
                cpu.checkWatches(address, length);
                cpu.invalidateCode(address, length);
                memcpy(host, &sdBuffer[done], length);
            }
            done += length;
        }
        if (attr & 2)
            break;
    }
    if (done < sdBuffer.size())
    {
        fprintf(stderr, "[sd] bad ADMA table\n");
        card.finishTransfer();
        sdDataBusy = false;
        sdRaise(kDmaError);
        return;
    }
    sdFinishData(!sdToCard || card.writeData(sdBuffer.data(), (uint32_t)sdBuffer.size()));
}

bool Soc::insertCard(const std::string& path, std::string& error)
{
    bool ok = card.open(path, error);
    setPin(3, 0, !card.inserted()); // card detect on PTD0, low with a card
    return ok;
}

void Soc::ejectCard()
{
    card.close();
    setPin(3, 0, true);
}
