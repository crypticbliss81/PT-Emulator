// The firmware folder with one folder per kind of firmware; see firmware_library.h.
#include "firmware_library.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace
{
constexpr const char* kSourcesFile = "sources.ini"; // "<file name>=<original path>"

std::string utf8(const fs::path& p)
{
    std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path fromUtf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

// The data bytes of an Intel HEX file in file order, or the file itself.
std::string firmwareBytes(const fs::path& file)
{
    std::ifstream f(file, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.empty() || text[0] != ':')
        return text;
    auto nibble = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0;
    };
    auto hex = [&](size_t at) { return nibble(text[at]) << 4 | nibble(text[at + 1]); };
    std::string data;
    data.reserve(text.size() / 2);
    for (size_t pos = 0; (pos = text.find(':', pos)) != std::string::npos && pos + 11 <= text.size(); pos++)
    {
        int count = hex(pos + 1), type = hex(pos + 7);
        if (type == 0 && pos + 9 + (size_t)count * 2 <= text.size())
        {
            for (int i = 0; i < count; i++)
                data.push_back((char)hex(pos + 9 + i * 2));
            pos += 8 + (size_t)count * 2;
        }
    }
    return data;
}

// "OpenTracker 2.2.8" somewhere in the image: the version after the name
std::string versionAfter(const std::string& bytes, const std::string& kName)
{
    for (size_t at = bytes.find(kName); at != std::string::npos; at = bytes.find(kName, at + 1))
    {
        size_t p = at + kName.size(), end = p;
        int dots = 0;
        while (end < bytes.size() && (std::isdigit((unsigned char)bytes[end]) || (bytes[end] == '.' && end > p)))
            dots += bytes[end++] == '.';
        if (dots >= 1 && std::isdigit((unsigned char)bytes[end - 1]))
            return bytes.substr(p, end - p);
    }
    return {};
}

bool sameFile(const fs::path& a, const fs::path& b)
{
    std::error_code e;
    return fs::equivalent(a, b, e);
}

// The library folder that holds a file directly in one of its family folders
bool inLibrary(const fs::path& library, const fs::path& file)
{
    return sameFile(file.parent_path().parent_path(), library);
}

std::string folderName(std::string name)
{
    for (char& c : name)
        if (std::string("<>:\"/\\|?*").find(c) != std::string::npos || (unsigned char)c < 32)
            c = '_';
    while (!name.empty() && (name.back() == ' ' || name.back() == '.'))
        name.pop_back();
    return name.empty() ? "Unknown firmware" : name;
}

std::map<std::string, std::string> readSources(const fs::path& folder)
{
    std::map<std::string, std::string> m;
    std::ifstream f(folder / kSourcesFile);
    std::string line;
    while (std::getline(f, line))
        if (size_t eq = line.find('='); eq != std::string::npos)
            m[line.substr(0, eq)] = line.substr(eq + 1);
    return m;
}
void writeSources(const fs::path& folder, const std::map<std::string, std::string>& m)
{
    std::ofstream f(folder / kSourcesFile);
    for (auto& [name, path] : m)
        f << name << '=' << path << '\n';
}
} // namespace

// name: the file name without its extension; bytes: the image data
static FirmwareInfo identifyData(const std::string& name, const std::string& bytes)
{
    FirmwareInfo info;
    std::string lname = lower(name);
    std::smatch m;
    static const std::regex kDotted(R"((\d+)[._](\d+)[._](\d+))");
    static const std::regex kCompact(R"([vV](\d)(\d)(\d)\b)");
    // OpenTracker names itself in the image
    if (std::string v = versionAfter(bytes, "OpenTracker "); !v.empty())
    {
        info.family = "OpenTracker";
        info.version = v;
        return info;
    }
    if (std::regex_search(name, m, kDotted))
        info.version = m[1].str() + "." + m[2].str() + "." + m[3].str();
    else if (std::regex_search(name, m, kCompact))
        info.version = m[1].str() + "." + m[2].str() + "." + m[3].str();
    static const std::regex kCe(R"((^|[_\-\s])ce($|[_\-\s\d]))");
    if (std::regex_search(lname, kCe))
        info.family = "Polyend Tracker CE";
    else if (lname.starts_with("polyendtracker") || lname.starts_with("polyend_tracker"))
        info.family = "Polyend Tracker";
    else
    {
        // The file name without its version
        std::string rest = std::regex_replace(name, kDotted, "");
        rest = std::regex_replace(rest, kCompact, "");
        while (!rest.empty() && std::string(" _-.").find(rest.back()) != std::string::npos)
            rest.pop_back();
        info.family = rest.empty() ? "Unknown firmware" : rest;
    }
    return info;
}

// Reading a firmware takes a while, so the answer is kept until the file changes.
FirmwareInfo identifyFirmware(const fs::path& file)
{
    struct Known
    {
        uintmax_t size;
        fs::file_time_type time;
        FirmwareInfo info;
    };
    static std::map<fs::path, Known> cache;
    static std::mutex lock;
    std::error_code e;
    uintmax_t size = fs::file_size(file, e);
    fs::file_time_type time = fs::last_write_time(file, e);
    fs::path key = fs::absolute(file, e);
    {
        std::lock_guard guard(lock);
        auto it = cache.find(key);
        if (it != cache.end() && it->second.size == size && it->second.time == time)
            return it->second.info;
    }
    FirmwareInfo info = identifyData(utf8(file.stem()), firmwareBytes(file));
    std::lock_guard guard(lock);
    cache[key] = { size, time, info };
    return info;
}

