#include "fileManager.h"
#include "fileManagerDefs.h"
#include "sampleImporter/sampleImporter.h"

#include "core/interfaceMenuPopup.h"
#include "core/interfacePopups.h"

#include "core/graphicProcessing.h"
#include "mtAudioEngine.h"
#include "projectEditor/projectEditor.h"

#include "Platform.h"
#include "mtConfig.h"
#include "mtPadBoard.h"
#include "mtPadsBacklight.h"
#include "util_string.h"

#include <cr_section_macros.h>

extern uint8_t externalRamScratchBuff[];

__NOINIT(EXTERNAL_RAM) strTrackerSpectrum cSampleImporter::spectrum[2];
__NOINIT(EXTERNAL_RAM) uint8_t cSampleImporter::instrumentSelectionTab[kSampleInstrumentsCount];
// Raw aligned storage avoids a static constructor writing to EXTERNAL_RAM (0x70000000)
// during .init_array before MK66 ExternalSdram::init() runs in setup().
__NOINIT(EXTERNAL_RAM)
alignas(FileBrowserData) static uint8_t s_browserDataStorage[sizeof(FileBrowserData)];

FileBrowserData& cSampleImporter::browserData()
{
    return *reinterpret_cast<FileBrowserData*>(s_browserDataStorage);
}

namespace
{
// Top 448 KB of externalRamScratchBuff ([320 KB .. 768 KB]), strictly above
// sdStream's [0 .. 320 KB] audio preview window.
static constexpr uint32_t kSdStreamReservedBytes = 320 * 1024;
static constexpr uint32_t kTotalSampleLoaderScratchBytes = 448 * 1024;
static constexpr uint32_t kSampleLoaderScratchBaseOffset =
  SHARED_SCRATCH_MEMORY_SIZE - kTotalSampleLoaderScratchBytes;

static constexpr uint32_t kExplorerPtrsBytes =
  cSampleImporter::kMaxExplorerEntries * sizeof(char*); // 32 KB
static constexpr uint32_t kFileSelectionBytes =
  cSampleImporter::kMaxExplorerEntries * sizeof(uint8_t); // 8 KB
static constexpr uint32_t kFileNamesPoolBytes =
  kTotalSampleLoaderScratchBytes - kExplorerPtrsBytes - kFileSelectionBytes; // 408 KB

static_assert(kSampleLoaderScratchBaseOffset >= kSdStreamReservedBytes,
              "Sample Loader scratch overlaps sdStream audio preview buffer");
static_assert(kExplorerPtrsBytes == 32 * 1024, "Expected 32 KB pointer table");
static_assert(kFileSelectionBytes == 8 * 1024, "Expected 8 KB selection bitmap");
static_assert(kFileNamesPoolBytes == 408 * 1024, "Expected 408 KB packed string pool");
static_assert(kSampleLoaderScratchBaseOffset + kTotalSampleLoaderScratchBytes <=
                SHARED_SCRATCH_MEMORY_SIZE,
              "Sample Loader scratch exceeds SHARED_SCRATCH_MEMORY_SIZE");
} // namespace

cSampleImporter sampleImporter;
static cSampleImporter* SI = &sampleImporter;

static void functMiniMiddle(uint8_t state);

static void functPads(uint8_t pad, uint8_t state, int16_t velo);

static void functMenu(uint8_t state);

static void functPlayAction();

static void functEnter();
static void functRename();
static void functDeleteUnused();
static void functShift(uint8_t state);

static void functInstrumentAdd();
static void functInstrumentAddNext();
// static  uint8_t functInstrumentWavetableAdd();
static void functInstrumentDelete();

static void functInstrumentImport();

static void functImportAndReplaceInstrumentConfirm();

static void functImportCancel();
static void functImportLoFiApply();
static void functImportApply();
static void functImportStreamApply();
static void functMemoryModeOrToggle();
static void functImportPreview(uint8_t state);
static void functImportStart();
static void functImportEnd();
static void functImportEncoder(int16_t value);

static void functDelete(uint8_t state);

static void functLeft();
static void functRight();
static void functUp();
static void functDown();

static void functCopyPaste();

static void functConfirmKey();

static void functPreviewFile(uint8_t state);

static void functEncoder(int16_t value);

static void functSwitchModule(uint8_t button);

static void functConfirmRename();
static void functCancelRename();
static void functAutoNameRename();

static void functDeleteBackspace(uint8_t state);

static void functStopPatternYes();
static void functStopPatternNo();

static void functDeleteInstrumentConfirm();
static void functDeleteInstrumentDeny();
static void functDeleteUnusedInstrumentsConfirm();

static void functReplaceInstrumentConfirm();
static void functReplaceInstrumentDeny();
static void functSelectPreviewVolume(uint8_t state);

void cSampleImporter::update()
{
    uint8_t managerStatus = newFileManager.getStatus();

    if (managerStatus == fmDrawingSampleWaveformEnd)
    {
        refreshSpectrum = 1;
        refreshPoints = 1;

        ip->unblockAllInputs();

        importSampleSamplesCount = newFileManager.getImportingSamplesCount();

        // start ekranu importu
        calcImportFreeMem();
        calcPlayProgressValue();
        showImportScreen();
        setImportFuncts();
        functImportStart();

        newFileManager.clearStatus();
    }
    else if (managerStatus == fmImportSamplesEnd)
    {
        if (addNextFlag)
        {
            addNextFlag = 0;
            selectedSlot = (selectedSlot + addNextOffset >= kSampleInstrumentsCount)
                             ? kSampleInstrumentsCount - 1
                             : selectedSlot + addNextOffset;
        }

        cancelSelect(listInstruments);

        listInstrumentSlots();
        refreshInstrumentsList();

        handleMemoryBar();

        showDefaultScreen();

        refreshActionButtons();

        ip->unblockAllInputs();

        newFileManager.clearStatus();
    }
    else if (managerStatus == fmCopyingInstrumentsEnd)
    {
        listInstrumentSlots();
        refreshInstrumentsList();

        selectionActive[listInstruments] = 0;

        refreshActionButtons();

        handleMemoryBar();
        ip->unblockAllInputs();

        newFileManager.clearStatus();
    }
    else if (managerStatus == fmDeleteInstrumentsEnd)
    {
        newFileManager.clearStatus();

        if (!stepDelete || !stepDeleteUnusedInstruments())
        {
            listInstrumentSlots();
            refreshInstrumentsList();
            handleMemoryBar();

            refreshActionButtons();

            ip->unblockAllInputs();

            stepDelete = false;
        }
    }
    else if (managerStatus >= fmError)
    {
        ip->unblockAllInputs();

        newFileManager.clearStatus();
    }

    if (refreshProgressCalc && refreshPlayProgressValue > 10)
    {
        refreshPlayProgressValue = 0;

        calcPlayProgressValue();
        showImportPreviewValue();
        showImportStartPointValue();
        showImportEndPointValue();

        if (playProgressValue <= importPreviewEndPoint &&
            playProgressValue >= importPreviewStartPoint)
            refreshSpectrumProgress = 1;
    }
    if (refreshSpectrum)
    {
        display.refreshControl(spectrumControl[0]);
        display.refreshControl(spectrumControl[1]);
        refreshSpectrum = 0;
    }
    if (refreshSpectrumProgress)
    {
        display.setControlShow(progressCursor);
        display.setControlValue(progressCursor, playProgressInSpectrum);
        display.refreshControl(progressCursor);

        refreshSpectrumProgress = 0;
    }
    if (refreshPoints)
    {
        processPoints();
        display.refreshControl(SI->pointsControl);
        refreshPoints = 0;
    }

    if (importWithDelay &&
        refreshPlayProgressValue > 100) // opoznienie przetwarzania importu eliminujace laga
    {
        importWithDelay = false;
        importPartOfSample();
    }

    if (delayRefreshGUI && guiRefreshDelay > 300)
    {
        delayRefreshGUI = false;
        handleMemoryBar();
        refreshActionButtons();
        display.synchronizeRefresh();
    }
}

void cSampleImporter::bindExplorerScratch()
{
    uint8_t* cursor = externalRamScratchBuff + kSampleLoaderScratchBaseOffset;
    explorerNames = reinterpret_cast<char**>(cursor);
    cursor += kExplorerPtrsBytes;
    fileSelectionTab = cursor;
    cursor += kFileSelectionBytes;
    char* namesPool = reinterpret_cast<char*>(cursor);

    FileBrowserData& bd = browserData();

    if (!browserInitialized)
    {
        memset(&bd, 0, sizeof(bd));
        bd.currentPath[0] = '\0';
        browserInitialized = true;
    }

    bd.mode = kSamplesBrowser;
    bd.selectionEnabled = false;
    bd.selectionList = nullptr;
    bd.maxFileNameLen = kMaxFileNameLen;
    bd.maxBrowserListLen = kMaxExplorerEntries;
    bd.fileNamesBuffer = namesPool;
    bd.fileNamesBufferSize = static_cast<int>(kFileNamesPoolBytes);
    bd.defaultPath = "";
    bd.customExtension = "wav;pti";
    bd.packageMarkerFile = nullptr;
    bd.browserList = explorerNames;

    memset(fileSelectionTab, 0, kFileSelectionBytes);
}

