#include "infoViewer.h"

#include "AnsiRenderer.h"
#include "FileBrowser.h"
#include "SdTextFile.h"
#include "TrackerImpl.h"
#include "core/interface.h"
#include "core/interfaceMenuPopup.h"
#include "core/songTimer.h"
#include "fileManager/FileOpsWorker.h"
#include "infoViewerDefs.h"
#include "mtPadBoard.h"
#include "mtPadsBacklight.h"
#include "mtStructs.h"
#include "util_math.h"
#include "util_string.h"

#include <algorithm>
#include <cr_section_macros.h>
#include <cstdio>
#include <cstring>
#include <strings.h>

extern uint8_t externalRamScratchBuff[];

cInfoViewer infoViewer;
static cInfoViewer* IV = &infoViewer;

namespace
{
// Scratch layout inside top 382 KB of externalRamScratchBuff ([386 KB .. 768 KB]).
// Active only while cInfoViewer is on screen (mutually exclusive with FileManagerModule).
// Leaves [0 .. 320 KB] untouched for sdStream audio preview.
static constexpr uint32_t kNamesBytes = kMaxFilesListLength * kMaxFileNameLen;
static constexpr uint32_t kPtrsBytes = kMaxFilesListLength * sizeof(char*);
static constexpr uint32_t kSiblingScratchBytes = 24 * 1024;
static_assert(kNamesBytes + kPtrsBytes <= kSiblingScratchBytes,
              "InfoViewer sibling list exceeds 24 KB scratch");

static constexpr uint32_t kMaxTextFileBytes = 128 * 1024;
static constexpr int kMaxTextLines = 8192;
static constexpr uint32_t kLineOffsetsBytes = kMaxTextLines * sizeof(uint32_t); // 32 KB
static constexpr uint32_t kViewWindowBytes = 4 * 1024;

static constexpr size_t kAnsiGridCapacity =
  static_cast<size_t>(AnsiRenderer::kMaxCols) * static_cast<size_t>(AnsiRenderer::kMaxRows);
static constexpr uint32_t kAnsiGridBytes =
  static_cast<uint32_t>(kAnsiGridCapacity * sizeof(AnsiRenderer::Cell)); // 200,000 B
static constexpr uint32_t kAnsiRowBytes =
  AnsiRenderer::kViewportWidth * AnsiRenderer::kGlyphHeight * sizeof(uint16_t); // 25,600 B
static constexpr uint32_t kAnsiTailBytes =
  kAnsiGridBytes + AnsiRenderer::kFontBytes + kAnsiRowBytes; // 229,696 B
static constexpr uint32_t kSharedTailBytes = 230 * 1024;     // 235,520 B
static_assert(kLineOffsetsBytes + kViewWindowBytes <= kSharedTailBytes,
              "InfoViewer text tail exceeds shared tail");
static_assert(kAnsiTailBytes <= kSharedTailBytes, "InfoViewer ANSI tail exceeds shared tail");

static constexpr uint32_t kTotalViewerScratchBytes =
  kSiblingScratchBytes + kMaxTextFileBytes + kSharedTailBytes; // 382 KB
static constexpr uint32_t kViewerScratchBase =
  SHARED_SCRATCH_MEMORY_SIZE - kTotalViewerScratchBytes;
static_assert(kViewerScratchBase >= 320 * 1024, "InfoViewer scratch overlaps sdStream buffer");

static uint8_t* tailBase()
{
    return externalRamScratchBuff + kViewerScratchBase + kSiblingScratchBytes + kMaxTextFileBytes;
}

static char* viewWindowBuf()
{
    return reinterpret_cast<char*>(tailBase() + kLineOffsetsBytes);
}

static AnsiRenderer::Cell* ansiGridBuf()
{
    return reinterpret_cast<AnsiRenderer::Cell*>(tailBase());
}

static uint8_t* ansiFontBuf()
{
    return tailBase() + kAnsiGridBytes;
}

static uint16_t* ansiRowPixelBuf()
{
    return reinterpret_cast<uint16_t*>(tailBase() + kAnsiGridBytes + AnsiRenderer::kFontBytes);
}

static bool loadRawFontFile(FileSystem* fs, const char* dir, const char* fileName)
{
    char path[kMaxFilePathLen + 1]{};
    if (!FileOpsWorker::joinPath(dir, fileName, path, sizeof(path)))
    {
        return false;
    }
    SdScopedFile file(fs, path, FileSystem::FileOpenMode::kRead);
    if (!file)
    {
        return false;
    }
    return fs->readFile(ansiFontBuf(), AnsiRenderer::kFontBytes, file.handle()) ==
           static_cast<int32_t>(AnsiRenderer::kFontBytes);
}

static constexpr int kPageScrollStep = 10;

static void buildPathWithoutJpgExt(const char* dir,
                                   const char* fileName,
                                   char* outPath,
                                   int outSize)
{
    if (!FileOpsWorker::joinPath(dir, fileName, outPath, outSize))
    {
        outPath[0] = '\0';
        return;
    }

    size_t len = strlen(outPath);
    if (hasFileExtension(outPath, "jpeg"))
    {
        outPath[len - 5] = '\0';
    }
    else if (hasFileExtension(outPath, "jpg"))
    {
        outPath[len - 4] = '\0';
    }
}
} // namespace