std::string firmwareLabel(const fs::path& file)
{
    FirmwareInfo info = identifyFirmware(file);
    return info.version.empty() ? info.family + " (" + utf8(file.filename()) + ")" : info.family + " " + info.version;
}

std::vector<LibraryEntry> listLibrary(const fs::path& library)
{
    std::vector<LibraryEntry> list;
    std::error_code e;
    for (const auto& folder : fs::directory_iterator(library, e))
    {
        if (!folder.is_directory(e))
            continue;
        for (const auto& item : fs::directory_iterator(folder.path(), e))
        {
            std::string ext = lower(utf8(item.path().extension()));
            if (item.is_regular_file(e) && (ext == ".ptf" || ext == ".hex"))
            {
                LibraryEntry entry{ item.path(), identifyFirmware(item.path()), {} };
                entry.info.family = utf8(folder.path().filename()); // the folder name counts, it may be renamed
                entry.label = entry.info.family + (entry.info.version.empty() ? "" : " " + entry.info.version);
                list.push_back(std::move(entry));
            }
        }
    }
    std::sort(list.begin(), list.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
        return std::tie(a.info.family, a.info.version, a.file) < std::tie(b.info.family, b.info.version, b.file);
    });
    // Two files of the same version get their names added.
    for (size_t i = 0; i < list.size(); i++)
        for (size_t j = 0; j < list.size(); j++)
            if (i != j && list[i].info.family == list[j].info.family && list[i].info.version == list[j].info.version)
            {
                list[i].label = list[i].info.family + " " + list[i].info.version + " (" + utf8(list[i].file.filename()) + ")";
                break;
            }
    return list;
}

fs::path importFirmware(const fs::path& library, const fs::path& source, std::string& error)
{
    std::error_code e;
    if (inLibrary(library, source))
        return source;
    FirmwareInfo info = identifyFirmware(source);
    fs::path folder = library / fromUtf8(folderName(info.family));
    fs::create_directories(folder, e);
    fs::path target = folder / source.filename();
    if (!sameFile(source, target) && !fs::copy_file(source, target, fs::copy_options::overwrite_existing, e))
    {
        error = "Cannot copy " + utf8(source) + " to " + utf8(target) + ": " + e.message();
        return {};
    }
    auto sources = readSources(folder);
    sources[utf8(target.filename())] = utf8(fs::absolute(source, e));
    writeSources(folder, sources);
    return target;
}

fs::path storeFirmwareImage(const fs::path& library, const std::string& fileName, const std::string& hexText,
                            std::string& error)
{
    // The same conversion as for files: HEX text to bytes, for the version text
    std::string bytes;
    std::string name = fileName;
    if (size_t dot = name.rfind('.'); dot != std::string::npos)
        name.resize(dot);
    std::istringstream in(hexText);
    std::string line;
    auto nibble = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0;
    };
    while (std::getline(in, line))
        if (line.size() >= 11 && line[0] == ':' && line[7] == '0' && line[8] == '0')
        {
            int count = nibble(line[1]) << 4 | nibble(line[2]);
            for (int i = 0; i < count && 9 + i * 2 + 1 < (int)line.size(); i++)
                bytes.push_back((char)(nibble(line[9 + i * 2]) << 4 | nibble(line[10 + i * 2])));
        }
    FirmwareInfo info = identifyData(name, bytes);
    std::error_code e;
    fs::path folder = library / fromUtf8(folderName(info.family));
    fs::create_directories(folder, e);
    fs::path target = folder / fromUtf8(folderName(fileName));
    std::ofstream f(target, std::ios::binary);
    f << hexText;
    f.close();
    if (!f)
    {
        error = "Cannot write " + utf8(target);
        return {};
    }
    return target;
}

fs::path newerBuild(const fs::path& library, const fs::path& file)
{
    if (!inLibrary(library, file))
        return {};
    auto sources = readSources(file.parent_path());
    auto it = sources.find(utf8(file.filename()));
    if (it == sources.end())
        return {};
    fs::path source = fromUtf8(it->second);
    std::error_code e;
    if (!fs::is_regular_file(source, e) || sameFile(source, file))
        return {};
    bool changed = fs::file_size(source, e) != fs::file_size(file, e) ||
                   fs::last_write_time(source, e) > fs::last_write_time(file, e);
    return changed ? source : fs::path();
}

bool refreshFirmware(const fs::path& library, const fs::path& file)
{
    fs::path source = newerBuild(library, file);
    std::error_code e;
    return !source.empty() && fs::copy_file(source, file, fs::copy_options::overwrite_existing, e);
}

fs::path eepromFor(const fs::path& library, const fs::path& file)
{
    return inLibrary(library, file) ? file.parent_path() / "eeprom.bin" : fs::path();
}