void cSampleImporter::refreshExplorerList(bool preserveCursor)
{
    FileSystem* fs = newFileManager.getFileSystem();
    if (fs == nullptr)
    {
        locationExplorerCount = 0;
        selectedFile = 0;
        return;
    }

    FileBrowserData& bd = browserData();

    if (bd.currentPath[0] != '\0' && !fs->exists(bd.currentPath))
    {
        bd.currentPath[0] = '\0';
        selectedFile = 0;
        preserveCursor = false;
    }

    uint16_t prevSelected = selectedFile;
    bd.browserListPosition = preserveCursor ? prevSelected : 0;
    fileBrowser.start(fs, &bd);

    locationExplorerCount = static_cast<uint16_t>(bd.browserListLength);
    if (locationExplorerCount == 0)
    {
        selectedFile = 0;
    }
    else if (preserveCursor)
    {
        selectedFile =
          static_cast<uint16_t>(clamp<int>(prevSelected, 0, locationExplorerCount - 1));
    }
    else
    {
        selectedFile =
          static_cast<uint16_t>(clamp<int>(bd.browserListPosition, 0, locationExplorerCount - 1));
    }
    bd.browserListPosition = selectedFile;

    dirGeneration++;
    memUsageCacheFileIdx = 0xFFFF;
}

void cSampleImporter::start(uint32_t options)
{
    moduleRefresh = 1;

    if (mtProject.values.lastUsedInstrument >= kSampleInstrumentsCount)
    {
        // mtProject.values.lastUsedInstrument = 0;
        selectedSlot = 0;
    }
    else
    {
        selectedSlot = mtProject.values.lastUsedInstrument;
    }

    // focus na wybranym insturmencie
    if (options & 0xff)
    {
        selectedFile = 0; // slabe takie ustawianie tu ale przy imporcie zaznaczenia zabezpiecza
                          // przed zlym zaznaczeniem powodujacym zawiech
        selectedPlace = 1;
        selectedSlot = (options & 0xff) - 1;

        if (selectedSlot >= kSampleInstrumentsCount)
            selectedSlot = 0;

        mtProject.values.lastUsedInstrument = selectedSlot;
    }

    interfaceGlobals.refreshFileExplorer = false;
    bindExplorerScratch();
    refreshExplorerList(true);

    setSelect();
    showFilesTree();
    handleMemoryBar();

    listInstrumentSlots();
    showInstrumentsList();

    // ustawienie funkcji
    ip->setButtonObj(interfaceButtonParams, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonPerformance, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonFile, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonConfig, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonMaster, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonSamplePlay, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonSampleEdit, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonSampleRec, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonSampleLoad, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonSong, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonPattern, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonGame, buttonPress, functSwitchModule);

    ip->setButtonObj(interfaceButtonMiniMenu, functMenu);

    showDefaultScreen();
    setDefaultScreenFunct();

    cancelSelect(listFiles);
    cancelSelect(listInstruments);

    updateSelection();
    resetInstrSel();
    setSelect();
}

void cSampleImporter::stop()
{

    mtPopups.hideInfoPopup();

    stopPlayingAll();

    explorerNames = nullptr;
    fileSelectionTab = nullptr;
    explorerList.data = nullptr;
    explorerList.selectTab = nullptr;

    moduleRefresh = 0;
}

void cSampleImporter::setDefaultScreenFunct()
{
    // funkcje
    ip->setPotObj(interfacePot0, functEncoder);

    ip->clearButtonsRange(interfaceButton0, interfaceButton7);

    ip->setButtonObj(interfaceButtonPlay, buttonPress, functPlayAction);

    ip->setButtonObj(interfaceButtonLeft, buttonPress, functLeft);
    ip->setButtonObj(interfaceButtonRight, buttonPress, functRight);
    ip->setButtonObj(interfaceButtonUp, buttonPress, functUp);
    ip->setButtonObj(interfaceButtonDown, buttonPress, functDown);

    ip->setButtonObj(interfaceButtonDelete, functDelete);

    ip->setButtonObj(interfaceButtonShift, functShift);

    ip->setButtonObj(interfaceButtonInsert, buttonPress, functEnter);

    ip->setButtonObj(interfaceButtonCopy, buttonPress, functCopyPaste);
    //	ip->setButtonObj(interfaceButtonPaste, buttonPress, functPaste);

    // ip->setButtonObj(interfaceButton0, buttonPress, functChangeFolder);
    // ip->setButtonObj(interfaceButton1, buttonPress, functChangeFolder);

    ip->setButtonObj(interfaceButton0, buttonPress, functEnter);
    ip->setButtonObj(interfaceButton1, buttonPress, functInstrumentAddNext); // 3
    commonPreviewButton = interfaceButton2;
    ip->setButtonObj(commonPreviewButton, functPreviewFile);      // 4
    ip->setButtonObj(interfaceButton3, buttonPress, functRename); // 2
    ip->setButtonObj(interfaceButton4, buttonPress, functInstrumentImport);
    ip->setButtonObj(interfaceButton5, buttonPress, functDeleteUnused);
    ip->setButtonObj(interfaceButton6, functSelectPreviewVolume);
    ip->setButtonObj(interfaceButton7, buttonPress, functMemoryModeOrToggle);

    // ip->setButtonObj(interfaceButton4, buttonPress, functChangeInstrument);
    // ip->setButtonObj(interfaceButton5, buttonPress, functInstrumentDelete);

    // ip->setButtonObj(interfaceButton6, buttonPress, functChangeInstrument);
    // ip->setButtonObj(interfaceButton7, buttonPress, functChangeInstrument);

    ip->setButtonObj(interfaceButtonMiniMiddle, functMiniMiddle);

    ip->setPadsGlobal(functPads);
}

//==============================================================================================================

static void instrumentAdd(bool addNext)
{
    if (!SI->isFileRow(SI->selectedFile))
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    uint16_t fileSelStart = static_cast<uint16_t>(SI->getSelectionStart(listFiles));
    uint16_t fileSelEnd = static_cast<uint16_t>(SI->getSelectionEnd(listFiles));
    uint16_t replaceStart = static_cast<uint16_t>(SI->getSelectionStart(listInstruments));
    uint16_t replaceEnd = replaceStart + (fileSelEnd - fileSelStart);

    if (replaceEnd >= kSampleInstrumentsCount)
    {
        mtPopups.show(0, "Too many samples selected");
        return;
    }

    uint8_t instrToReplaceCount = 0;
    for (uint8_t i = replaceStart; i <= replaceEnd; i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            instrToReplaceCount++;
        }
    }

    if (instrToReplaceCount > 0)
    {
        SI->replaceSource = 0;
        if (instrToReplaceCount > 1)
            SI->firstLineReplaceInfoPopup =
              SI->firstLineReplacePopupOptions
                [cSampleImporter::moreThanOneInstrumentInfoPupupFirstLineText];
        else
            SI->firstLineReplaceInfoPopup =
              SI->firstLineReplacePopupOptions
                [cSampleImporter::oneInstrumentInfoPupupFirstLineText];
        SI->setReplaceInstrumentHandlerFunctions();
        SI->showInfoPopupReplaceInstrument();
        SI->addNextOperationWantReplaceInstrument = addNext;
    }
    else
    {
        if (SI->isFileRow(SI->selectedFile))
        {
            SI->sampleType = mtSampleTypeWaveFile;
            SI->addNextFlag = addNext;
            SI->importSamples();
        }
    }
}

static void functInstrumentAdd()
{
    instrumentAdd(false);
}

static void functInstrumentAddNext()
{
    instrumentAdd(true);
}

static void functDelete(uint8_t state)
{
    if (SI->keyboardManager.getState())
    {
        functDeleteBackspace(state);
    }
    else if (SI->selectedPlace == 2 && state == buttonPress)
    {
        SI->setDefaultPreviewVolume();
    }
    else
    {
        if (state == buttonPress)
        {
            functInstrumentDelete();
        }
    }
}

static void functInstrumentDelete()
{
    if (SI->selectedPlace != 1)
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    uint8_t deleteStart = SI->getSelectionStart(listInstruments);
    uint8_t deleteEnd = SI->getSelectionEnd(listInstruments);

    if (deleteStart >= kSampleInstrumentsCount || deleteEnd >= kSampleInstrumentsCount ||
        deleteEnd < deleteStart)
    {
        return;
    }

    uint8_t instrToDeleteCount = 0;
    for (uint8_t i = deleteStart; i <= deleteEnd; i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            instrToDeleteCount++;
        }
    }

    if (instrToDeleteCount > 0)
    {
        if (instrToDeleteCount > 1)
            SI->firstLineDeleteInfoPopup =
              SI->firstLineDeletePopupOptions
                [cSampleImporter::moreThanOneInstrumentInfoPupupFirstLineText];
        else
            SI->firstLineDeleteInfoPopup =
              SI->firstLineDeletePopupOptions[cSampleImporter::oneInstrumentInfoPupupFirstLineText];
        SI->setDeleteInstrumentHandlerFunctions();
        SI->showInfoPopupDeleteInstrument();
    }
}

//==============================================================================================================
//=======================================           IMPORT
//==========================================
//==============================================================================================================
void cSampleImporter::processPoints()
{
    points.pointsType = 0;

    // if(importStartPoint >= zoom.zoomStart && importStartPoint <= zoom.zoomEnd)
    //{
    points.startPoint = (importStartPoint * 600) / MAX_16BIT;
    //}
    // else points.startPoint = -1;

    // if(importEndPoint >= zoom.zoomStart && importEndPoint <= zoom.zoomEnd)
    //{
    points.endPoint = (importEndPoint * 600) / MAX_16BIT;
    //}
    // else points.endPoint = -1;
}