static void functLeft()
{
    IV->previousFile();
    IV->refreshCurrentFile();
}

static void functRight()
{
    IV->nextFile();
    IV->refreshCurrentFile();
}

static void functUp()
{
    IV->scrollText(-1);
}

static void functDown()
{
    IV->scrollText(1);
}

static void functEncoder(int16_t value)
{
    value = interfaceGlobals.invertValForList ? -value : value;
    if (IV->isScrollablePage())
    {
        IV->scrollText(value);
        return;
    }

    if (value > 0)
    {
        IV->nextFile();
    }
    else if (value < 0)
    {
        IV->previousFile();
    }
    IV->refreshCurrentFile();
}

static void functActionButton(uint8_t button, uint8_t state)
{
    if (state != buttonPress)
    {
        return;
    }

    if (button == interfaceButton0)
    {
        IV->previousFile();
        IV->refreshCurrentFile();
    }
    else if (button == interfaceButton2)
    {
        IV->scrollText(-kPageScrollStep);
    }
    else if (button == interfaceButton3)
    {
        IV->scrollText(kPageScrollStep);
    }
    else if (button == interfaceButton6)
    {
        IV->nextFile();
        IV->refreshCurrentFile();
    }
    else if (button == interfaceButton7)
    {
        IV->closeViewer();
    }
}

static void functSwitchModule(uint8_t button)
{
    IV->eventFunct(eventSwitchModule, IV, &button, 0);
}

static void functMenu(uint8_t state)
{
    if (state == buttonPress)
    {
        mtMenuPopup.showModulePopup(IV);
    }
    else if (state == buttonRelease)
    {
        mtMenuPopup.hideModulePopup(IV);
    }
}

bool cInfoViewer::isImageFile(const char* name)
{
    if (name == nullptr || name[0] == '\0')
    {
        return false;
    }
    return FileBrowser::checkFilenameExtension(name, "jpg") ||
           FileBrowser::checkFilenameExtension(name, "jpeg");
}

bool cInfoViewer::isAnsiFile(const char* name)
{
    if (name == nullptr || name[0] == '\0')
    {
        return false;
    }
    return FileBrowser::checkFilenameExtension(name, "ans") ||
           FileBrowser::checkFilenameExtension(name, "ansi") ||
           FileBrowser::checkFilenameExtension(name, "nfo") ||
           FileBrowser::checkFilenameExtension(name, "asc") ||
           FileBrowser::checkFilenameExtension(name, "diz");
}

