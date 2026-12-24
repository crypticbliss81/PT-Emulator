#include "UsbDebugLog.h"

#ifdef USB_DEBUG_LOG

#include "MIMXRT1051.h"
#include "PlatformImpl.h"
#include "TimeControl.h"
#include "usb_device_config.h"
#include "composite.h"
#include "cr_section_macros.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

extern volatile uint32_t msTicks;
extern usb_composite_state_t g_UsbState;
extern usb_device_composite_struct_t g_composite;
extern volatile uint32_t audioToSend;
extern volatile int32_t samplesToRecv;
extern uint32_t minToSend;
extern uint32_t maxToSend;

UsbDebugStats g_usbDebugStats = {};

namespace
{
constexpr uint32_t kRingSize = 16384U;
constexpr uint32_t kRingMask = kRingSize - 1U;
constexpr uint32_t kFlushIntervalMs = 500U;
constexpr uint32_t kHwPollIntervalMs = 100U;
constexpr uint32_t kStatsIntervalMs = 2000U;
constexpr uint32_t kFlushChunkSize = 2048U;
constexpr const char* kLogFilePath = "/usb_debug.log";

__NOINIT(EXTERNAL_RAM) char s_ring[kRingSize];
volatile uint32_t s_head = 0;
volatile uint32_t s_tail = 0;
volatile uint32_t s_droppedBytes = 0;

PlatformImpl* s_platform = nullptr;
bool s_headerWritten = false;
bool s_hwSnapshotValid = false;
uint32_t s_lastFlushMs = 0;
uint32_t s_lastHwPollMs = 0;
uint32_t s_lastStatsMs = 0;

uint32_t s_lastPortsc1 = 0;
uint32_t s_lastOtgsc = 0;
uint32_t s_lastUsbcmd = 0;
bool s_lastCharging = false;
bool s_lastChargingValid = false;

UsbDebugStats s_prevStats = {};

inline uint32_t ringUsed()
{
    return s_head - s_tail;
}

void ringWriteRaw(const char* data, uint32_t len)
{
    if (len == 0)
    {
        return;
    }

    uint32_t primask = __get_PRIMASK();
    __disable_irq();

    uint32_t used = s_head - s_tail;
    uint32_t freeSpace = kRingSize - used;
    if (len > freeSpace)
    {
        s_droppedBytes += len;
        __set_PRIMASK(primask);
        return;
    }

    uint32_t pos = s_head & kRingMask;
    uint32_t first = kRingSize - pos;
    if (first > len)
    {
        first = len;
    }
    memcpy(&s_ring[pos], data, first);
    if (len > first)
    {
        memcpy(&s_ring[0], data + first, len - first);
    }
    s_head += len;

    __set_PRIMASK(primask);
}

const char* speedStr(uint32_t pspd)
{
    switch (pspd)
    {
        case 0: return "FS";
        case 1: return "LS";
        case 2: return "HS";
        default: return "??";
    }
}

const char* stdReqName(uint8_t bRequest)
{
    switch (bRequest)
    {
        case 0x00: return "GET_STATUS";
        case 0x01: return "CLEAR_FEATURE";
        case 0x03: return "SET_FEATURE";
        case 0x05: return "SET_ADDRESS";
        case 0x06: return "GET_DESC";
        case 0x07: return "SET_DESC";
        case 0x08: return "GET_CONFIG";
        case 0x09: return "SET_CONFIG";
        case 0x0A: return "GET_IFACE";
        case 0x0B: return "SET_IFACE";
        case 0x0C: return "SYNCH_FRAME";
        default: return "STD_UNK";
    }
}

const char* descTypeName(uint8_t descType)
{
    switch (descType)
    {
        case 0x01: return "DEV";
        case 0x02: return "CFG";
        case 0x03: return "STR";
        case 0x04: return "IFACE";
        case 0x05: return "EP";
        case 0x06: return "DEV_QUAL";
        case 0x07: return "OTHER_SPD";
        case 0x0F: return "BOS";
        default: return "UNK";
    }
}

void logHwState(const char* tag)
{
    uint32_t portsc1 = USB1->PORTSC1;
    uint32_t otgsc = USB1->OTGSC;
    uint32_t usbcmd = USB1->USBCMD;
    uint32_t usbsts = USB1->USBSTS;

    uint32_t bsv = (otgsc & USBHS_OTGSC_BSV_MASK) ? 1U : 0U;
    uint32_t asv = (otgsc & USBHS_OTGSC_ASV_MASK) ? 1U : 0U;
    uint32_t id = (otgsc & USBHS_OTGSC_ID_MASK) ? 1U : 0U;

    uint32_t ccs = (portsc1 & USBHS_PORTSC1_CCS_MASK) ? 1U : 0U;
    uint32_t pe = (portsc1 & USBHS_PORTSC1_PE_MASK) ? 1U : 0U;
    uint32_t pr = (portsc1 & USBHS_PORTSC1_PR_MASK) ? 1U : 0U;
    uint32_t susp = (portsc1 & USBHS_PORTSC1_SUSP_MASK) ? 1U : 0U;
    uint32_t pspd = (portsc1 & USBHS_PORTSC1_PSPD_MASK) >> USBHS_PORTSC1_PSPD_SHIFT;
    uint32_t ls = (portsc1 & USBHS_PORTSC1_LS_MASK) >> USBHS_PORTSC1_LS_SHIFT;
    uint32_t rs = (usbcmd & USBHS_USBCMD_RS_MASK) ? 1U : 0U;

    UsbDebugLog_Printf(
      "HW[%s] VBUS=%lu ASV=%lu ID=%lu RS=%lu CCS=%lu PE=%lu PR=%lu SUSP=%lu SPD=%s LS=%lu "
      "PORTSC1=0x%08lX OTGSC=0x%08lX USBSTS=0x%08lX\n",
      tag,
      (unsigned long)bsv,
      (unsigned long)asv,
      (unsigned long)id,
      (unsigned long)rs,
      (unsigned long)ccs,
      (unsigned long)pe,
      (unsigned long)pr,
      (unsigned long)susp,
      speedStr(pspd),
      (unsigned long)ls,
      (unsigned long)portsc1,
      (unsigned long)otgsc,
      (unsigned long)usbsts);
}

void logBatteryState(const char* tag)
{
#ifdef TRACKER_MINI
    if (s_platform == nullptr || s_platform->getBattery() == nullptr)
    {
        return;
    }
    Battery* batt = s_platform->getBattery();
    bool chg = batt->getCharging();
    int lvl = batt->getLevel();
    int mv = (int)(batt->getVoltage() * 1000.0f);
    UsbDebugLog_Printf("BATT[%s] charging=%d level=%d%% voltage=%dmV\n", tag, chg ? 1 : 0, lvl, mv);
#else
    (void)tag;
#endif
}

void flushToSd()
{
    if (s_platform == nullptr)
    {
        return;
    }

    FileSystem* fs = s_platform->getFileSystem();
    if (fs == nullptr || !fs->isSdCardInserted() || fs->isAsyncReadBusy() ||
        g_UsbState.isStorageEnabled)
    {
        return;
    }

    uint32_t dropped = 0;
    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        dropped = s_droppedBytes;
        s_droppedBytes = 0;
        __set_PRIMASK(primask);
    }

