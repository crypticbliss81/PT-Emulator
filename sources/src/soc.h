// MK66FX1M0 peripherals and the Tracker board around them.
#pragma once
#include "cpu.h"
#include "devices.h"
#include "sdcard.h"

#include <deque>
#include <functional>
#include <map>
#include <string>

struct Soc : IoBus
{
    Cpu cpu;
    Ft812 display;
    KeyScanner buttons, pads;
    LedDriver leds;
    Codec codec;
    FmRadio radio;
    SdCard card;

    // Interleaved stereo output, appended frame by frame.
    std::function<void(int16_t left, int16_t right)> audioSink;
    uint64_t audioFrames = 0;
    // Fetches the next frame at the line and microphone jacks.
    std::function<void(int16_t& left, int16_t& right)> audioSource;
    bool trace = false;
    // The extended panel: a display up to this high (0: the real one). The
    // processor then has a unique ID that no real chip has, by which the CE
    // with "_EP" knows it may draw more (SIM_UIDH..L = "PTEM" "ULAT" "OR" 01,
    // height). Takes effect at the next reset.
    uint16_t extendedHeight = 0;

    Soc();
    bool loadFirmware(const std::string& path, std::string& error);
    // Intel HEX text; the flash only changes when the whole image is good.
    bool loadFirmwareText(const std::string& text, const std::string& name, std::string& error);

    // The bootloader chip of the Original Tracker. The firmware writes the file
    // name to /Firmware/_fwinfo and pulls PTA1 low; the chip then flashes that
    // .ptf from the card and starts the processor again. The recessed reset
    // button starts it as well (pressBootloaderButton).
    void pressBootloaderButton();
    struct Flashed
    {
        std::string name, image; // file name on the card, HEX text
    };
    std::vector<Flashed> flashed; // what the bootloader flashed, for the front end to take
    std::string bootloaderMessage; // the last error of the bootloader, if any
    // Called after flashing and before the new firmware starts, e.g. to switch the EEPROM.
    std::function<void()> onFlashed;
    void reset();
    void run(uint64_t cycles);

    // SD card slot
    bool insertCard(const std::string& path, std::string& error);
    void ejectCard();

    // Board inputs
    void setPin(int port, int bit, bool high);
    void buttonKey(uint8_t number, bool pressed);
    void padKey(uint8_t number, bool pressed);
    void turnEncoder(int steps) { encoderCount += steps; }
    uint16_t turnEncoderValue() const { return encoderCount; } // the quadrature counter, for tests

    // MIDI jacks, raw bytes
    void midiInput(const uint8_t* bytes, size_t count);
    std::function<void(uint8_t)> midiSink;

    // USB cable to a PC. MIDI goes in as whole messages and comes out as bytes.
    void setUsbCable(bool plugged);
    bool usbConfigured() const { return usb.configured; }
    bool usbHasMidi() const { return usb.midiIn != 0; }
    void usbMidiInput(const uint8_t* bytes, size_t count);
    std::function<void(uint8_t)> usbMidiSink;

    std::string unknownReport() const;

    // For the debugger (soc_debug.cpp): looks without side effects. False for
    // an address without memory, or a register whose reading changes something.
    bool peek(uint32_t address, uint8_t& value);
    struct IcState
    {
        const char* name;     // the part, e.g. "FT812"
        const char* function; // what it does on the board
        std::string state;
        double clock = 0;     // Hz of the clock that `cycles` counts; 0: no count
        uint64_t cycles = 0;
        bool hasBusy = false;
        uint64_t busy = 0;    // core clock cycles in which it was at work
        bool estimated = false; // busy is worked out from the amount of data
        uint64_t operations = 0;
        const char* unit = ""; // of the operations
    };
    std::vector<IcState> icStates();
    static std::string exceptionName(int exception);