bool cInfoViewer::isTextFile(const char* name)
{
    if (name == nullptr || name[0] == '\0')
    {
        return false;
    }
    return FileBrowser::checkFilenameExtension(name, "txt") ||
           FileBrowser::checkFilenameExtension(name, "md") ||
           FileBrowser::checkFilenameExtension(name, "json") ||
           FileBrowser::checkFilenameExtension(name, "ini") ||
           FileBrowser::checkFilenameExtension(name, "cfg") ||
           FileBrowser::checkFilenameExtension(name, "log");
}

bool cInfoViewer::isViewableFile(const char* name)
{
    return isImageFile(name) || isAnsiFile(name) || isTextFile(name);
}

void cInfoViewer::openFile(const char* dirPath, const char* fileName, ModuleBase* callerModule)
{
    FileOpsWorker::normalizePath(dirPath, currentDir, sizeof(currentDir));
    if (fileName != nullptr)
    {
        const char* clean = (fileName[0] == '/') ? (fileName + 1) : fileName;
        polystrncpy(initialFileName, clean, sizeof(initialFileName));
    }
    else
    {
        initialFileName[0] = '\0';
    }
    returnModule = callerModule;

    if (callerModule != nullptr && callerModule != this)
    {
        mtInterface.deactivateModule(callerModule);
    }
    mtInterface.activateModule(this, 0);
}

void cInfoViewer::closeViewer()
{
    ModuleBase* target = returnModule;
    returnModule = nullptr;
    mtInterface.deactivateModule(this);
    if (target != nullptr)
    {
        mtInterface.activateModule(target, 0);
    }
    else
    {
        mtInterface.activateModule(mtInterface.getPreviousModule(), 0);
    }
}

void cInfoViewer::scanSiblingFiles()
{
    uint8_t* base = externalRamScratchBuff + kViewerScratchBase;
    char* namesBuf = reinterpret_cast<char*>(base);
    siblingFiles = reinterpret_cast<char**>(base + kNamesBytes);
    textFileBuf = reinterpret_cast<char*>(base + kSiblingScratchBytes);
    lineOffsets = reinterpret_cast<uint32_t*>(tailBase());

    filesCount = kMaxFilesListLength;
    currentFileIndex = 0;
    totalTextLines = 0;
    scrollLine = 0;
    ansiActive = false;
    ansiNeedsBlit = false;
    ansiBlittedScroll = -1;
    ansiLoadedFont = nullptr;
    ansiRingHead = 0;

    FileSystem* fs = TrackerImpl::getInstance()->getPlatform()->getFileSystem();
    if (fs == nullptr)
    {
        filesCount = 0;
        return;
    }

    fs->listDirContents(
      currentDir,
      FileSystem::DirContentType::kFiles,
      [](const char* name) { return isViewableFile(name); },
      namesBuf,
      static_cast<int>(kNamesBytes),
      kMaxFileNameLen,
      filesCount,
      siblingFiles);

    if (filesCount > 1)
    {
        std::sort(siblingFiles,
                  siblingFiles + filesCount,
                  [](const char* a, const char* b) { return strcasecmp(a, b) < 0; });
    }

    if (initialFileName[0] != '\0')
    {
        for (int i = 0; i < filesCount; ++i)
        {
            if (strcasecmp(siblingFiles[i], initialFileName) == 0)
            {
                currentFileIndex = i;
                break;
            }
        }
    }
}