    if (dropped > 0)
    {
        UsbDebugLog_Printf("WARN ring overflow: dropped %lu bytes\n", (unsigned long)dropped);
    }

    uint32_t pending = ringUsed();
    if (pending == 0)
    {
        return;
    }

    auto [isOpen, fh] = fs->openFile(kLogFilePath, FileSystem::FileOpenMode::kWriteAppend, nullptr);
    if (!isOpen || fh == nullptr)
    {
        return;
    }

    static char chunk[kFlushChunkSize];
    while (ringUsed() > 0)
    {
        uint32_t toRead = 0;
        {
            uint32_t primask = __get_PRIMASK();
            __disable_irq();
            uint32_t avail = s_head - s_tail;
            toRead = (avail > kFlushChunkSize) ? kFlushChunkSize : avail;
            uint32_t pos = s_tail & kRingMask;
            uint32_t first = kRingSize - pos;
            if (first > toRead)
            {
                first = toRead;
            }
            memcpy(chunk, &s_ring[pos], first);
            if (toRead > first)
            {
                memcpy(chunk + first, &s_ring[0], toRead - first);
            }
            s_tail += toRead;
            __set_PRIMASK(primask);
        }

        if (toRead > 0)
        {
            fs->writeFile(chunk, toRead, fh);
        }
    }

    fs->closeFile(fh);
}

} // namespace

