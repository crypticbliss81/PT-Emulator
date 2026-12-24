// Commands of the PT Emulator over USB MIDI.
//
// The PT Emulator (a PC program that runs this firmware) sends them as system
// exclusive messages, to a real Tracker or to the Tracker it emulates:
//   F0 7D 50 54 <command> [text] F7
// 7D is the ID for non-commercial use, 50 54 are "PT". The answer, where there
// is one, is F0 7D 50 54 <command> <status> F7 (status 0 = done).
//   01  USB storage mode, as Config > USB > Storage
//   03  end USB storage mode, as Exit on its screen
//   10  lend the card: the Tracker saves what is pending and leaves the card
//       alone, so the emulator can put a file onto its emulated card
//   11  take the card back and import the WAV file named in the text (a path
//       on the card) into the first free instrument slot; an empty text only
//       takes the card back. Answered at once (started), and when the import
//       has ended with command 12, its status and the slot (1 for the first).
// The commands are only taken while the Tracker is not recording, and one at
// a time; the change of mode stops playback like the menu does.

#include "core/interface.h"

#include "Platform.h"
#include "VoiceStreamManager.h"
#include "fileManager.h"
#include "log.h"
#include "mtSequencer.h"
#include "mtStructs.h"
#include "sampleImporter/sampleImporter.h"

#include <string.h>

namespace
{
constexpr uint8_t kHeader[] = { 0xF0, 0x7D, 0x50, 0x54 };

enum Command : uint8_t
{
    kStorageMode = 0x01,
    kStorageModeOff = 0x03,
    kLendCard = 0x10,
    kImportSample = 0x11,
    kImportEnded = 0x12,
};

enum Status : uint8_t
{
    kDone = 0,
    kBusy = 1,       // recording, another file operation, or a special screen
    kNoFreeSlot = 2, // all instrument slots are used
    kCannotImport = 3,
    kNoCard = 4,
};

// The emulator gives the card back after a few seconds at most; if it does
// not, the Tracker takes it back by itself.
constexpr uint32_t kLendLimitMs = 10000;

// Filled by the MIDI callback, taken by the interface's update: the commands
// do file and USB work that does not belong inside the MIDI driver.
bool commandPending = false;
uint8_t pendingCommand = 0;
char pendingText[200];

void reply(uint8_t command, uint8_t status)
{
    uint8_t message[] = { 0xF0, 0x7D, 0x50, 0x54, command, status, 0xF7 };
    mtInterface.getPlatform()->getUsbMidi()->sendSysEx(message, sizeof(message));
}

void replyWithSlot(uint8_t command, uint8_t status, uint8_t slot)
{
    uint8_t message[] = { 0xF0, 0x7D, 0x50, 0x54, command, status, (uint8_t)(slot + 1), 0xF7 };
    mtInterface.getPlatform()->getUsbMidi()->sendSysEx(message, sizeof(message));
}

bool isBusy()
{
    return sequencer.isRec() || newFileManager.getStatus() != fmIdle ||
           newFileManager.getCurrentOperation() != fmNoOperation;
}
} // namespace

void handleEmulatorSysEx(const uint8_t* data, uint16_t length, bool complete)
{
    if (!complete || length < 6 || memcmp(data, kHeader, sizeof(kHeader)) != 0 ||
        data[length - 1] != 0xF7 || commandPending)
    {
        return;
    }

    pendingCommand = data[4];
    uint16_t textLength = 0;
    for (uint16_t i = 5; i < length - 1 && textLength < sizeof(pendingText) - 1; i++)
    {
        if (data[i] >= 0x20 && data[i] < 0x7F) // plain ASCII only
        {
            pendingText[textLength++] = (char)data[i];
        }
    }
    pendingText[textLength] = 0;
    commandPending = true;
}

