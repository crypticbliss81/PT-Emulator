// Firmware writer for the real Original Tracker; see firmware_writer.h.
#include "firmware_writer.h"
#include "firmware_rules.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <winioctl.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace fs = std::filesystem;

namespace
{
constexpr uint32_t kFlashSize = 0x100000; // MK66FX1M0 program flash
// GUID_DEVINTERFACE_DISK
const GUID kDiskInterface = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string lastError()
{
    DWORD code = GetLastError();
    wchar_t* text = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, (wchar_t*)&text, 0, nullptr);
    std::string s = text ? narrow(text) : "error " + std::to_string(code);
    LocalFree(text);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.'))
        s.pop_back();
    return s;
}

struct Handle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE v) : h(v) {}
    ~Handle()
    {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

// No "There is no disk in the drive" boxes from Windows while drives are probed.
struct QuietErrors
{
    UINT old = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    ~QuietErrors() { SetErrorMode(old); }
};

std::string trim(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0'))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == ' ')
        i++;
    return s.substr(i);
}

std::wstring volumePath(wchar_t letter)
{
    return std::wstring(L"\\\\.\\") + letter + L":";
}
} // namespace

//---------------------------------------------------------------- the image

ImageCheck checkFirmwareImage(const std::string& text)
{
    ImageCheck c;
    std::vector<uint8_t> image(kFlashSize, 0xFF);
    std::vector<bool> used(kFlashSize, false);
    auto fail = [&](size_t line, const std::string& why) {
        c.problem = "line " + std::to_string(line) + ": " + why;
        return c;
    };
    auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'A' && ch <= 'F')
            return ch - 'A' + 10;
        if (ch >= 'a' && ch <= 'f')
            return ch - 'a' + 10;
        return -1;
    };
    uint32_t base = 0;
    bool end = false;
    size_t lineNo = 0, pos = 0;
    while (pos < text.size())
    {
        size_t next = text.find('\n', pos);
        if (next == std::string::npos)
            next = text.size();
        std::string line = text.substr(pos, next - pos);
        pos = next + 1;
        lineNo++;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        if (line.empty())
            continue;
        if (end)
            return fail(lineNo, "data after the end record");
        if (line[0] != ':' || line.size() < 11 || line.size() % 2 == 0)
            return fail(lineNo, "not an Intel HEX record");
        std::vector<uint8_t> rec;
        for (size_t i = 1; i + 1 < line.size(); i += 2)
        {
            int hi = nibble(line[i]), lo = nibble(line[i + 1]);
            if (hi < 0 || lo < 0)
                return fail(lineNo, "not a hex digit");
            rec.push_back((uint8_t)(hi << 4 | lo));
        }
        if (rec.size() != rec[0] + 5u)
            return fail(lineNo, "wrong record length");
        uint8_t sum = 0;
        for (uint8_t b : rec)
            sum += b;
        if (sum)
            return fail(lineNo, "checksum does not match: the file is damaged");
        uint32_t offset = rec[1] << 8 | rec[2];
        switch (rec[3])
        {
        case 0x00:
            for (uint32_t i = 0; i < rec[0]; i++)
            {
                uint32_t a = base + offset + i;
                if (a >= kFlashSize)
                    return fail(lineNo, "data outside of the 1 MB flash: this is not an Original Tracker firmware");
                image[a] = rec[4 + i];
                used[a] = true;
                c.bytes++;
            }
            break;
        case 0x01:
            end = true;
            break;
        case 0x02:
            if (rec[0] != 2)
                return fail(lineNo, "wrong segment record");
            base = (uint32_t)(rec[4] << 8 | rec[5]) << 4;
            break;
        case 0x04:
            if (rec[0] != 2)
                return fail(lineNo, "wrong address record");
            base = (uint32_t)(rec[4] << 8 | rec[5]) << 16;
            break;
        case 0x03:
        case 0x05:
            break; // start address: the chip starts from its vector table anyway
        default:
            return fail(lineNo, "unknown record type");
        }
    }
    if (!end)
        return fail(lineNo, "the end record is missing: the file is cut off");
    if (!c.bytes)
        return fail(lineNo, "no data");
    auto word = [&](uint32_t a) { return image[a] | image[a + 1] << 8 | image[a + 2] << 16 | (uint32_t)image[a + 3] << 24; };
    if (!std::all_of(used.begin(), used.begin() + 8, [](bool b) { return b; }))
        return fail(lineNo, "no vector table at address 0");
    c.stack = word(0);
    c.reset = word(4);
    // SRAM of the MK66: 0x1FFF0000 to 0x2002FFFF; the stack starts at most at the top.
    if (c.stack <= 0x1FFF0000 || c.stack > 0x20030000 || (c.stack & 3))
        return fail(lineNo, "the start stack does not point into the RAM of the MK66");
    if (!(c.reset & 1) || (c.reset & ~1u) >= kFlashSize || !used[c.reset & ~1u])
        return fail(lineNo, "the start address does not point to code in the flash");
    // Flash configuration field 0x400-0x40F; FSEC at 0x40C, SEC bits 1:0 = 10 means unsecured.
    if (used[0x40C])
    {
        c.flashSecurity = image[0x40C];
        if ((c.flashSecurity & 3) != 2)
            return fail(lineNo, "the image would secure the MK66 chip (FSEC " + std::to_string(c.flashSecurity) +
                                    "); it is not written");
    }
    c.ok = true;
    return c;
}