extern "C" void UsbDebugLog_Printf(const char* fmt, ...)
{
    char line[256];
    int prefixLen = snprintf(line, sizeof(line), "[%10lu] ", (unsigned long)msTicks);
    if (prefixLen < 0 || prefixLen >= (int)sizeof(line))
    {
        return;
    }

    va_list args;
    va_start(args, fmt);
    int msgLen = vsnprintf(line + prefixLen, sizeof(line) - (size_t)prefixLen, fmt, args);
    va_end(args);

    if (msgLen <= 0)
    {
        return;
    }

    uint32_t totalLen = (uint32_t)prefixLen + (uint32_t)msgLen;
    if (totalLen >= sizeof(line))
    {
        totalLen = sizeof(line) - 1U;
        line[totalLen - 1U] = '\n';
    }

    ringWriteRaw(line, totalLen);
}

extern "C" void UsbDebugLog_LogSetup(uint8_t bmRequestType,
                                     uint8_t bRequest,
                                     uint16_t wValue,
                                     uint16_t wIndex,
                                     uint16_t wLength,
                                     uint8_t devState,
                                     uint32_t status,
                                     uint32_t respLen)
{
    uint8_t reqType = (bmRequestType >> 5) & 0x03U;
    const char* typeTag = (reqType == 0) ? "STD" : (reqType == 1) ? "CLS" : (reqType == 2) ? "VND" : "RSV";
    const char* dirTag = (bmRequestType & 0x80U) ? "IN" : "OUT";
    const char* resultTag = (status == 0U) ? "OK" : "STALL";

    if (reqType == 0 && bRequest == 0x06U)
    {
        uint8_t dType = (uint8_t)(wValue >> 8);
        uint8_t dIdx = (uint8_t)(wValue & 0xFFU);
        UsbDebugLog_Printf(
          "SETUP %s %s %s(%s idx=%u) bm=0x%02X val=0x%04X idx=0x%04X wLen=%u st=%u -> %s(%lu) rspLen=%lu\n",
          typeTag,
          dirTag,
          stdReqName(bRequest),
          descTypeName(dType),
          (unsigned)dIdx,
          (unsigned)bmRequestType,
          (unsigned)wValue,
          (unsigned)wIndex,
          (unsigned)wLength,
          (unsigned)devState,
          resultTag,
          (unsigned long)status,
          (unsigned long)respLen);
    }
    else if (reqType == 0)
    {
        UsbDebugLog_Printf(
          "SETUP %s %s %s bm=0x%02X req=0x%02X val=0x%04X idx=0x%04X wLen=%u st=%u -> %s(%lu) rspLen=%lu\n",
          typeTag,
          dirTag,
          stdReqName(bRequest),
          (unsigned)bmRequestType,
          (unsigned)bRequest,
          (unsigned)wValue,
          (unsigned)wIndex,
          (unsigned)wLength,
          (unsigned)devState,
          resultTag,
          (unsigned long)status,
          (unsigned long)respLen);
    }
    else
    {
        UsbDebugLog_Printf(
          "SETUP %s %s bm=0x%02X req=0x%02X val=0x%04X idx=0x%04X wLen=%u st=%u -> %s(%lu) rspLen=%lu\n",
          typeTag,
          dirTag,
          (unsigned)bmRequestType,
          (unsigned)bRequest,
          (unsigned)wValue,
          (unsigned)wIndex,
          (unsigned)wLength,
          (unsigned)devState,
          resultTag,
          (unsigned long)status,
          (unsigned long)respLen);
    }
}

extern "C" void UsbDebugLog_LogSetupOutData(uint8_t bmRequestType,
                                            uint8_t bRequest,
                                            uint16_t wValue,
                                            uint16_t wIndex,
                                            const uint8_t* data,
                                            uint32_t len,
                                            uint32_t status)
{
    char hex[40];
    uint32_t pos = 0;
    uint32_t show = (len > 8U) ? 8U : len;
    for (uint32_t i = 0; i < show && pos + 3U < sizeof(hex); ++i)
    {
        pos += (uint32_t)snprintf(hex + pos, sizeof(hex) - pos, "%02X ", data ? data[i] : 0U);
    }
    hex[pos] = '\0';

    UsbDebugLog_Printf(
      "SETUP_OUT_DATA bm=0x%02X req=0x%02X val=0x%04X idx=0x%04X len=%lu [%s] -> %s(%lu)\n",
      (unsigned)bmRequestType,
      (unsigned)bRequest,
      (unsigned)wValue,
      (unsigned)wIndex,
      (unsigned long)len,
      hex,
      (status == 0U) ? "OK" : "STALL",
      (unsigned long)status);
}

