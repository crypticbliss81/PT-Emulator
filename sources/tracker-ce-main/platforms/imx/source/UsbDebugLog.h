#ifndef SOURCE_USBDEBUGLOG_H_
#define SOURCE_USBDEBUGLOG_H_

#include <stdint.h>

#ifdef __cplusplus
class PlatformImpl;
extern "C" {
#endif

#ifdef USB_DEBUG_LOG

typedef struct
{
    volatile uint32_t isoTxCount;
    volatile uint32_t isoTxZeroCount;
    volatile uint32_t isoTxErrCount;
    volatile uint32_t isoTxLastLen;
    volatile uint32_t isoTxUnderrunCount;
    volatile uint32_t isoTxBufResetCount;

    volatile uint32_t isoRxCount;
    volatile uint32_t isoRxErrCount;
    volatile uint32_t isoRxLastLen;
    volatile uint32_t isoFbCount;
    volatile uint32_t isoFbErrCount;

    volatile uint32_t midiRxPackets;
    volatile uint32_t midiTxPackets;
    volatile uint32_t midiErrCount;
    volatile uint32_t midiLoggedCount;

    volatile uint32_t ehciUriCount;
    volatile uint32_t ehciPciCount;
    volatile uint32_t ehciUiCount;
    volatile uint32_t ehciUeiCount;
    volatile uint32_t ehciSetupBitCount;
} UsbDebugStats;

extern UsbDebugStats g_usbDebugStats;

void UsbDebugLog_Printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void UsbDebugLog_LogSetup(uint8_t bmRequestType,
                          uint8_t bRequest,
                          uint16_t wValue,
                          uint16_t wIndex,
                          uint16_t wLength,
                          uint8_t devState,
                          uint32_t status,
                          uint32_t respLen);
void UsbDebugLog_LogSetupOutData(uint8_t bmRequestType,
                                 uint8_t bRequest,
                                 uint16_t wValue,
                                 uint16_t wIndex,
                                 const uint8_t* data,
                                 uint32_t len,
                                 uint32_t status);
void UsbDebugLog_Update(void);

#ifdef __cplusplus
}
void UsbDebugLog_Init(PlatformImpl* platform);
#endif

#else /* USB_DEBUG_LOG */

#define UsbDebugLog_Printf(...) ((void)0)
#define UsbDebugLog_LogSetup(...) ((void)0)
#define UsbDebugLog_LogSetupOutData(...) ((void)0)
#define UsbDebugLog_Update() ((void)0)

#ifdef __cplusplus
}
static inline void UsbDebugLog_Init(PlatformImpl*) {}
#endif

#endif /* USB_DEBUG_LOG */

#endif /* SOURCE_USBDEBUGLOG_H_ */