std::string suggestFirmwareName(const std::string& fileName)
{
    if (isWritableFirmwareName(fileName))
        return fileName;
    std::string stem = fs::path(widen(fileName)).stem().empty() ? fileName : narrow(fs::path(widen(fileName)).stem().wstring());
    std::string clean;
    for (char ch : stem)
        clean += std::isalnum((unsigned char)ch) || ch == '.' || ch == '_' || ch == '-' ? ch : '_';
    std::string lower = clean;
    for (char& ch : lower)
        ch = (char)std::tolower((unsigned char)ch);
    // "polyendtracker_x" or "PolyendTracker-x" keep their rest; the prefix gets its exact spelling.
    for (const char* prefix : { "polyendtracker", "polyendtrac" })
        if (lower.starts_with(prefix))
        {
            clean = clean.substr(strlen(prefix));
            break;
        }
    while (!clean.empty() && (clean[0] == '_' || clean[0] == '-' || clean[0] == '.'))
        clean.erase(0, 1);
    if (clean.empty())
        clean = "firmware";
    const std::string prefix = "PolyendTracker_", suffix = ".ptf";
    size_t room = kMaxFirmwareName - prefix.size() - suffix.size();
    if (clean.size() > room)
    {
        // The end holds the version. A word cut in half is left out.
        bool midWord = std::isalnum((unsigned char)clean[clean.size() - room - 1]);
        clean = clean.substr(clean.size() - room);
        if (midWord)
            if (size_t gap = clean.find_first_of("_-"); gap != std::string::npos)
                clean.erase(0, gap);
    }
    while (!clean.empty() && (clean[0] == '_' || clean[0] == '-' || clean[0] == '.'))
        clean.erase(0, 1);
    return prefix + clean + suffix;
}

//---------------------------------------------------------------- the card

std::vector<std::string> listUpdateFiles(const fs::path& root)
{
    std::vector<std::string> names;
    std::error_code e;
    QuietErrors quiet;
    for (fs::directory_iterator it(root / L"Firmware", e), stop; !e && it != stop; it.increment(e))
    {
        std::string name = narrow(it->path().filename().wstring());
        if (it->is_regular_file(e) && isUpdateFileName(name))
            names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    return names;
}

static bool readFile(const fs::path& path, std::string& data)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool sameFileOnCard(const fs::path& root, const std::string& name, const std::string& data)
{
    std::string old;
    return readFile(root / L"Firmware" / widen(name), old) && old == data;
}

// Reads a file past the cache of Windows, straight from the medium.
static bool readFromMedium(const fs::path& path, std::string& data, std::string& error)
{
    Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!f.ok())
    {
        error = "cannot read back " + narrow(path.wstring()) + ": " + lastError();
        return false;
    }
    constexpr DWORD kChunk = 1 << 16; // a multiple of every sector size
    void* raw = VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); // page aligned
    if (!raw)
    {
        error = "no memory to read back";
        return false;
    }
    data.clear();
    for (;;)
    {
        DWORD got = 0;
        if (!ReadFile(f.h, raw, kChunk, &got, nullptr))
        {
            error = "cannot read back " + narrow(path.wstring()) + ": " + lastError();
            VirtualFree(raw, 0, MEM_RELEASE);
            return false;
        }
        data.append((const char*)raw, got);
        if (got < kChunk)
            break;
    }
    VirtualFree(raw, 0, MEM_RELEASE);
    return true;
}