void UsbDebugLog_Init(PlatformImpl* platform)
{
    s_platform = platform;
    s_headerWritten = false;
    s_hwSnapshotValid = false;
    s_lastFlushMs = msTicks;
    s_lastHwPollMs = msTicks;
    s_lastStatsMs = msTicks;

    UsbDebugLog_Printf("================================================================\n");
    UsbDebugLog_Printf("USB DEBUG SESSION START: %s (build %s)\n",
#ifdef TRACKER_MINI
                       "TrackerMini",
#else
                       "TrackerPlus",
#endif
                       BUILD_ID);
    UsbDebugLog_Printf("CFG: UAC=%d bMaxPower=%umA selfPower=%u audioInCh=%u audioOutCh=%u "
                       "hsInPkt=%u hsOutPkt=%u rate=%uHz phy=%s forceFS=%d\n",
                       USB_DEVICE_CONFIG_AUDIO_CLASS_2_0 ? 2 : 1,
                       (unsigned)(USB_DEVICE_MAX_POWER * 2U),
                       (unsigned)USB_DEVICE_CONFIG_SELF_POWER,
                       (unsigned)AUDIO_IN_FORMAT_CHANNELS,
                       (unsigned)AUDIO_OUT_FORMAT_CHANNELS,
                       (unsigned)HS_ISO_IN_ENDP_PACKET_SIZE,
                       (unsigned)HS_ISO_OUT_ENDP_PACKET_SIZE,
                       (unsigned)AUDIO_IN_SAMPLING_RATE_KHZ,
#ifdef USB_PHY_NOMINAL
                       "NOMINAL(0C/06/06)",
#else
                       "ORIG(00/0F/0F)",
#endif
#ifdef USB_FORCE_FULL_SPEED
                       1
#else
                       0
#endif
    );
    UsbDebugLog_Printf("STATE: midi=%d audioOut=%d(%uch) audioIn2=%d msc=%d cdc=%d forceFS=%d attach=%u cfg=%u\n",
                       g_UsbState.isMidiEnabled ? 1 : 0,
                       g_UsbState.isAudioInEnabled ? 1 : 0,
                       (unsigned)g_UsbState.audioOutChannels,
                       g_UsbState.isAudioOutEnabled ? 1 : 0,
                       g_UsbState.isStorageEnabled ? 1 : 0,
                       g_UsbState.isSerialEnabled ? 1 : 0,
                       g_UsbState.forceFullSpeed ? 1 : 0,
                       (unsigned)g_composite.attach,
                       (unsigned)g_composite.currentConfiguration);
    logHwState("INIT");
    logBatteryState("INIT");

    s_lastPortsc1 = USB1->PORTSC1;
    s_lastOtgsc = USB1->OTGSC;
    s_lastUsbcmd = USB1->USBCMD;
    s_hwSnapshotValid = true;
    s_headerWritten = true;

    flushToSd();
}