static void functInstrumentImport()
{
    if (!SI->isFileRow(SI->selectedFile))
    {
        return;
    }
    if (SI->getSelectionEnd(listFiles) - SI->getSelectionStart(listFiles) > 0)
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    if (hasFileExtension(SI->explorerRowName(SI->selectedFile), "pti"))
    {
        return;
    }

    uint8_t instrToReplace = SI->selectedSlot;

    if (instrToReplace < kSampleInstrumentsCount && mtProject.instrument[instrToReplace].isActive)
    {
        SI->replaceSource = 1;
        SI->firstLineReplaceInfoPopup =
          SI->firstLineReplacePopupOptions[cSampleImporter::oneInstrumentInfoPupupFirstLineText];
        SI->setReplaceInstrumentHandlerFunctions();
        SI->showInfoPopupReplaceInstrument();

        return;
    }

    functImportAndReplaceInstrumentConfirm();
}

static void functImportAndReplaceInstrumentConfirm()
{
    SI->clearInfoPopupHandlerFunctions();
    mtPopups.hideInfoPopup();

    SI->lowerData.clear();
    SI->upperData.clear();

    SI->lowerData.push_back(SI->spectrum[0].lowerData);
    SI->upperData.push_back(SI->spectrum[0].upperData);

#ifdef TRACKER_MINI
    SI->lowerData.push_back(SI->spectrum[1].lowerData);
    SI->upperData.push_back(SI->spectrum[1].upperData);
#endif

    char filePath[PATCH_SIZE];
    if (!SI->buildEntryPath(
          static_cast<uint16_t>(SI->getSelectionStart(listFiles)), filePath, sizeof(filePath)))
    {
        return;
    }

    bool result = newFileManager.drawSampleWaveform(filePath, SI->lowerData, SI->upperData);

    if (result)
    {
        SI->ip->blockAllInputs();
    }
}

void cSampleImporter::setImportFuncts()
{
    ip->setButtonObj(interfaceButton0, functImportPreview);
    ip->setButtonObj(interfaceButton1, buttonPress, functImportStart);
    ip->setButtonObj(interfaceButton2, buttonPress, functImportEnd);

    ip->setButtonObj(interfaceButton4, buttonPress, functImportStreamApply);
    ip->setButtonObj(interfaceButton5, buttonPress, functImportCancel);
    ip->setButtonObj(interfaceButton6, buttonPress, functImportLoFiApply);
    ip->setButtonObj(interfaceButton7, buttonPress, functImportApply);

    ip->setButtonObj(interfaceButtonMiniMiddle, functImportPreview);

    ip->clearButton(interfaceButton3);

    // ip->clearButton(interfaceButtonPlay);
    ip->clearButton(interfaceButtonRec);
    ip->clearButton(interfaceButtonInsert);
    ip->clearButton(interfaceButtonCopy);
    ip->clearButton(interfaceButtonShift);
    ip->clearButton(interfaceButtonDelete);

    ip->clearButton(interfaceButtonUp);
    ip->clearButton(interfaceButtonLeft);
    ip->clearButton(interfaceButtonDown);
    ip->clearButton(interfaceButtonRight);

    ip->setPotObj(interfacePot0, functImportEncoder);
}

static void functImportCancel()
{
    SI->stopPreviewRefresh();

    SI->showFileList();

    SI->listInstrumentSlots();
    SI->showInstrumentsList();

    SI->handleMemoryBar();

    SI->activateLabelsBorder();

    SI->showDefaultScreen();
    SI->setDefaultScreenFunct();
}

static void functImportLoFiApply()
{
    if (!SI->calcImportIsEnoughMemoryLoFi())
    {
        return;
    }

    functImportCancel();

    SI->ip->blockAllInputs();

    SI->importPartOfSampleWithDelay();

    SI->importIsLoFi = 1;
    SI->importForceStream = 0;
}

static void functImportApply()
{
    if (!SI->calcImportIsEnoughMemoryNormal())
    {
        return;
    }

    functImportCancel();

    SI->ip->blockAllInputs();

    SI->importPartOfSampleWithDelay();

    SI->importIsLoFi = 0;
    SI->importForceStream = 0;
}

static void functImportStreamApply()
{
    if (!SI->calcImportIsEnoughMemoryStream())
    {
        return;
    }

    functImportCancel();

    SI->ip->blockAllInputs();

    SI->importPartOfSampleWithDelay();

    SI->importIsLoFi = 0;
    SI->importForceStream = 1;
}

void cSampleImporter::importPartOfSample()
{
    uint16_t selStart = static_cast<uint16_t>(getSelectionStart(listFiles));

    FileManagerOperation::SampleLoadMode loadMode =
      importForceStream ? FileManagerOperation::SampleLoadMode::kStream
                        : static_cast<FileManagerOperation::SampleLoadMode>(sampleLoadMode);

    bool result = newFileManager.importSamplesToProject(browserData().currentPath,
                                                        explorerNames,
                                                        selStart,
                                                        selStart,
                                                        selectedSlot,
                                                        importStartPoint,
                                                        importEndPoint,
                                                        importIsLoFi == 1,
                                                        loadMode);

    if (result)
    {
        SI->ip->blockAllInputs();
    }
    else
    {
        SI->ip->unblockAllInputs();
    }
}

// opoznienie przetwarzania importu eliminujace laga
void cSampleImporter::importPartOfSampleWithDelay()
{
    // wykozytanie istniejacego obiektu elapsedMillis
    refreshPlayProgressValue = 0;
    importWithDelay = true;
}

static void functImportPreview(uint8_t state)
{
    static uint8_t lastState = buttonRelease;

    if (state == lastState)
    {
        return;
    }

    lastState = state;
    // Hold is set to button function with Press state . We have to handle it by rejecting
    // repetitive states if we don't want hold.

    if (state == 0)
    {
        SI->stopPreviewRefresh();
        SI->stopPlaying(0, 0, 0);
    }
    else if (state == 1)
    {
        SI->startPreviewRefresh();
        SI->playSelectedSdFile(SI->importStartPoint, SI->importEndPoint);
    }
}

static void functImportStart()
{
    SI->selectedImportPlace = 1;
    SI->points.selected = 1;
    SI->refreshPoints = 1;
}

static void functImportEnd()
{
    SI->selectedImportPlace = 2;
    SI->points.selected = 8;
    SI->refreshPoints = 1;
}

static void functImportEncoder(int16_t value)
{
    switch (SI->selectedImportPlace)
    {
        case 0: break;
        case 1: SI->modImportStartPoint(value); break;
        case 2: SI->modImportEndPoint(value); break;
    }
}

void cSampleImporter::modImportStartPoint(int16_t value)
{
    // obliczenie kroku przesuniecia w zaleznosci od ilosci widzianych probek na wyswietlaczu
    uint16_t move_step = MAX_16BIT / 600;
    value = value * move_step;

    if (SI->importStartPoint + value < SAMPLE_POINT_POS_MIN)
        SI->importStartPoint = 0;
    else if (SI->importStartPoint + value > SAMPLE_POINT_POS_MAX)
        SI->importStartPoint = SAMPLE_POINT_POS_MAX;
    else
        SI->importStartPoint += value;

    if (SI->importStartPoint >= SI->importEndPoint)
    {
        SI->importStartPoint = SI->importEndPoint - 2;
    }

    SI->refreshPoints = 1;
    showImportApplyButtonStyle();
    SI->showImportStartPointValue();
}

void cSampleImporter::modImportEndPoint(int16_t value)
{
    uint16_t move_step = MAX_16BIT / 600;
    value = value * move_step;

    if (SI->importEndPoint + value < SAMPLE_POINT_POS_MIN)
        SI->importEndPoint = 0;
    else if (SI->importEndPoint + value > SAMPLE_POINT_POS_MAX)
        SI->importEndPoint = SAMPLE_POINT_POS_MAX;
    else
        SI->importEndPoint += value;

    if (SI->importEndPoint <= SI->importStartPoint)
    {
        SI->importEndPoint = SI->importStartPoint + 2;
    }

    SI->refreshPoints = 1;
    showImportApplyButtonStyle();
    SI->showImportEndPointValue();
}

void cSampleImporter::calcPlayProgressValue()
{
    float recTimeValue = importSampleSamplesCount / 44100.0;
    float actualPreviewTimeValue = playProgresValueTim / 1000.0;
    float startPointTimeValue = (recTimeValue * importPreviewStartPoint) / MAX_16BIT;

    if (actualPreviewTimeValue > recTimeValue)
        actualPreviewTimeValue = 0;

    playProgressValue = ((startPointTimeValue + actualPreviewTimeValue) / recTimeValue) * MAX_16BIT;

    playProgressInSpectrum = (600 * playProgressValue) / MAX_16BIT;
}

void cSampleImporter::startPreviewRefresh()
{
    importPreviewStartPoint = importStartPoint;
    importPreviewEndPoint = importEndPoint;

    refreshProgressCalc = 1;
    playProgresValueTim = 0;
    display.setClearRefreshFlag(progressCursor);
}

void cSampleImporter::stopPreviewRefresh()
{
    refreshProgressCalc = 0;
    hideImportPreview();
}

void cSampleImporter::calcImportFreeMem()
{
    importMemoryFree = 0;

    if (mtProject.instrument[selectedSlot].isActive)
    {
        importMemoryFree = newFileManager.getSampleMemorySize(selectedSlot, selectedSlot);
    }

    if (mtProject.max_memory > mtProject.used_memory)
    {
        importMemoryFree += mtProject.max_memory - mtProject.used_memory;
    }
}