bool cInfoViewer::loadAnsiFont(const char* sauceFontName)
{
    const char* primary = AnsiRenderer::preferredFontFilename(sauceFontName);
    if (ansiLoadedFont != nullptr && strcmp(ansiLoadedFont, primary) == 0)
    {
        return true;
    }

    FileSystem* fs = TrackerImpl::getInstance()->getPlatform()->getFileSystem();
    if (fs == nullptr)
    {
        return false;
    }

    auto tryLoad = [&](const char* name) -> bool {
        if (loadRawFontFile(fs, "/System/Fonts/Ansi", name) ||
            loadRawFontFile(fs, "/.system/Fonts/Ansi", name))
        {
            ansiLoadedFont = name;
            return true;
        }
        return false;
    };

    if (tryLoad(primary))
    {
        return true;
    }
    static constexpr const char* kTopaz = "amiga_topaz2plus.fnt";
    if (strcmp(primary, kTopaz) != 0)
    {
        if (ansiLoadedFont != nullptr && strcmp(ansiLoadedFont, kTopaz) == 0)
        {
            return true;
        }
        if (tryLoad(kTopaz))
        {
            return true;
        }
    }
    static constexpr const char* kVga = "ibm_vga.fnt";
    if (strcmp(primary, kVga) != 0)
    {
        if (ansiLoadedFont != nullptr && strcmp(ansiLoadedFont, kVga) == 0)
        {
            return true;
        }
        if (tryLoad(kVga))
        {
            return true;
        }
    }
    return false;
}

cInfoViewer::PageType cInfoViewer::getCurrentFileType() const
{
    if (filesCount <= 0 || currentFileIndex < 0 || currentFileIndex >= filesCount)
    {
        return PageType::kNone;
    }
    const char* name = siblingFiles[currentFileIndex];
    if (isImageFile(name))
    {
        return PageType::kImage;
    }
    if (isAnsiFile(name))
    {
        return PageType::kAnsi;
    }
    if (isTextFile(name))
    {
        return PageType::kText;
    }
    return PageType::kNone;
}

bool cInfoViewer::isScrollablePage() const
{
    if (ansiActive)
    {
        return totalTextLines > AnsiRenderer::kVisibleRows;
    }
    PageType type = getCurrentFileType();
    return (type == PageType::kText || type == PageType::kAnsi) && totalTextLines > 1;
}

void cInfoViewer::start(uint32_t options)
{
    (void)options;
    moduleRefresh = 1;
    refreshImageState = 0;

    songTimer.hide();

    ip->setButtonObj(interfaceButtonPerformance, buttonPress, functSwitchModule);
    ip->setButtonObj(interfaceButtonParams, buttonPress, functSwitchModule);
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

    scanSiblingFiles();
    showDefaultScreen();
    setDefaultScreenFunct();
    refreshCurrentFile();
}

void cInfoViewer::stop()
{
    moduleRefresh = 0;
    refreshImageState = 0;
    ansiActive = false;
    ansiNeedsBlit = false;
    display.setControlHide(image);
    display.setControlHide(infoTextBox);
    mtPadBoard.releaseAllInstruments();
    padsBacklight.clearGlobalPads(1, 1, 1);

    songTimer.show();
}

void cInfoViewer::setDefaultScreenFunct()
{
    ip->clearButtonsRange(interfaceButton0, interfaceButton7);
    ip->clearAllPots();

    ip->setButtonObj(interfaceButtonRight, buttonPress, functRight);
    ip->setButtonObj(interfaceButtonLeft, buttonPress, functLeft);
    ip->setButtonObj(interfaceButtonUp, buttonPress, functUp);
    ip->setButtonObj(interfaceButtonDown, buttonPress, functDown);

    ip->setButtonObj(interfaceButton0, functActionButton);
    ip->setButtonObj(interfaceButton2, functActionButton);
    ip->setButtonObj(interfaceButton3, functActionButton);
    ip->setButtonObj(interfaceButton6, functActionButton);
    ip->setButtonObj(interfaceButton7, functActionButton);

    ip->setPotObj(interfacePot0, functEncoder);
}