extern "C" void UsbDebugLog_Update(void)
{
    if (!s_headerWritten || s_platform == nullptr)
    {
        return;
    }

    uint32_t now = msTicks;

    // Poll hardware USB registers & battery charging transitions every 100ms
    if ((uint32_t)(now - s_lastHwPollMs) >= kHwPollIntervalMs)
    {
        s_lastHwPollMs = now;

        constexpr uint32_t kPortMask = USBHS_PORTSC1_CCS_MASK | USBHS_PORTSC1_PE_MASK |
                                       USBHS_PORTSC1_PR_MASK | USBHS_PORTSC1_SUSP_MASK |
                                       USBHS_PORTSC1_PSPD_MASK | USBHS_PORTSC1_LS_MASK;
        constexpr uint32_t kOtgMask = USBHS_OTGSC_BSV_MASK | USBHS_OTGSC_ASV_MASK |
                                      USBHS_OTGSC_ID_MASK;
        constexpr uint32_t kCmdMask = USBHS_USBCMD_RS_MASK;

        uint32_t p = USB1->PORTSC1;
        uint32_t o = USB1->OTGSC;
        uint32_t c = USB1->USBCMD;

        if (!s_hwSnapshotValid || ((p ^ s_lastPortsc1) & kPortMask) ||
            ((o ^ s_lastOtgsc) & kOtgMask) || ((c ^ s_lastUsbcmd) & kCmdMask))
        {
            s_lastPortsc1 = p;
            s_lastOtgsc = o;
            s_lastUsbcmd = c;
            s_hwSnapshotValid = true;
            logHwState("CHG");
            logBatteryState("USB_CHG");
        }

#ifdef TRACKER_MINI
        if (s_platform->getBattery() != nullptr && s_platform->getBattery()->getState())
        {
            bool chg = s_platform->getBattery()->getCharging();
            if (!s_lastChargingValid || chg != s_lastCharging)
            {
                s_lastCharging = chg;
                s_lastChargingValid = true;
                logBatteryState("CHG");
            }
        }
#endif
    }

    // Periodic streaming statistics every 2 seconds if anything changed
    if ((uint32_t)(now - s_lastStatsMs) >= kStatsIntervalMs)
    {
        s_lastStatsMs = now;
        UsbDebugStats cur = g_usbDebugStats;
        bool changed = (cur.isoTxCount != s_prevStats.isoTxCount) ||
                       (cur.isoTxErrCount != s_prevStats.isoTxErrCount) ||
                       (cur.isoRxCount != s_prevStats.isoRxCount) ||
                       (cur.isoRxErrCount != s_prevStats.isoRxErrCount) ||
                       (cur.isoFbCount != s_prevStats.isoFbCount) ||
                       (cur.midiRxPackets != s_prevStats.midiRxPackets) ||
                       (cur.midiTxPackets != s_prevStats.midiTxPackets) ||
                       (cur.midiErrCount != s_prevStats.midiErrCount) ||
                       (cur.ehciUriCount != s_prevStats.ehciUriCount) ||
                       (cur.ehciUiCount != s_prevStats.ehciUiCount) ||
                       (cur.ehciUeiCount != s_prevStats.ehciUeiCount) ||
                       (cur.ehciSetupBitCount != s_prevStats.ehciSetupBitCount);
        if (changed)
        {
            UsbDebugLog_Printf(
              "STATS attach=%u rec=%u play=%u | ISR uri=%lu pci=%lu ui=%lu uei=%lu setup=%lu | "
              "TX:%lu(z=%lu err=%lu ur=%lu rst=%lu last=%lu toSend=%lu min=%lu max=%lu) | "
              "RX:%lu(err=%lu last=%lu toRecv=%ld fb=%lu/%lu) | MIDI rx=%lu tx=%lu err=%lu\n",
              (unsigned)g_composite.attach,
              (unsigned)g_composite.audioUnified.startRec,
              (unsigned)g_composite.audioUnified.startPlayFlag,
              (unsigned long)(cur.ehciUriCount - s_prevStats.ehciUriCount),
              (unsigned long)(cur.ehciPciCount - s_prevStats.ehciPciCount),
              (unsigned long)(cur.ehciUiCount - s_prevStats.ehciUiCount),
              (unsigned long)(cur.ehciUeiCount - s_prevStats.ehciUeiCount),
              (unsigned long)(cur.ehciSetupBitCount - s_prevStats.ehciSetupBitCount),
              (unsigned long)(cur.isoTxCount - s_prevStats.isoTxCount),
              (unsigned long)(cur.isoTxZeroCount - s_prevStats.isoTxZeroCount),
              (unsigned long)(cur.isoTxErrCount - s_prevStats.isoTxErrCount),
              (unsigned long)(cur.isoTxUnderrunCount - s_prevStats.isoTxUnderrunCount),
              (unsigned long)(cur.isoTxBufResetCount - s_prevStats.isoTxBufResetCount),
              (unsigned long)cur.isoTxLastLen,
              (unsigned long)audioToSend,
              (unsigned long)((minToSend == UINT32_MAX) ? 0U : minToSend),
              (unsigned long)maxToSend,
              (unsigned long)(cur.isoRxCount - s_prevStats.isoRxCount),
              (unsigned long)(cur.isoRxErrCount - s_prevStats.isoRxErrCount),
              (unsigned long)cur.isoRxLastLen,
              (long)samplesToRecv,
              (unsigned long)(cur.isoFbCount - s_prevStats.isoFbCount),
              (unsigned long)(cur.isoFbErrCount - s_prevStats.isoFbErrCount),
              (unsigned long)(cur.midiRxPackets - s_prevStats.midiRxPackets),
              (unsigned long)(cur.midiTxPackets - s_prevStats.midiTxPackets),
              (unsigned long)(cur.midiErrCount - s_prevStats.midiErrCount));
            s_prevStats = cur;
        }
    }

    // Flush to SD card every 500ms or when >= 4KB pending
    if (ringUsed() >= 4096U || (uint32_t)(now - s_lastFlushMs) >= kFlushIntervalMs)
    {
        s_lastFlushMs = now;
        flushToSd();
    }
}

#endif /* USB_DEBUG_LOG */