bool cSampleImporter::calcImportIsEnoughMemoryNormal()
{
    constexpr uint32_t kSafetyMarginBytes = 10000;
    if (importMemoryFree <= kSafetyMarginBytes)
    {
        return false;
    }

    float sampleStartPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importStartPoint;
    float sampleEndPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importEndPoint;
    bool isStereo = (lowerData.size() >= 2 &&
                     newFileManager.getSampleMode() == FileManagerOperation::kLeftAndRight);
    uint32_t bytesPerFrame = isStereo ? 4u : 2u;

    return ((sampleEndPoint - sampleStartPoint) * bytesPerFrame) <
           (float)(importMemoryFree - kSafetyMarginBytes); // 10000B mniej dla bezpieczenstwa
}

bool cSampleImporter::calcImportIsEnoughMemoryLoFi()
{
    constexpr uint32_t kSafetyMarginBytes = 10000;
    if (importMemoryFree <= kSafetyMarginBytes)
    {
        return false;
    }

    float sampleStartPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importStartPoint;
    float sampleEndPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importEndPoint;
    bool isStereo = (lowerData.size() >= 2 &&
                     newFileManager.getSampleMode() == FileManagerOperation::kLeftAndRight);
    uint32_t bytesPerSourceFrame = isStereo ? 2u : 1u;

    return ((sampleEndPoint - sampleStartPoint) * bytesPerSourceFrame) <
           (float)(importMemoryFree - kSafetyMarginBytes); // 10000B mniej dla bezpieczenstwa
}

bool cSampleImporter::calcImportIsEnoughMemoryStream()
{
    float sampleStartPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importStartPoint;
    float sampleEndPoint = ((float)importSampleSamplesCount / MAX_16BIT) * importEndPoint;
    float frames = sampleEndPoint - sampleStartPoint;
    if (frames <= (float)kStreamPreCacheFrames)
    {
        return false;
    }
    bool isStereo = (lowerData.size() >= 2 &&
                     newFileManager.getSampleMode() == FileManagerOperation::kLeftAndRight);
    uint32_t preCacheBytes = kStreamPreCacheFrames * (isStereo ? 4u : 2u);
    return (preCacheBytes + 10000u) < importMemoryFree;
}
//==============================================================================================================
//==============================================================================================================
//==============================================================================================================

static void functEncoder(int16_t value)
{
    if (SI->keyboardManager.getState())
    {
#ifdef TRACKER_MINI
        SI->keyboardManager.confirmKey();
#endif
        return;
    }

    switch (SI->selectedPlace)
    {
        case 0: SI->changeFileSelection(interfaceGlobals.invertValForList ? -value : value); break;
        case 1:
            SI->changeInstrumentSelection(interfaceGlobals.invertValForList ? -value : value);
            break;
        case 2: SI->changePreviewVolume(value); break;
        default: break;
    }
}

static void functEnter()
{
    switch (SI->selectedPlace)
    {
        case 0: SI->BrowseOrAdd(); break;
        case 1: SI->BrowseOrAdd(); break;
    }
}

static void functRename()
{
    if (SI->selectedPlace != 1)
    {
        return;
    }
    if (mtProject.instrument[SI->selectedSlot].isActive != 1)
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    SI->keyboardManager.fillName(mtProject.instrument[SI->selectedSlot].sample.file_name);
    SI->keyboardManager.activateKeyboard(SAMPLE_NAME_SIZE);

    SI->ip->clearButtonsRange(interfaceButton0, interfaceButton7);

    SI->ip->setButtonObj(interfaceButtonInsert, buttonPress, functConfirmKey);
    SI->ip->setButtonObj(interfaceButton0, buttonPress, functConfirmKey);
    SI->ip->setButtonObj(interfaceButton1, buttonPress, functAutoNameRename);
    SI->ip->setButtonObj(interfaceButton6, buttonPress, functCancelRename);
    SI->ip->setButtonObj(interfaceButton7, buttonPress, functConfirmRename);

    SI->showRenameKeyboard();
}

static void functConfirmRename()
{
    char* const localName = SI->keyboardManager.getName();
    uint8_t length = strlen(localName);
    if (length >= 1)
    {
        uint8_t allow = 0;

        for (uint8_t i = 0; i < length; i++)
        {
            // sprawdza czy zawiera jakikolwiek logiczny znak(nie spacje)
            if (localName[i] != ' ')
            {
                allow = 1;
                break;
            }
        }

        if (allow)
        {
            strncpy(
              mtProject.instrument[SI->selectedSlot].sample.file_name, localName, SAMPLE_NAME_SIZE);

            SI->showFileList();

            SI->listInstrumentSlots();
            SI->showInstrumentsList();

            SI->handleMemoryBar();

            SI->activateLabelsBorder();

            SI->setDefaultScreenFunct();
            SI->showDefaultScreen();

            // SI->displayDelete(SI->selectedPlace);

            //	fileManager.setInstrumentChangeFlag(mtProject.values.lastUsedInstrument);
            newFileManager.setInstrumentStructChanged(SI->selectedSlot);

            SI->keyboardManager.deactivateKeyboard();
        }
    }
}

static void functCancelRename()
{
    SI->showFileList();

    SI->listInstrumentSlots();
    SI->showInstrumentsList();

    SI->handleMemoryBar();

    SI->activateLabelsBorder();
    SI->keyboardManager.deactivateKeyboard();

    SI->setDefaultScreenFunct();
    SI->showDefaultScreen();

    // SI->displayDelete(SI->selectedPlace);
}

static void functDeleteUnused()
{
    if (SI->selectedPlace != 1)
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    SI->firstLineDeleteInfoPopup = SI->firstLineDeleteUnusedPopupOptions;
    SI->setDeleteUnusedInstrumentsHandlerFunctions();
    SI->showInfoPopupDeleteInstrument();
}

static void functAutoNameRename()
{
    SI->keyboardManager.setRandomName();
}

static void functCopyPaste()
{
    if (SI->keyboardManager.getState())
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    if (SI->buttons->isButtonPressed(interfaceButtonShift))
    {
        SI->pasteInstruments();
    }
    else
    {
        SI->copyInstruments();
    }
}

void cSampleImporter::copyInstruments()
{
    if (SI->selectedPlace == 1)
    {
        SI->instrCopyStart = SI->getSelectionStart(listInstruments);
        SI->copyElementsCount =
          SI->selectionLength[listInstruments] > 0 ? SI->selectionLength[listInstruments] : 1;
    }
}

void cSampleImporter::pasteInstruments()
{
    if (!copyElementsCount || instrCopyStart == selectedSlot)
    {
        return;
    }

    uint8_t willFit = 0;
    uint8_t selectOverMax = 0;

    uint8_t instrActiveInSel = SI->getActiveInstrInSelection();

    SI->copyElement = 0;

    if (!instrActiveInSel)
        return;

    while (SI->selectedSlot + SI->copyElementsCount > 48)
    {
        SI->copyElementsCount--;
        selectOverMax++;
    }

    for (int i = (SI->copyElementsCount - selectOverMax); i > 0; i--)
    {
        willFit = SI->willCopyInstrFit(i);

        if (willFit)
        {
            break;
        }
        else
        {
            SI->copyElementsCount--;
            instrActiveInSel--;
            // TODO: popout ze kopiowanie zostalo uciete
        }
    }

    if (willFit)
    {
        if (newFileManager.copyInstrumentsInWorkspace(
              instrCopyStart, copyElementsCount, selectedSlot))
        {
            SI->ip->blockAllInputs();
        }
    }
}

static void functShift(uint8_t state)
{
    if (SI->keyboardManager.getState() == 1)
    {
        if (state == 1)
        {
            functConfirmKey();
        }
        return;
    }

    // select
    if (state == buttonPress)
    {
        // cancelAnotherSelect();

        SI->selectionActive[SI->selectedPlace] = 1;
        SI->showAddOrEnter(true);

        //		if(SI->currSelectPlace != SI->selectedPlace)
        //		{
        //			if(SI->selectedPlace == 1)
        //			{
        //				SI->cancelSelect(listFiles);
        //			}
        //			else
        //			{
        //				SI->cancelSelect(listInstruments);
        //			}
        //
        //			SI->currSelectPlace = SI->selectedPlace;
        //			SI->selectionLength[SI->selectedPlace] = 1;
        //		}

        //		if(SI->selectedPlace == 0)
        //		{
        //			if(SI->explorerNames != nullptr && *SI->explorerNames[SI->selectedFile] != '/')
        //			{
        //				SI->selectionTab[SI->selectedPlace][SI->selectedFile] = 1;
        //			}
        //		}
        //		else
        //		{
        //			SI->selectionActive[SI->selectedPlace] = 1;
        //			SI->selectionTab[SI->selectedPlace][SI->selectedSlot] = 1;
        //		}

        //		SI->updateSelection();
    }
    else if (state == buttonRelease)
    {
        SI->selectionActive[SI->selectedPlace] = 0;
        SI->showAddOrEnter(false);
    }
}

static void functLeft()
{
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.makeMove('a');
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    if (SI->selectedPlace == 1)
    {
        SI->selectedPlace = 0;
        SI->handleMemoryBar();
        SI->resetInstrSel();

        // clear instrument list selection
        memset(SI->instrumentSelectionTab, 0, sizeof(SI->instrumentSelectionTab));
        SI->selectionLength[listInstruments] = 0;
    }
    else if (SI->selectedPlace == 0)
    {
        SI->rewindListToBeggining();
        SI->cancelSelect(listFiles);
        SI->handleMemoryBar();
    }
    else if (SI->selectedPlace == 2)
    {
        SI->selectedPlace = 1;
    }

    SI->refreshActionButtons();
    SI->activateLabelsBorder();
}