    // IoBus
    uint32_t ioRead(uint32_t addr, int size) override;
    void ioWrite(uint32_t addr, uint32_t value, int size) override;
    void runEvents() override;
    void systemReset() override { resetRequested = true; cpu.stopRequested = true; cpu.requestAttention(); }

    bool resetRequested = false, bootloaderRequested = false;
    std::vector<uint8_t> eeprom = std::vector<uint8_t>(4096, 0xFF);

  private:
    // What the parts did since power-on, for icStates(). Only counted, never read by the emulation.
    enum Ic
    {
        kIcButtons,
        kIcPads,
        kIcLeds,
        kIcCodec,
        kIcRadio,
        kIcI2c0,
        kIcI2c2,
        kIcSpi2,
        kIcI2s,
        kIcUart,
        kIcSdCard,
        kIcUsb,
        kIcCrc,
        kIcDma,
        kIcCount
    };
    struct Activity
    {
        uint64_t operations = 0, clocks = 0, busy = 0;
    } activity[kIcCount];
    void countActivity(Ic ic, uint64_t clocks, uint64_t busy)
    {
        activity[ic].operations++;
        activity[ic].clocks += clocks;
        activity[ic].busy += busy;
    }
    uint64_t dmaRequests[32] = {}, dmaBytes[32] = {}, pitExpired[4] = {}, pitClocks[4] = {}, usbBytes[2] = {};
    bool peeking = false; // noteUnknown keeps out of it
    void runBootloader(bool button);

    enum Event
    {
        kEvI2c0,
        kEvI2c2,
        kEvSpi2,
        kEvAudio,
        kEvFrame,
        kEvSdCommand,
        kEvSdData,
        kEvUartTx,
        kEvUartRx,
        kEvKeyPause,
        kEvUsb,
        kEvUsbFrame,
        kEvPit0,
        kEvPit1,
        kEvPit2,
        kEvPit3,
        kEventCount
    };
    uint64_t eventTime[kEventCount];
    void schedule(Event e, uint64_t delay);
    void cancel(Event e);
    void refreshNextEvent();

    // Plain storage for registers without special behaviour.
    std::vector<uint8_t> regs = std::vector<uint8_t>(0x100000, 0);
    uint32_t raw(uint32_t addr, int size) const;
    void setRaw(uint32_t addr, uint32_t v, int size);
    struct Access
    {
        uint64_t reads = 0, writes = 0;
        uint32_t pc = 0, lastValue = 0;
    };
    std::map<uint32_t, Access> unknown;
    void noteUnknown(uint32_t addr, bool isWrite, uint32_t value);

    uint64_t busDivider() const { return ((raw(0x40048044, 4) >> 24) & 15) + 1; }

    // GPIO
    uint32_t pinLevel[5], gpioOut[5] = {}, gpioDir[5] = {}, portFlags[5] = {};
    uint32_t pinState(int port) const;
    void gpioChanged(int port, uint32_t before);
    void updatePortIrq(int port);
    void updateKeyLines();

    // I2C
    struct I2c
    {
        uint8_t a1 = 0, f = 0, c1 = 0, s = 0x80, d = 0, c2 = 0, flt = 0;
        bool addressPhase = false, reading = false, pendingAck = false, receiving = false;
        I2cDevice* device = nullptr;
        int irq = 0;
        int bus = 0;
    } i2c[2];
    uint32_t i2cRead(I2c& b, uint32_t off);
    void i2cWrite(I2c& b, uint32_t off, uint8_t v);
    void i2cDone(I2c& b);
    uint64_t i2cByteTime(const I2c& b) const;
    I2cDevice* findDevice(int bus, uint8_t address);

    // SPI2
    uint32_t spiSr = 0x42000000;
    std::deque<uint32_t> spiRx;
    bool spiEoqPending = false; // the frame in flight ends the queue
    void spiDmaPump();