//=================================================================================================
//============================ COMMANDS ===========================================================
//=================================================================================================
void Interface::processRemoteCommand()
{
    // An import started for the emulator has ended: answer, and show the
    // instrument where the Tracker shows instruments.
    if (remoteImportRunning)
    {
        uint8_t status = newFileManager.getStatus();
        if (status == fmImportSamplesEnd || status >= fmError)
        {
            remoteImportRunning = false;
            replyWithSlot(kImportEnded, status == fmImportSamplesEnd ? kDone : kCannotImport, remoteImportSlot);
            if (onScreenModule != &sampleImporter)
            {
                // The sample loader lists the instruments anew when it opens; the
                // module on screen would take the end of the import for its own.
                newFileManager.clearStatus();
                ip->unblockAllInputs();
                switchModuleByButton(onScreenModule, interfaceButtonSampleLoad, remoteImportSlot + 1u); // shows that slot
            }
        }
    }

    if (cardLentToEmulator && cardLentTimer > kLendLimitMs)
    {
        LOG("the emulator did not give the card back");
        takeCardBackFromEmulator();
    }

    if (!commandPending)
    {
        return;
    }
    uint8_t command = pendingCommand;
    char text[sizeof(pendingText)];
    strcpy(text, pendingText);
    commandPending = false;

    if (operatingMode != mtOperatingModeRun)
    {
        reply(command, kBusy);
        return;
    }

    switch (command)
    {
        case kStorageMode:
            if (sequencer.isRec())
            {
                return;
            }
            setFileTransferMode(true);
            break;
        case kStorageModeOff: setFileTransferMode(false); break;
        case kLendCard: lendCardToEmulator(command); break;
        case kImportSample: importSampleForEmulator(command, text); break;
        default: break;
    }
}

void Interface::lendCardToEmulator(uint8_t command)
{
    if (cardLentToEmulator)
    {
        reply(command, kDone);
        return;
    }
    if (!fileSystem->isSdCardInserted())
    {
        reply(command, kNoCard);
        return;
    }
    if (isBusy() || specialScreenMode != specialScreenModeDisabled)
    {
        reply(command, kBusy);
        return;
    }

    // As for USB storage mode: nothing may stream from the card while someone
    // else writes to it, and nothing that is pending may be saved meanwhile.
    if (sequencer.getSeqState() != Sequencer::SEQ_STATE_STOP)
    {
        sequencer.stop();
    }
    sequencer.stopManualNotes();
    if (!newFileManager.flushWorkspaceSave())
    {
        reply(command, kBusy);
        return;
    }
    newFileManager.setWorkspaceSaveSuspended(true);
    voiceStreamManager.setSuspended(true);
    ip->blockAllInputs();

    cardLentToEmulator = true;
    cardLentTimer = 0;
    LOG("card lent to the emulator");
    reply(command, kDone);
}

bool Interface::takeCardBackFromEmulator()
{
    if (!cardLentToEmulator)
    {
        return false;
    }
    cardLentToEmulator = false;

    // The emulator has changed the card behind the filesystem driver's back.
    bool mounted = fileSystem->remount();
    if (mounted)
    {
        voiceStreamManager.rebindAllInstrumentStreamFiles();
    }
    voiceStreamManager.setSuspended(false);
    newFileManager.setWorkspaceSaveSuspended(false);
    ip->unblockAllInputs();
    interfaceGlobals.refreshFileExplorer = true;
    LOG("card back from the emulator");
    return mounted;
}

void Interface::importSampleForEmulator(uint8_t command, const char* path)
{
    if (!cardLentToEmulator)
    {
        reply(command, kBusy);
        return;
    }
    if (!takeCardBackFromEmulator())
    {
        reply(command, kNoCard);
        return;
    }
    if (path[0] == 0)
    {
        reply(command, kDone);
        return;
    }

    // "Samples/Dropped/kick.wav": the folder, and the name without ".wav"
    char folder[sizeof(pendingText)];
    char name[sizeof(pendingText)];
    const char* slash = strrchr(path, '/');
    if (slash == nullptr)
    {
        strcpy(folder, "");
        strcpy(name, path);
    }
    else
    {
        size_t folderLength = slash - path;
        memcpy(folder, path, folderLength);
        folder[folderLength] = 0;
        strcpy(name, slash + 1);
    }
    size_t nameLength = strlen(name);
    if (nameLength < 5 || strcasecmp(name + nameLength - 4, ".wav") != 0)
    {
        reply(command, kCannotImport);
        return;
    }
    name[nameLength - 4] = 0;

    int slot = -1;
    for (uint8_t i = 0; i < kSampleInstrumentsCount; i++)
    {
        if (!mtProject.instrument[i].isActive)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        reply(command, kNoFreeSlot);
        return;
    }

    if (isBusy() || !newFileManager.importSampleToProject(folder, name, (uint8_t)slot))
    {
        // also when it is no WAV file the Tracker can read, or does not fit in memory
        reply(command, kCannotImport);
        return;
    }
    remoteImportRunning = true;
    remoteImportSlot = (uint8_t)slot;
    LOG("importing a sample for the emulator");
    reply(command, kDone);
}