static void functRight()
{
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.makeMove('d');
        return;
    }

    if (SI->selectedPlace == 2)
    {
        return;
    }

    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

    if (SI->selectedPlace == 0)
    {
        SI->selectedPlace = 1;
        //        memset(&SI->selectionTab[listFiles][0], 0, SI->maxListLength);
        //        SI->selectionLength[listFiles] = 0;
    }
    else if (SI->selectedPlace == 1)
    {
        SI->selectedPlace = 2;
        SI->selectedPlaceBeforePreviewVolume = 1;
    }

    SI->refreshActionButtons();
    SI->activateLabelsBorder();
}

static void functUp()
{
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.makeMove('w');
        return;
    }

    switch (SI->selectedPlace)
    {
        case 0: SI->changeFileSelection(-1); break;
        case 1: SI->changeInstrumentSelection(-1); break;
        case 2: SI->changePreviewVolume(1); break;
        default: SI->stopPlayingAll();
    }
}

static void functDown()
{
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.makeMove('s');
        return;
    }

    switch (SI->selectedPlace)
    {
        case 0: SI->changeFileSelection(1); break;
        case 1: SI->changeInstrumentSelection(1); break;
        case 2: SI->changePreviewVolume(-1); break;
        default: SI->stopPlayingAll();
    }
}

static void functPlayAction()
{
    if (sequencer.getSeqState() == Sequencer::SEQ_STATE_STOP)
    {
        if (SI->buttons->isButtonPressed(interfaceButtonShift))
        {
            sequencer.playSong();
        }
        else
        {
            sequencer.playPattern();
        }
    }
    else
    {
        sequencer.stop();
    }
}

static void functSwitchModule(uint8_t button)
{
    SI->eventFunct(eventSwitchModule, SI, &button, 0);
}

//======================================================================================================================
/*uint8_t cSampleImporter::changeFolderSelection(int16_t value)
{
    if(selectedFolder+value < 0) selectedFolder = 0;
    else if(selectedFolder+value > locationFolderCount-1) selectedFolder = locationFolderCount-1;
    else  selectedFolder += value;

    AddEnterOrRename();

    display.setControlValue(folderListControl, selectedFolder);
    display.refreshControl(folderListControl);

    return 1;
}*/

uint8_t cSampleImporter::changeFileSelection(int16_t value)
{
    // An empty list has no entry to move to; the clamp below would wrap around.
    if (locationExplorerCount == 0 || fileSelectionTab == nullptr)
    {
        return 1;
    }

    value = clamp<int>(value, -5, 5);

    if (selectionActive[selectedPlace])
    {
        if (fileSelectionTab[selectedFile] != 1 && checkIfValidSelection(selectedFile))
        {
            fileSelectionTab[selectedFile] = 1;
            selectionLength[listFiles]++;
        }
        selectedFile = handleSelecting(selectedFile, locationExplorerCount, value, 1);
        updateSelection();
        showAddOrEnter(buttons->isButtonPressed(interfaceButtonShift));
    }
    else
    {
        selectedFile =
          static_cast<uint16_t>(clamp<int>(selectedFile + value, 0, locationExplorerCount - 1));
        memset(fileSelectionTab, 0, locationExplorerCount);
        SI->selectionLength[listFiles] = 0;
    }

    browserData().browserListPosition = selectedFile;
    display.setControlValue(explorerListControl, selectedFile);
    display.refreshControl(explorerListControl);

    refreshGuiAfterDelay();

    if (SI->buttons->isButtonPressed(commonPreviewButton))
    {
        SI->playSelectedSdFile(0, MAX_16BIT);
    }

    return 1;
}

uint8_t cSampleImporter::changeInstrumentSelection(int16_t value)
{
    value = clamp<int>(value, -5, 5);

    if (selectionActive[selectedPlace])
    {
        if (instrumentSelectionTab[selectedSlot] != 1)
        {
            instrumentSelectionTab[selectedSlot] = 1;
            selectionLength[listInstruments]++;
        }
        selectedSlot = static_cast<uint8_t>(
          handleSelecting(selectedSlot, kSampleInstrumentsCount, value, 0));
    }
    else
    {
        selectedSlot =
          static_cast<uint8_t>(clamp<int>(selectedSlot + value, 0, kSampleInstrumentsCount - 1));
        memset(instrumentSelectionTab, 0, sizeof(instrumentSelectionTab));
        selectionLength[listInstruments] = 0;
    }

    mtProject.values.lastUsedInstrument = selectedSlot;

    display.setControlValue(instrumentListControl, selectedSlot);
    display.refreshControl(instrumentListControl);

    refreshGuiAfterDelay();

    if (SI->buttons->isButtonPressed(commonPreviewButton))
    {
        SI->playSampleFromBank(INTERFACE_BUTTON_PREVIEW, buttonPress, -1);
    }

    return 1;
}

void cSampleImporter::changePreviewVolume(int16_t value)
{
    mtConfig.general.previewVolume = clamp((int)mtConfig.general.previewVolume + value,
                                           (int)PREVIEW_VOLUME_MIN,
                                           (int)PREVIEW_VOLUME_MAX);
    engine.setPreviewVolume(mtConfig.general.previewVolume);
    saveConfig();
    showPreviewVolume();
}

void cSampleImporter::setDefaultPreviewVolume()
{
    mtConfig.general.previewVolume = PREVIEW_VOLUME_DEFAULT;
    engine.setPreviewVolume(mtConfig.general.previewVolume);
    saveConfig();
    showPreviewVolume();
}

void cSampleImporter::refreshGuiAfterDelay()
{
    delayRefreshGUI = true;
    guiRefreshDelay = 0;
}

//======================================================================================================================

void cSampleImporter::refreshActionButtons()
{
    showAddOrEnter(buttons->isButtonPressed(interfaceButtonShift));

    renameColorControl();
    addNextColorControl();
    previewColorControl();
    importColorControl();
    deleteUnusedColorControl();
    updateMemoryButtonLabel();
}

void cSampleImporter::BrowseOrAdd()
{
    if (isFolderRow(selectedFile))
    {
        if (selectedPlace == 0)
        {
            SI->playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

            const char* rowName = explorerRowName(selectedFile);
            if (rowName != nullptr && strcmp(rowName, "/..") != 0)
            {
                size_t curLen = strlen(browserData().currentPath);
                size_t addLen = strlen(rowName); // includes leading '/'
                if (curLen + addLen >= kMaxFilePathLen)
                {
                    return;
                }
            }

            browserData().browserListPosition = selectedFile;
            fileBrowser.browse();

            locationExplorerCount = static_cast<uint16_t>(browserData().browserListLength);
            selectedFile = (locationExplorerCount > 0)
                             ? static_cast<uint16_t>(clamp<int>(
                                 browserData().browserListPosition, 0, locationExplorerCount - 1))
                             : 0;
            browserData().browserListPosition = selectedFile;
            dirGeneration++;
            memUsageCacheFileIdx = 0xFFFF;

            cancelSelect(listFiles);
            setSelect();
            showFilesTree();
            handleMemoryBar();
            refreshActionButtons();
        }
    }
    else if (isFileRow(selectedFile))
    {
        if (SI->buttons->isButtonPressed(interfaceButtonShift) &&
            SI->selectionLength[listFiles] == 0)
        {
            auto firstEmptyInstrumentSlot = SI->getFirstEmptyInstrumentSlot();

            if (!firstEmptyInstrumentSlot)
            {
                mtPopups.show(0, "No empty instrument slots");
                return;
            }

            SI->cancelSelect(listInstruments);
            SI->selectedSlot = *firstEmptyInstrumentSlot;
            mtProject.values.lastUsedInstrument = SI->selectedSlot;
            SI->refreshInstrumentsList();
            SI->handleMemoryBar();
        }

        functInstrumentAdd();
    }
}

void cSampleImporter::importSamples()
{
    if (!fullMemoryFlag)
    {
        uint16_t selStart = static_cast<uint16_t>(getSelectionStart(listFiles));
        uint16_t selEnd = static_cast<uint16_t>(getSelectionEnd(listFiles));

        bool result = newFileManager.importSamplesToProject(
          browserData().currentPath,
          explorerNames,
          selStart,
          selEnd,
          selectedSlot,
          0,
          MAX_16BIT,
          false,
          static_cast<FileManagerOperation::SampleLoadMode>(sampleLoadMode));
        addNextOffset = static_cast<uint8_t>((selEnd - selStart) + 1);

        if (result)
        {
            SI->ip->blockAllInputsExcept(interfaceButtonShift);
        }
    }
    else
    {
        mtPopups.show(0, "Not enough sample memory");
    }
}

//==============================================================================================

void cSampleImporter::listInstrumentSlots()
{
    for (uint8_t i = 0; i < kSampleInstrumentsCount; i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            if (mtProject.sampleMemory[i].isStreamed)
            {
                snprintf(&interfaceGlobals.intrumentsNames[i][0],
                         sizeof(interfaceGlobals.intrumentsNames[i]),
                         "%d.[S] %s",
                         i + 1,
                         mtProject.instrument[i].sample.file_name);
            }
            else
            {
                snprintf(&interfaceGlobals.intrumentsNames[i][0],
                         sizeof(interfaceGlobals.intrumentsNames[i]),
                         "%d.%s",
                         i + 1,
                         mtProject.instrument[i].sample.file_name);
            }
        }
        else
        {
            snprintf(&interfaceGlobals.intrumentsNames[i][0],
                     sizeof(interfaceGlobals.intrumentsNames[i]),
                     "%d.",
                     i + 1);
        }

        interfaceGlobals.ptrIntrumentsNames[i] = &interfaceGlobals.intrumentsNames[i][0];
    }
}