    // DMA
    uint32_t dmaErq = 0, dmaInt = 0, dmaErr = 0;
    uint8_t* tcd(int ch) { return &regs[0x9000 + ch * 32]; }
    void dmaRequest(int ch);
    void dmaRequestSource(int source);
    void updateDmaIrq();

    // SDHC
    uint32_t sdStatus = 0;
    bool sdCommandBusy = false, sdDataBusy = false;
    bool sdToCard = false;
    bool sdPio = false;   // the current transfer goes through the data port
    bool sdReady = false; // the data port buffer can be accessed
    std::vector<uint8_t> sdBuffer;
    size_t sdPos = 0;
    void sdReset();
    void sdRaise(uint32_t bits);
    void sdUpdateIrq();
    uint64_t sdClock() const;
    uint32_t sdRead(uint32_t off);
    void sdWrite(uint32_t off, uint32_t v);
    void sdCommandDone();
    void sdDataDone();
    void sdFinishData(bool ok);

    // I2S
    uint32_t i2sTx = 0;
    int16_t txSlot[2] = {}, rxSlot[2] = {};
    int txIndex = 0, rxIndex = 0;
    void audioFrame();

    // FTM2 counts the quadrature signal of the jog wheel.
    uint16_t encoderCount = 0;

    // UART4 drives the MIDI jacks.
    struct
    {
        uint8_t shift = 0, hold = 0, received = 0;
        bool sending = false, holdFull = false, receivedFull = false;
    } uart;
    std::deque<uint8_t> uartIncoming;
    uint64_t uartByteTime() const;
    void uartUpdateIrq();
    uint32_t uartRead(uint32_t off);
    void uartWrite(uint32_t off, uint8_t v);

    // Flash controller
    uint8_t ftfl[16] = { 0x80, 0x01 };

    // PIT
    uint64_t pitStart[4] = {};
    void pitArm(int ch);

    uint32_t crcValue = 0;
    void crcFeed(uint32_t v, int size);

    // USB0 and the virtual host (usb.cpp)
    enum class UsbPhase
    {
        kDetached,
        kDebounce,
        kResetting,
        kRunning
    };
    struct UsbControlTransfer
    {
        uint8_t setup[8];
        int stage = 0, naks = 0;
        std::vector<uint8_t> data;
        std::function<void(bool ok, const std::vector<uint8_t>& data)> done;
    };
    struct UsbBus
    {
        UsbPhase phase = UsbPhase::kDetached;
        bool odd[16][2] = {}; // next buffer of each endpoint and direction
        int address = 0, frame = 0;
        uint64_t wait = 0;
        std::deque<UsbControlTransfer> controls;
        bool configured = false;
        uint16_t vendor = 0, product = 0;
        int midiIn = 0, midiOut = 0, serialIn = 0;
        std::vector<int> polls; // IN endpoints, asked once per frame
        size_t pollIndex = 0;
        int pollRepeat = 0;
        std::vector<uint32_t> midiToDevice;
        std::string serialLine;
    } usb;
    bool usbCable = false;
    static constexpr int kUsbNak = -1, kUsbStall = -2;
    uint8_t usbReg(uint32_t off) const;
    void setUsbReg(uint32_t off, uint8_t v);
    uint32_t usbRead(uint32_t off);
    void usbWrite(uint32_t off, uint8_t v);
    void usbUpdateIrq();
    void usbRaise(uint8_t bits);
    void usbCheckAttach();
    void usbKick();
    int usbTransaction(int ep, int pid, uint8_t* data, int length);
    void usbControl(uint8_t requestType, uint8_t request, uint16_t value, uint16_t index, uint16_t length,
                    std::function<void(bool, const std::vector<uint8_t>&)> done);
    void usbEnumerate();
    void usbFail(const char* what);
    void usbReadConfiguration(const std::vector<uint8_t>& d);
    void usbHostStep();
    void usbControlStep();
    void usbReceived(int ep, const uint8_t* data, int n);
    void usbFrame();
};