void cInfoViewer::update()
{
    if (ansiActive && ansiNeedsBlit)
    {
        ansiNeedsBlit = false;
        blitAnsiViewport();
        return;
    }

    if (refreshImageState == 1)
    {
        if (display.getImgLoadState() == 0 || display.getImgLoadState() == 3)
        {
            if (filesCount <= 0 || currentFileIndex < 0 || currentFileIndex >= filesCount)
            {
                refreshImageState = 0;
                return;
            }

            char path[kMaxFilePathLen + 8]{};
            buildPathWithoutJpgExt(
              currentDir, siblingFiles[currentFileIndex], path, kMaxFilePathLen + 1);

            if (path[0] == '\0' || display.readImgFromSd(path, InfoViewerJpegAddress, 800, 390))
            {
                refreshImageState = 0;
                display.setControlHide(image);
            }
            else
            {
                refreshImageState = 2;
            }
        }
    }
    else if (refreshImageState == 2)
    {
        if (display.isImgLoaded())
        {
            display.setControlShow(image);
            display.refreshControl(image);
            refreshImageState = 0;
        }
    }
}

void cInfoViewer::buildLineIndex()
{
    totalTextLines = 0;
    scrollLine = 0;
    if (textFileBuf == nullptr || lineOffsets == nullptr || textFileBuf[0] == '\0')
    {
        return;
    }

    lineOffsets[totalTextLines++] = 0;
    for (uint32_t i = 0; textFileBuf[i] != '\0' && totalTextLines < kMaxTextLines; ++i)
    {
        if (textFileBuf[i] == '\n' && textFileBuf[i + 1] != '\0')
        {
            lineOffsets[totalTextLines++] = i + 1;
        }
    }
}

void cInfoViewer::refreshTextWindow()
{
    char* win = viewWindowBuf();
    constexpr size_t kWinMax = 3072;
    if (totalTextLines <= 0 || textFileBuf == nullptr || lineOffsets == nullptr)
    {
        polystrncpy(win, "(Empty file)", kWinMax);
        titleBar->showRightLabel(false);
    }
    else
    {
        scrollLine = clamp(scrollLine, 0, totalTextLines - 1);
        const char* src = textFileBuf + lineOffsets[scrollLine];
        polystrncpy(win, src, kWinMax);

        snprintf(scrollStatusText,
                 sizeof(scrollStatusText),
                 "L%d/%d",
                 scrollLine + 1,
                 totalTextLines);
        titleBar->showRightLabel(true);
        titleBar->setRightLabel(scrollStatusText);
    }

    display.setControlShow(infoTextBox);
    display.setControlText(infoTextBox, win);
    display.refreshControl(infoTextBox);
    updateActionButtons();
    display.synchronizeRefresh();
}