std::optional<uint8_t> cSampleImporter::getFirstEmptyInstrumentSlot()
{
    for (uint8_t i = 0; i < kSampleInstrumentsCount; i++)
    {
        if (mtProject.instrument[i].isActive == 0)
        {
            return i;
        }
    }

    return std::nullopt;
}

void cSampleImporter::handleMemoryBar()
{

    if (checkIfValidSelection(selectedFile))
    {
        calculateFileMemUsage();
    }
    else
    {
        currentSelectMemorySize = 0;
        fullMemoryFlag = 0;
    }

    calculateMemUsage();
    showMemoryUsage();
}

void cSampleImporter::calculateFileMemUsage()
{
    uint32_t tempSelectMemorySize = 0;
    uint32_t tempInstrumentMemorySize = 0;
    uint8_t tempSelectionLength;

    auto estimateFileRamUsage = [this](uint32_t rawBytes, bool isStereo) -> uint32_t {
        uint32_t preCacheBytes = kStreamPreCacheFrames * (isStereo ? 4u : 2u);
        if (sampleLoadMode == enSampleLoadMode::kStream && rawBytes > preCacheBytes)
        {
            return preCacheBytes;
        }
        if (sampleLoadMode == enSampleLoadMode::kAuto && rawBytes >= kStreamThresholdBytes &&
            rawBytes > preCacheBytes)
        {
            return preCacheBytes;
        }
        return rawBytes;
    };

    if (selectionLength[listFiles] && selectedPlace == 0)
    {
        uint16_t selectionStart = static_cast<uint16_t>(getSelectionStart(listFiles));

        if (selectedSlot + selectionLength[listFiles] > kSampleInstrumentsCount)
        {
            tempSelectionLength =
              selectionLength[listFiles] -
              (selectedSlot + selectionLength[listFiles] - kSampleInstrumentsCount);
        }
        else
        {
            tempSelectionLength = selectionLength[listFiles];
        }

        // get file selection size
        for (uint16_t i = selectionStart; i < (selectionStart + tempSelectionLength); i++)
        {
            bool entryStereo = false;
            uint32_t rawBytes = getEntryMemoryUsage(i, &entryStereo);
            tempSelectMemorySize += estimateFileRamUsage(rawBytes, entryStereo);
        }

        // get size when pasted on current isntrument slot
        for (uint32_t i = selectedSlot; i < (selectedSlot + tempSelectionLength); i++)
        {
            if (mtProject.instrument[i].isActive)
            {
                tempInstrumentMemorySize += newFileManager.getSampleMemorySize(i, i);
            }
        }

        currentSelectMemorySize = tempSelectMemorySize - tempInstrumentMemorySize;
    }
    else
    {
        bool entryStereo = false;
        uint32_t rawBytes = getEntryMemoryUsage(selectedFile, &entryStereo);
        currentSelectMemorySize = estimateFileRamUsage(rawBytes, entryStereo);

        if (mtProject.instrument[selectedSlot].isActive)
        {
            currentSelectMemorySize -=
              newFileManager.getSampleMemorySize(selectedSlot, selectedSlot);
        }
    }
}

void cSampleImporter::calculateMemUsage()
{
    int32_t memoryUsageAddCurrentSelect = 0;

    if (mtProject.used_memory > mtProject.max_memory)
    {
        memoryUsage = 100;
    }
    else
    {
        memoryUsage = (mtProject.used_memory * 100.0) / mtProject.max_memory;
    }

    memoryUsageAddCurrentSelect = mtProject.used_memory + currentSelectMemorySize;

    if (memoryUsageAddCurrentSelect < 0)
    {
        memoryUsageAddCurrentSelect = 0;
    }

    if ((uint32_t)memoryUsageAddCurrentSelect > mtProject.max_memory)
    {
        memoryUsageAdd.value = 100;
        fullMemoryFlag = 1;
    }
    else
    {
        memoryUsageAdd.value = (memoryUsageAddCurrentSelect * 100.0) / mtProject.max_memory;
        fullMemoryFlag = 0;
    }
}

/*void cSampleImporter::calculateCurrentSelectMemorySize()
{
//	if(!isWavFile(&locationFileList[selectedFile][0])) return;

    char file_path[255];

    strcpy(file_path, actualPath);
    if(dirLevel > 0)strcat(file_path, "/");
    strcat(file_path, &locationExplorerList[selectedFile][0]);

    currentSelectMemorySize = 2* fileManager.samplesLoader.waveLoader.getInfoAboutWave(file_path);
    if(mtProject.instrument[selectedSlot].isActive) currentSelectMemorySize -=
2*mtProject.instrument[selectedSlot].sample.length;
}*/

void cSampleImporter::calculateLoadProgress()
{
    // loadProgress = fileManager.samplesLoader.getCurrentProgress();//todo
}

void cSampleImporter::calculateCopyingProgress()
{
    // copyingProgress = fileManager.samplesImporter.getProgress();///todo
}

//==============================================================================================
void cSampleImporter::playSelectedSdFile(uint16_t from, uint16_t to)
{

    //	if(sequencer.getSeqState() != Sequencer::SEQ_STATE_STOP)
    //	{
    //		showStopPatternPopup();
    //		setStopPatternFunction();
    //		stopPatternAction = enStopPatternAction::previewSD;
    //		return;
    //	}

    stopPlayingAll();

    char filePath[PATCH_SIZE];
    if (!buildEntryPath(selectedFile, filePath, sizeof(filePath)))
    {
        return;
    }

    if (newFileManager.previevSamplefromSD(filePath, from, to))
    {
        //		ip->blockAllInputsExcept(interfaceButton4);
        //		ip->unblockPads();
    }

    playMode = playModeSdFile;
}

void cSampleImporter::playSampleFromBank(uint8_t pad, uint8_t state, int16_t velo)
{
    if (currentCopyStatusFlag || currentLoadStatusFlag)
        return;
    if (!mtProject.instrument[selectedSlot].isActive)
        return;

    //	if(sequencer.getSeqState() != Sequencer::SEQ_STATE_STOP)
    //	{
    //		showStopPatternPopup();
    //		setStopPatternFunction();
    //		stopPatternAction = enStopPatternAction::previewBank;
    //		return;
    //	}
    //
    //	stopPlaying();

    mtProject.values.lastUsedInstrument = SI->selectedSlot;
    playMode = playModeSampleBank;

    uint8_t noteFromPad = mtPadBoard.getNoteFromPad(pad);

    if (SI->buttons->isButtonPressed(commonPreviewButton))
    {

        sequencer.handleNoteOff(Sequencer::GRID_OUTSIDE_PATTERN, noteFromPad, -1, pad);
    }

    sequencer.handleNoteOn(Sequencer::GRID_OUTSIDE_PATTERN, noteFromPad, -1, pad);
}

void cSampleImporter::stopPlaying(uint8_t pad, uint8_t state, int16_t velo)
{
    if (playMode == playModeSdFile)
    {
        newFileManager.stopPrevievSamplefromSD();
        SI->ip->unblockAllInputs();
    }
    else if (playMode == playModeSampleBank)
    {
        //		mtPadBoard.stopInstrument(pad);
        uint8_t noteFromPad = mtPadBoard.getNoteFromPad(pad);
        sequencer.handleNoteOff(Sequencer::GRID_OUTSIDE_PATTERN, noteFromPad, 0, pad);
    }

    //	playMode = playModeStop;
}

void cSampleImporter::stopPlayingAll()
{

    if (playMode == playModeSdFile)
    {
        stopPlaying(0, 0, 0);
    }
    else if (playMode == playModeSampleBank)
    {
        sequencer.stopManualNotes();
    }
}

static void functPreviewFile(uint8_t state)
{
    SI->playFromPads(INTERFACE_BUTTON_PREVIEW, state, -1);
}

void cSampleImporter::playFromPads(uint8_t pad, uint8_t state, int16_t velo)
{
    if (state == 0)
    {
        stopPlaying(pad, state, velo);
    }
    else if (state == 1)
    {
        int placeToSelectPreviewSource =
          selectedPlace == 2 ? selectedPlaceBeforePreviewVolume : selectedPlace;

        switch (placeToSelectPreviewSource)
        {
            case 0: SI->playSelectedSdFile(0, MAX_16BIT); break;
            case 1: SI->playSampleFromBank(pad, state, velo); break;
        }
    }
}

void cSampleImporter::updateSelection()
{
    display.refreshControl(explorerListControl);
    display.refreshControl(instrumentListControl);
}

uint8_t* cSampleImporter::getSelectionTab(uint8_t whichSelect)
{
    return (whichSelect == listFiles) ? fileSelectionTab : instrumentSelectionTab;
}

uint16_t cSampleImporter::getSelectionLimit(uint8_t whichSelect) const
{
    return (whichSelect == listFiles) ? locationExplorerCount
                                      : static_cast<uint16_t>(kSampleInstrumentsCount);
}