bool writeFirmwareFile(const fs::path& root, const std::string& name, const std::string& data, std::string& error)
{
    QuietErrors quiet;
    if (!isWritableFirmwareName(name))
    {
        error = "\"" + name + "\" is not a name the Tracker takes";
        return false;
    }
    std::error_code e;
    fs::path folder = root / L"Firmware";
    fs::create_directories(folder, e);
    if (!fs::is_directory(folder, e))
    {
        error = "cannot create " + narrow(folder.wstring());
        return false;
    }
    // The temporary name does not end in ".ptf", so the Tracker never lists a half file.
    fs::path part = folder / widen("~" + name + ".part"), target = folder / widen(name);
    {
        Handle f(CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
        if (!f.ok())
        {
            error = "cannot create " + narrow(part.wstring()) + ": " + lastError();
            return false;
        }
        size_t done = 0;
        while (done < data.size())
        {
            DWORD n = (DWORD)std::min<size_t>(data.size() - done, 1 << 20), wrote = 0;
            if (!WriteFile(f.h, data.data() + done, n, &wrote, nullptr) || wrote != n)
            {
                error = "writing failed: " + lastError();
                CloseHandle(f.h);
                f.h = INVALID_HANDLE_VALUE;
                DeleteFileW(part.c_str());
                return false;
            }
            done += n;
        }
        if (!FlushFileBuffers(f.h))
        {
            error = "flushing failed: " + lastError();
            CloseHandle(f.h);
            f.h = INVALID_HANDLE_VALUE;
            DeleteFileW(part.c_str());
            return false;
        }
    }
    std::string back;
    if (!readFromMedium(part, back, error) || back != data)
    {
        if (error.empty())
            error = "the file on the card differs from the firmware after writing: the card may be damaged";
        DeleteFileW(part.c_str());
        return false;
    }
    if (!MoveFileExW(part.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        error = "cannot rename the written file: " + lastError();
        DeleteFileW(part.c_str());
        return false;
    }
    if (!readFromMedium(target, back, error) || back != data)
    {
        if (error.empty())
            error = "the firmware file on the card differs after renaming";
        return false;
    }
    return true;
}

//---------------------------------------------------------------- Windows drives

std::string TrackerDrive::describe() const
{
    std::string s = narrow(std::wstring{ letter, L':' });
    std::string what = tracker ? "Polyend Tracker (USB Storage)" : trim(vendor + " " + product);
    if (!what.empty())
        s += " " + what;
    if (!label.empty())
        s += " [" + label + "]";
    return s;
}

static bool askDevice(wchar_t letter, std::string& vendor, std::string& product)
{
    Handle v(CreateFileW(volumePath(letter).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                         nullptr));
    if (!v.ok())
        return false;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    alignas(8) uint8_t buffer[1024] = {};
    DWORD got = 0;
    if (!DeviceIoControl(v.h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, buffer, sizeof buffer, &got, nullptr))
        return false;
    auto* d = (STORAGE_DEVICE_DESCRIPTOR*)buffer;
    auto field = [&](DWORD offset) {
        return offset && offset < got ? trim(std::string((const char*)buffer + offset,
                                                         strnlen((const char*)buffer + offset, got - offset)))
                                      : std::string();
    };
    vendor = field(d->VendorIdOffset);
    product = field(d->ProductIdOffset);
    return true;
}

std::vector<TrackerDrive> findTrackerDrives()
{
    QuietErrors quiet;
    std::vector<TrackerDrive> drives;
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++)
    {
        if (!(mask & (1u << i)))
            continue;
        TrackerDrive d;
        d.letter = (wchar_t)(L'A' + i);
        if (towupper(system[0]) == d.letter)
            continue; // never the Windows drive
        std::wstring root{ d.letter, L':', L'\\' };
        UINT type = GetDriveTypeW(root.c_str());
        if (type != DRIVE_REMOVABLE && type != DRIVE_FIXED)
            continue;
        askDevice(d.letter, d.vendor, d.product);
        d.tracker = d.vendor == "Polyend" && d.product.starts_with("Tracker");
        wchar_t label[MAX_PATH + 1] = {}, fileSystem[MAX_PATH + 1] = {};
        if (!GetVolumeInformationW(root.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, fileSystem, MAX_PATH))
            continue; // no medium
        d.label = narrow(label);
        std::error_code e;
        for (const wchar_t* folder : { L"Firmware", L"Projects", L"Workspace" })
            d.trackerCard |= fs::is_directory(fs::path(root) / folder, e);
        if (!d.tracker && !(type == DRIVE_REMOVABLE && d.trackerCard))
            continue;
        ULARGE_INTEGER free{};
        if (GetDiskFreeSpaceExW(root.c_str(), &free, nullptr, nullptr))
            d.freeBytes = free.QuadPart;
        drives.push_back(d);
    }
    // Trackers first.
    std::stable_sort(drives.begin(), drives.end(), [](const TrackerDrive& a, const TrackerDrive& b) { return a.tracker > b.tracker; });
    return drives;
}

// The device node of the disk that holds the volume, found by its disk number.
static DEVINST diskDevice(DWORD diskNumber)
{
    HDEVINFO set = SetupDiGetClassDevsW(&kDiskInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return 0;
    DEVINST found = 0;
    SP_DEVICE_INTERFACE_DATA item{};
    item.cbSize = sizeof item;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, nullptr, &kDiskInterface, i, &item); i++)
    {
        DWORD size = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &item, nullptr, 0, &size, nullptr);
        std::vector<uint8_t> buffer(size);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buffer.data();
        detail->cbSize = sizeof *detail;
        SP_DEVINFO_DATA info{};
        info.cbSize = sizeof info;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &item, detail, size, nullptr, &info))
            continue;
        Handle disk(CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        STORAGE_DEVICE_NUMBER number{};
        DWORD got = 0;
        if (disk.ok() && DeviceIoControl(disk.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof number, &got, nullptr) &&
            number.DeviceNumber == diskNumber)
            found = info.DevInst;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

bool ejectDrive(const TrackerDrive& drive, std::string& error)
{
    QuietErrors quiet;
    DWORD diskNumber = ~0u;
    {
        Handle v(CreateFileW(volumePath(drive.letter).c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!v.ok())
        {
            error = "cannot open the drive: " + lastError();
            return false;
        }
        DWORD got = 0;
        FlushFileBuffers(v.h);
        bool locked = false;
        for (int i = 0; i < 20 && !locked; i++)
        {
            locked = DeviceIoControl(v.h, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &got, nullptr);
            if (!locked)
                Sleep(100);
        }
        if (!locked)
        {
            error = "another program still uses the drive (an Explorer window or a virus scanner, for example)";
            return false;
        }
        STORAGE_DEVICE_NUMBER number{};
        if (DeviceIoControl(v.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof number, &got, nullptr))
            diskNumber = number.DeviceNumber;
        if (!DeviceIoControl(v.h, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &got, nullptr))
        {
            error = "cannot unmount the drive: " + lastError();
            return false;
        }
        PREVENT_MEDIA_REMOVAL allow{ FALSE };
        DeviceIoControl(v.h, IOCTL_STORAGE_MEDIA_REMOVAL, &allow, sizeof allow, nullptr, 0, &got, nullptr);
        DeviceIoControl(v.h, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &got, nullptr);
    }
    if (!drive.tracker || diskNumber == ~0u)
        return true; // a card reader stays; its medium is out and all data is on the card
    // The Tracker leaves like with "Safely remove hardware": first its USB device, else the disk.
    DEVINST disk = diskDevice(diskNumber), parent = 0;
    if (!disk)
        return true;
    for (DEVINST node : { (CM_Get_Parent(&parent, disk, 0) == CR_SUCCESS ? parent : 0), disk })
    {
        if (!node)
            continue;
        PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
        wchar_t vetoName[MAX_PATH] = {};
        if (CM_Request_Device_EjectW(node, &veto, vetoName, MAX_PATH, 0) == CR_SUCCESS && veto == PNP_VetoTypeUnknown)
            return true;
    }
    return true; // unmounted already: the data is safe even if Windows keeps showing the device
}