void cInfoViewer::blitAnsiViewport()
{
    DisplayDriver* drv = display.getDisplayDriver();
    if (!ansiActive || drv == nullptr)
    {
        return;
    }

    const int maxScroll =
      (totalTextLines > AnsiRenderer::kVisibleRows) ? (totalTextLines - AnsiRenderer::kVisibleRows)
                                                    : 0;
    scrollLine = clamp(scrollLine, 0, maxScroll);

    const AnsiRenderer::Cell* grid = ansiGridBuf();
    const uint8_t* font = ansiFontBuf();
    uint16_t* rowPixels = ansiRowPixelBuf();

    auto writeSlot = [&](int slot, int rowIdx) {
        AnsiRenderer::renderRowRgb565(grid, ansiCols, totalTextLines, rowIdx, font, rowPixels);
        drv->writeDataRAMG(reinterpret_cast<const uint8_t*>(rowPixels),
                           kAnsiRowBytes,
                           InfoViewerJpegAddress + static_cast<uint32_t>(slot) * kAnsiRowBytes);
    };

    static constexpr int kRingSlots = AnsiRenderer::kVisibleRows + 1; // 25 (1 offscreen slot)
    const int delta = scrollLine - ansiBlittedScroll;
    if (ansiBlittedScroll < 0 || delta <= -AnsiRenderer::kVisibleRows ||
        delta >= AnsiRenderer::kVisibleRows)
    {
        ansiRingHead = 0;
        for (int r = 0; r < AnsiRenderer::kVisibleRows; ++r)
        {
            writeSlot(r, scrollLine + r);
        }
    }
    else if (delta > 0)
    {
        for (int k = 0; k < delta; ++k)
        {
            const int offscreenSlot = (ansiRingHead + AnsiRenderer::kVisibleRows) % kRingSlots;
            writeSlot(offscreenSlot, scrollLine + (AnsiRenderer::kVisibleRows - delta) + k);
            ansiRingHead = static_cast<uint8_t>((ansiRingHead + 1) % kRingSlots);
        }
    }
    else if (delta < 0)
    {
        const int steps = -delta;
        for (int k = 0; k < steps; ++k)
        {
            ansiRingHead = static_cast<uint8_t>((ansiRingHead + kRingSlots - 1) % kRingSlots);
            writeSlot(ansiRingHead, scrollLine + (steps - 1 - k));
        }
    }

    ansiBlittedScroll = scrollLine;

    getProps.Width = AnsiRenderer::kViewportWidth;
    getProps.Height = AnsiRenderer::kViewportHeight;
    getProps.End_Address =
      InfoViewerJpegAddress + static_cast<uint32_t>(kRingSlots) * kAnsiRowBytes;

    updateAnsiScrollLabel();
    display.setControlData(image, &ansiRingHead);
    display.setControlShow(image);
    display.refreshControl(image);
    updateActionButtons();
    display.synchronizeRefresh();
}

void cInfoViewer::updateAnsiScrollLabel()
{
    if (totalTextLines > AnsiRenderer::kVisibleRows)
    {
        snprintf(scrollStatusText,
                 sizeof(scrollStatusText),
                 "L%d/%d",
                 scrollLine + 1,
                 totalTextLines);
        titleBar->showRightLabel(true);
        titleBar->setRightLabel(scrollStatusText);
    }
    else
    {
        titleBar->showRightLabel(false);
    }
}

void cInfoViewer::updateActionButtons()
{
    const bool scrollable = isScrollablePage();
    const int maxScroll =
      ansiActive ? ((totalTextLines > AnsiRenderer::kVisibleRows)
                      ? (totalTextLines - AnsiRenderer::kVisibleRows)
                      : 0)
                 : ((totalTextLines > 1) ? (totalTextLines - 1) : 0);

    display.setControlText(label[2], scrollable ? "PgUp" : "");
    display.setControlColors(label[2],
                             (scrollable && scrollLine > 0)
                               ? display.getTheme().activeButtonLabelsColors
                               : display.getTheme().inactiveLabelsColors);
    display.refreshControl(label[2]);

    display.setControlText(label[3], scrollable ? "PgDn" : "");
    display.setControlColors(label[3],
                             (scrollable && scrollLine < maxScroll)
                               ? display.getTheme().activeButtonLabelsColors
                               : display.getTheme().inactiveLabelsColors);
    display.refreshControl(label[3]);
}

void cInfoViewer::scrollText(int deltaLines)
{
    if (!isScrollablePage() || deltaLines == 0)
    {
        return;
    }

    const int maxScroll =
      ansiActive ? (totalTextLines - AnsiRenderer::kVisibleRows) : (totalTextLines - 1);
    int next = clamp(scrollLine + deltaLines, 0, maxScroll);
    if (next == scrollLine)
    {
        return;
    }
    scrollLine = next;
    if (ansiActive)
    {
        ansiNeedsBlit = true;
        updateAnsiScrollLabel();
        updateActionButtons();
    }
    else
    {
        refreshTextWindow();
    }
}