uint16_t cSampleImporter::handleSelecting(uint16_t selectStart,
                                          uint16_t selectMax,
                                          int16_t value,
                                          uint8_t fileCheck)
{
    if (selectedPlace > 1)
    {
        return selectStart;
    }

    uint8_t* tab = getSelectionTab(selectedPlace);
    if (tab == nullptr)
    {
        return selectStart;
    }

    int8_t sign = 1;
    int32_t position;

    if (value < 0)
    {
        sign = -1;
        value *= -1;
    }

    position = selectStart;

    for (int i = 0; i < value; i++)
    {
        if ((position + (1 * sign)) >= 0 && (position + (1 * sign)) < selectMax)
        {
            position += (1 * sign);

            if (!fileCheck || checkIfValidSelection(static_cast<uint16_t>(position)))
            {
                if (tab[position] == 1)
                {
                    uint8_t flag = 1;
                    if (sign < 0)
                    {
                        tab[position + 1] = 0;
                    }
                    else if (sign > 0)
                    {
                        if (tab[position - 1] == 1)
                        {
                            tab[position - 1] = 0;
                        }
                        else
                        {
                            flag = 0;
                        }
                    }

                    if (selectionLength[selectedPlace] && flag)
                    {
                        selectionLength[selectedPlace]--;
                    }
                }
                else
                {
                    if (selectionLength[selectedPlace] < MAX_SELECT)
                    {
                        selectionLength[selectedPlace]++;
                        tab[position] = 1;
                    }
                    else
                    {
                        break;
                    }
                }
            }
            else
            {
                break;
            }
        }
        else
        {
            break;
        }
    }

    return static_cast<uint16_t>(position);
}

bool cSampleImporter::checkIfAnyInstrActive()
{
    uint8_t selectionStart = getSelectionStart(listInstruments);
    bool isActive = false;

    for (uint32_t i = selectionStart; i < (selectionStart + selectionLength[listInstruments]); i++)
    {
        if (mtProject.instrument[i].isActive == 1)
        {
            isActive = true;
            break;
        }
    }

    return isActive;
}

void cSampleImporter::cancelSelect(uint8_t placeToCancel)
{
    if (placeToCancel == listFiles)
    {
        if (fileSelectionTab != nullptr)
        {
            memset(fileSelectionTab, 0, kFileSelectionBytes);
        }
    }
    else
    {
        memset(instrumentSelectionTab, 0, sizeof(instrumentSelectionTab));
    }
    selectionLength[placeToCancel] = 0;

    updateSelection();
}

int16_t cSampleImporter::getSelectionStart(uint8_t whichSelect)
{
    const uint8_t* tab = getSelectionTab(whichSelect);
    const uint16_t limit = getSelectionLimit(whichSelect);

    if (tab != nullptr)
    {
        for (uint16_t i = 0; i < limit; i++)
        {
            if (tab[i] == 1)
            {
                return static_cast<int16_t>(i);
            }
        }
    }

    if (whichSelect == listFiles)
    {
        return static_cast<int16_t>(selectedFile);
    }
    else
    {
        return static_cast<int16_t>(selectedSlot);
    }
}

int16_t cSampleImporter::getSelectionEnd(uint8_t whichSelect)
{
    const uint8_t* tab = getSelectionTab(whichSelect);
    const uint16_t limit = getSelectionLimit(whichSelect);

    if (tab != nullptr && limit > 0)
    {
        for (int32_t i = static_cast<int32_t>(limit) - 1; i >= 0; i--)
        {
            if (tab[i] == 1)
            {
                return static_cast<int16_t>(i);
            }
        }
    }

    if (whichSelect == listFiles)
    {
        return static_cast<int16_t>(selectedFile);
    }
    else
    {
        return static_cast<int16_t>(selectedSlot);
    }
}

bool cSampleImporter::checkIfValidSelection(uint16_t positionToCheck)
{
    return isFileRow(positionToCheck);
}

bool cSampleImporter::buildEntryPath(uint16_t row, char* out, size_t outSize) const
{
    const char* name = explorerRowName(row);
    if (name == nullptr || name[0] == '\0' || name[0] == '/')
    {
        return false;
    }

    if (browserData().currentPath[0] == '\0')
    {
        snprintf(out, outSize, "%s", name);
    }
    else
    {
        snprintf(out, outSize, "%s/%s", browserData().currentPath, name);
    }
    return true;
}

uint32_t cSampleImporter::getEntryMemoryUsage(uint16_t row, bool* outIsStereo)
{
    if (memUsageCacheDirGen == dirGeneration && memUsageCacheFileIdx == row)
    {
        if (outIsStereo != nullptr)
        {
            *outIsStereo = memUsageCacheIsStereo;
        }
        return memUsageCacheRawBytes;
    }

    char filePath[PATCH_SIZE];
    if (!buildEntryPath(row, filePath, sizeof(filePath)))
    {
        if (outIsStereo != nullptr)
        {
            *outIsStereo = false;
        }
        return 0;
    }

    bool isStereo = false;
    uint32_t rawBytes = newFileManager.getSampleFileMemoryUsage(filePath, &isStereo);
    memUsageCacheDirGen = dirGeneration;
    memUsageCacheFileIdx = row;
    memUsageCacheRawBytes = rawBytes;
    memUsageCacheIsStereo = isStereo;
    if (outIsStereo != nullptr)
    {
        *outIsStereo = isStereo;
    }
    return rawBytes;
}

const char* cSampleImporter::explorerRowName(uint16_t row) const
{
    if (explorerNames == nullptr || row >= locationExplorerCount)
    {
        return nullptr;
    }

    return explorerNames[row];
}

bool cSampleImporter::isFolderRow(uint16_t row) const
{
    const char* name = explorerRowName(row);
    return name != nullptr && *name == '/';
}

bool cSampleImporter::isFileRow(uint16_t row) const
{
    const char* name = explorerRowName(row);
    return name != nullptr && *name != '/';
}

char* cSampleImporter::parseNewName(uint8_t num)
{
    sprintf(instrToCreate, "instr%02d.wav", num);

    return instrToCreate;
}

uint8_t cSampleImporter::getActiveInstrInSelection()
{
    uint8_t activeInstr = 0;

    for (uint8_t instr = instrCopyStart; instr < (instrCopyStart + copyElementsCount); instr++)
    {
        if (mtProject.instrument[instr].isActive == 1)
        {
            activeInstr++;
        }
    }

    return activeInstr;
}

uint8_t cSampleImporter::willCopyInstrFit(uint8_t length)
{
    int32_t memoryUsedBySelection = 0;
    int32_t pasteLocationMemUsage = 0;
    int32_t memoryUsageEstimate = 0;
    uint8_t retValue;

    for (int i = instrCopyStart; i < (length + instrCopyStart); i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            memoryUsedBySelection += newFileManager.getSampleMemorySize(i, i);
        }
    }

    for (int i = selectedSlot; i < (length + selectedSlot); i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            pasteLocationMemUsage += newFileManager.getSampleMemorySize(i, i);
        }
    }

    memoryUsageEstimate = memoryUsedBySelection - pasteLocationMemUsage;

    if ((int32_t)mtProject.used_memory + memoryUsageEstimate < (int32_t)mtProject.max_memory)
    {
        retValue = 1;
    }
    else
    {
        retValue = 0;
    }

    return retValue;
}

void cSampleImporter::resetInstrSel()
{
    instrCopyStart = 0;
    copyElementsCount = 0;
}

void cSampleImporter::setStopPatternFunction()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, buttonPress, functStopPatternNo);
    ip->setButtonObj(interfaceButton7, buttonPress, functStopPatternYes);
    ip->blockAllInputsExcept(interfaceButton6, interfaceButton7);
}
void cSampleImporter::clearStopPatternFunction()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, functSelectPreviewVolume);
    ip->setButtonObj(interfaceButton7, buttonPress, functMemoryModeOrToggle);

    ip->unblockAllInputs();
}

void cSampleImporter::setDeleteInstrumentHandlerFunctions()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, buttonPress, functDeleteInstrumentDeny);
    ip->setButtonObj(interfaceButton7, buttonPress, functDeleteInstrumentConfirm);

    ip->blockAllInputsExcept(interfaceButton6, interfaceButton7);
}

void cSampleImporter::setDeleteUnusedInstrumentsHandlerFunctions()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, buttonPress, functDeleteInstrumentDeny);
    ip->setButtonObj(interfaceButton7, buttonPress, functDeleteUnusedInstrumentsConfirm);

    ip->blockAllInputsExcept(interfaceButton6, interfaceButton7);
}

void cSampleImporter::setReplaceInstrumentHandlerFunctions()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, buttonPress, functReplaceInstrumentDeny);

    if (replaceSource == 0)
    {
        ip->setButtonObj(interfaceButton7, buttonPress, functReplaceInstrumentConfirm);
    }
    else
    {
        ip->setButtonObj(interfaceButton7, buttonPress, functImportAndReplaceInstrumentConfirm);
    }

    ip->blockAllInputsExcept(interfaceButton6, interfaceButton7);
}
void cSampleImporter::clearInfoPopupHandlerFunctions()
{
    ip->clearButton(interfaceButton6);
    ip->clearButton(interfaceButton7);

    ip->setButtonObj(interfaceButton6, functSelectPreviewVolume);
    ip->setButtonObj(interfaceButton7, buttonPress, functMemoryModeOrToggle);

    ip->unblockAllInputs();
}

static void functMemoryModeOrToggle()
{
    SI->handleMemoryModeOrToggle();
}