void cInfoViewer::refreshCurrentFile()
{
    ansiActive = false;
    ansiNeedsBlit = false;
    ansiBlittedScroll = -1;
    ansiRingHead = 0;
    display.setControlData(image, nullptr);

    if (filesCount <= 0 || currentFileIndex < 0 || currentFileIndex >= filesCount)
    {
        polystrncpy(titleText, "Viewer (No files)", sizeof(titleText));
        display.setControlHide(image);
        display.setControlHide(infoTextBox);
        display.refreshControl(infoTextBox);
        titleBar->show();
        titleBar->showRightLabel(false);
        titleBar->setTitle(titleText);
        display.synchronizeRefresh();
        return;
    }

    const char* name = siblingFiles[currentFileIndex];
    if (filesCount > 1)
    {
        snprintf(titleText,
                 sizeof(titleText),
                 "%.36s (%d/%d)",
                 name,
                 currentFileIndex + 1,
                 filesCount);
    }
    else
    {
        snprintf(titleText, sizeof(titleText), "%.48s", name);
    }

    titleBar->show();
    titleBar->setTitle(titleText);

    PageType type = getCurrentFileType();
    if (type == PageType::kAnsi || type == PageType::kText)
    {
        refreshImageState = 0;

        FileSystem* fs = TrackerImpl::getInstance()->getPlatform()->getFileSystem();
        char fullPath[kMaxFilePathLen + 1]{};
        size_t rawLen = 0;
        textFileBuf[0] = '\0';
        if (fs != nullptr && FileOpsWorker::joinPath(currentDir, name, fullPath, sizeof(fullPath)))
        {
            SdScopedFile file(fs, fullPath, FileSystem::FileOpenMode::kRead);
            if (file)
            {
                int32_t n = fs->readFile(textFileBuf, kMaxTextFileBytes - 1, file.handle());
                if (n > 0)
                {
                    rawLen = static_cast<size_t>(n);
                }
            }
        }

        const bool useAnsi =
          rawLen > 0 &&
          (type == PageType::kAnsi ||
           AnsiRenderer::looksLikeAnsiOrArt(reinterpret_cast<const uint8_t*>(textFileBuf), rawLen));

        if (useAnsi)
        {
            AnsiRenderer::ParseResult parsed = AnsiRenderer::parse(
              reinterpret_cast<const uint8_t*>(textFileBuf), rawLen, ansiGridBuf(), kAnsiGridCapacity);
            if (loadAnsiFont(parsed.sauce.fontName))
            {
                ansiCols = static_cast<uint8_t>(parsed.cols);
                totalTextLines = parsed.rows;
                scrollLine = 0;
                ansiActive = true;
                ansiNeedsBlit = true;

                display.setControlHide(infoTextBox);
                display.refreshControl(infoTextBox);
                updateAnsiScrollLabel();
                updateActionButtons();
                return;
            }
        }

        // Plain text viewer (or graceful fallback when no SD ANSI font is installed).
        display.setControlHide(image);
        display.refreshControl(image);
        textFileBuf[rawLen] = '\0';
        for (size_t i = 0; i < rawLen; ++i)
        {
            if (textFileBuf[i] == '\0' || static_cast<uint8_t>(textFileBuf[i]) == 0x1Au)
            {
                textFileBuf[i] = '\0';
                break;
            }
        }
        SdTextFile::stripCr(textFileBuf);
        buildLineIndex();
        refreshTextWindow();
    }
    else if (type == PageType::kImage)
    {
        totalTextLines = 0;
        scrollLine = 0;
        titleBar->showRightLabel(false);
        display.setControlHide(infoTextBox);
        display.refreshControl(infoTextBox);
        display.setControlHide(image);
        updateActionButtons();

        refreshImageState = 1;
        display.processDisplayUpdateImmediate();
        display.synchronizeRefresh();
    }
}

void cInfoViewer::nextFile()
{
    if (filesCount <= 1)
    {
        return;
    }
    currentFileIndex = (currentFileIndex + 1) % filesCount;
}

void cInfoViewer::previousFile()
{
    if (filesCount <= 1)
    {
        return;
    }
    currentFileIndex = (currentFileIndex - 1 + filesCount) % filesCount;
}