void cSampleImporter::handleMemoryModeOrToggle()
{
    if (selectedPlace == 1 && selectedSlot < kSampleInstrumentsCount &&
        mtProject.instrument[selectedSlot].isActive)
    {
        playFromPads(INTERFACE_BUTTON_PREVIEW, buttonRelease, -1);

        uint8_t selStart = getSelectionStart(listInstruments);
        uint8_t selEnd = getSelectionEnd(listInstruments);
        if (selStart >= kSampleInstrumentsCount || selEnd >= kSampleInstrumentsCount ||
            selEnd < selStart)
        {
            selStart = selectedSlot;
            selEnd = selectedSlot;
        }

        bool targetStream = !mtProject.sampleMemory[selectedSlot].isStreamed;
        bool anyChanged = false;

        for (uint8_t idx = selStart; idx <= selEnd; idx++)
        {
            if (!mtProject.instrument[idx].isActive)
            {
                continue;
            }

            if (targetStream && !mtProject.sampleMemory[idx].isStreamed)
            {
                char instrPath[PATCH_SIZE];
                snprintf(instrPath, sizeof(instrPath), cWorkspaceInstrumentFileFormatNew, idx + 1);
                if (newFileManager.demoteRamInstrumentToStream(
                      idx, instrPath, sizeof(strInstrumentFile), true))
                {
                    newFileManager.saveInstrumentStructToWorkspace(idx);
                    anyChanged = true;
                }
            }
            else if (!targetStream && mtProject.sampleMemory[idx].isStreamed)
            {
                if (newFileManager.promoteStreamedInstrumentToRam(idx))
                {
                    newFileManager.saveInstrumentStructToWorkspace(idx);
                    anyChanged = true;
                }
                else
                {
                    mtPopups.show(0, "Not enough sample memory");
                    break;
                }
            }
        }

        if (anyChanged)
        {
            listInstrumentSlots();
            showInstrumentsList();
            handleMemoryBar();
        }
        updateMemoryButtonLabel();
        display.synchronizeRefresh();
    }
    else
    {
        if (sampleLoadMode == enSampleLoadMode::kRam)
        {
            sampleLoadMode = enSampleLoadMode::kAuto;
        }
        else if (sampleLoadMode == enSampleLoadMode::kAuto)
        {
            sampleLoadMode = enSampleLoadMode::kStream;
        }
        else
        {
            sampleLoadMode = enSampleLoadMode::kRam;
        }
        updateMemoryButtonLabel();
        handleMemoryBar();
        display.synchronizeRefresh();
    }
}

static void functConfirmKey()
{
    SI->keyboardManager.confirmKey();
}

static void functDeleteBackspace(uint8_t state)
{
    if ((state == buttonPress) || (state == buttonHold))
    {
        SI->keyboardManager.makeBackspace();
    }
}

//==============================================================================================================
// tracker mini middle button
static void functMiniMiddle(uint8_t state)
{
    if (state != buttonPress)
    {
        return;
    }

    // oblsuga klawiatury
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.confirmKey();
        return;
    }

    functEnter();
}

//==============================================================================================================
static void functPads(uint8_t pad, uint8_t state, int16_t velo)
{
    if (SI->keyboardManager.getState())
    {
        SI->keyboardManager.onPadChange(pad, state);
    }
    else
    {
        // xxx playback wylaczony na zlecenie Piotrka - 1.1.17
        //		if((state == 1) || (state == 0))
        //		{
        //			SI->playFromPads(pad,state,velo);
        //			if(state) padsBacklight.setFrontLayer(1,mtConfig.values.padsLightFront, pad);
        //			else padsBacklight.setFrontLayer(0,0,pad);
        //		}
    }
}

static void functStopPatternYes()
{
    sequencer.stop();
    SI->hideStopPatternPopup();
    SI->clearStopPatternFunction();

    switch (SI->stopPatternAction)
    {
        case cSampleImporter::enStopPatternAction::previewBank: break;
        case cSampleImporter::enStopPatternAction::previewSD: break;
        case cSampleImporter::enStopPatternAction::instrAdd: functInstrumentAdd(); break;
        case cSampleImporter::enStopPatternAction::instrAddNext: functInstrumentAddNext(); break;
        case cSampleImporter::enStopPatternAction::instrCopy: functCopyPaste(); break;
        case cSampleImporter::enStopPatternAction::instrDelete: functInstrumentDelete(); break;
        default: break;
    }

    return;
}

static void functStopPatternNo()
{
    SI->hideStopPatternPopup();
    SI->clearStopPatternFunction();
}

static void functDeleteInstrumentConfirm()
{
    SI->clearInfoPopupHandlerFunctions();

    uint8_t deleteStart = SI->getSelectionStart(listInstruments);
    uint8_t deleteEnd = SI->getSelectionEnd(listInstruments);

    if (deleteStart >= kSampleInstrumentsCount || deleteEnd >= kSampleInstrumentsCount ||
        deleteEnd < deleteStart)
    {
        return;
    }

    uint8_t instrToDeleteCount = 0;
    for (uint8_t i = deleteStart; i <= deleteEnd; i++)
    {
        if (mtProject.instrument[i].isActive)
        {
            instrToDeleteCount++;
        }
    }

    if (instrToDeleteCount > 0)
    {
        if (newFileManager.deleteInstruments(SI->getSelectionStart(listInstruments),
                                             SI->getSelectionEnd(listInstruments)))
        {
            SI->ip->blockAllInputs();
        }
    }

    SI->hideStopPatternPopup();
}

void cSampleImporter::initDeleteUnusedInstruments()
{
    memset(instrUseMap, 0, sizeof(instrUseMap));

    // The scan reads the pattern files, and the pattern in memory can be newer than its file
    // until the next autosave.
    newFileManager.saveWorkspacePatternNow(mtProject.values.actualPattern);

    for (int patternIdx = PATTERN_INDEX_MIN; patternIdx <= PATTERN_INDEX_MAX; patternIdx++)
    {
        const Sequencer::strPattern* pattern =
          newFileManager.loadWorkspacePatternToTempBuffer(patternIdx);

        if (pattern == nullptr)
        {
            continue;
        }

        for (int trackIdx = 0; trackIdx < kSampleTracks; trackIdx++)
        {
            // The length of a track is the index of its last step.
            for (int stepIdx = 0; stepIdx <= pattern->track[trackIdx].length; stepIdx++)
            {
                const struct Sequencer::strPattern::strTrack::strStep& step =
                  pattern->track[trackIdx].step[stepIdx];

                // Sample tracks can also hold MIDI and synth instruments, which have no slot.
                if (step.note > Sequencer::STEP_NOTE_EMPTY &&
                    step.instrument < kSampleInstrumentsCount)
                {
                    instrUseMap[step.instrument] = 1;
                }
            }
        }
    }

    stepDelete = true;
}

bool cSampleImporter::stepDeleteUnusedInstruments()
{
    int8_t unusedInstrIdx = -1;
    for (int instrIdx = 0; instrIdx < kSampleInstrumentsCount; instrIdx++)
    {
        if (!instrUseMap[instrIdx] && mtProject.instrument[instrIdx].isActive)
        {
            unusedInstrIdx = instrIdx;
            newFileManager.deleteInstruments(instrIdx, instrIdx);
            break; // only delete one at a time
        }
    }

    return (unusedInstrIdx > -1);
}

static void functDeleteUnusedInstrumentsConfirm()
{
    SI->initDeleteUnusedInstruments();

    if (SI->stepDeleteUnusedInstruments())
    {
        SI->ip->blockAllInputs();
        SI->hideStopPatternPopup();
        return;
    }
    else
    {
        SI->clearInfoPopupHandlerFunctions();
        SI->hideInfoPopup();
        return;
    }
}

static void functDeleteInstrumentDeny()
{
    SI->clearInfoPopupHandlerFunctions();
    SI->hideInfoPopup();
}

static void functReplaceInstrumentConfirm()
{
    if (SI->isFileRow(SI->selectedFile))
    {
        SI->sampleType = mtSampleTypeWaveFile;
        SI->addNextFlag = SI->addNextOperationWantReplaceInstrument ? 1 : 0;
        SI->importSamples();
    }

    SI->clearInfoPopupHandlerFunctions();
    SI->hidePopupButtons();

    SI->addNextOperationWantReplaceInstrument = false;
}

static void functReplaceInstrumentDeny()
{
    SI->clearInfoPopupHandlerFunctions();
    SI->hideInfoPopup();

    SI->addNextOperationWantReplaceInstrument = false;
}

static void functMenu(uint8_t state)
{
    if (state == buttonPress)
    {
        mtMenuPopup.showModulePopup(SI);
    }
    else if (state == buttonRelease)
    {
        mtMenuPopup.hideModulePopup(SI);
    }
}

static void functSelectPreviewVolume(uint8_t state)
{
    if (state == buttonPress)
    {
        SI->wasPreviewVolumeHeld = false;

        if (SI->selectedPlace != 2)
        {
            SI->selectedPlaceBeforePreviewVolume = SI->selectedPlace;
            SI->blockReturningToPreviousPlace = false;
        }
        else
        {
            SI->blockReturningToPreviousPlace = true;
        }

        SI->selectedPlace = 2;
        SI->activateLabelsBorder();
    }
    else if (state == buttonHold)
    {
        SI->wasPreviewVolumeHeld = true;
    }
    else if (state == buttonRelease)
    {
        if (SI->selectedPlaceBeforePreviewVolume == 0 && SI->wasPreviewVolumeHeld &&
            !SI->blockReturningToPreviousPlace)
        {
            SI->selectedPlace = SI->selectedPlaceBeforePreviewVolume;
            SI->activateLabelsBorder();
        }
    }
}
