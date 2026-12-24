// FAT32 on the emulated card: read for the bootloader chip and the copy onto a
// real Tracker, written for samples dropped onto the window; see cardfs.h.
#include "cardfs.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <ctime>

namespace
{
struct Volume
{
    SdCard& card;
    uint32_t sectorsPerCluster = 0, fatStart = 0, dataStart = 0, rootCluster = 0;
    uint32_t fatCount = 0, fatSize = 0, fsInfo = 0, clusterCount = 0;

    explicit Volume(SdCard& c) : card(c) {}

    static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
    static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

    bool mount(std::string& error)
    {
        uint8_t b[512];
        if (!card.peek(0, b))
        {
            error = "no SD card";
            return false;
        }
        uint32_t start = 0;
        // A partition table, unless block 0 is the boot sector itself
        if (b[510] == 0x55 && b[511] == 0xAA && !(b[0] == 0xEB || b[0] == 0xE9))
        {
            for (int i = 0; i < 4 && !start; i++)
            {
                const uint8_t* e = b + 446 + i * 16;
                if (e[4] == 0x0B || e[4] == 0x0C)
                    start = le32(e + 8);
            }
            if (!start || !card.peek(start, b))
            {
                error = "no FAT32 partition on the card";
                return false;
            }
        }
        if (le16(b + 11) != 512 || !b[13] || le16(b + 17) != 0 || !le32(b + 36))
        {
            error = "the card is not formatted as FAT32";
            return false;
        }
        sectorsPerCluster = b[13];
        fatStart = start + le16(b + 14);
        dataStart = fatStart + b[16] * le32(b + 36);
        rootCluster = le32(b + 44);
        fatCount = b[16];
        fatSize = le32(b + 36);
        fsInfo = le16(b + 48) ? start + le16(b + 48) : 0;
        uint32_t total = le16(b + 19) ? le16(b + 19) : le32(b + 32);
        clusterCount = total > dataStart - start ? (total - (dataStart - start)) / sectorsPerCluster : 0;
        return true;
    }
    uint32_t next(uint32_t cluster)
    {
        uint8_t b[512];
        if (!card.peek(fatStart + cluster / 128, b))
            return 0x0FFFFFFF;
        return le32(b + (cluster % 128) * 4) & 0x0FFFFFFF;
    }
    uint32_t firstBlock(uint32_t cluster) const { return dataStart + (cluster - 2) * sectorsPerCluster; }
    // Calls f for every cluster of a chain until it returns false; reads no data.
    template <typename F> void clusters(uint32_t cluster, F f)
    {
        for (int guard = 0; cluster >= 2 && cluster < 0x0FFFFFF8 && guard < 1 << 22; guard++)
        {
            if (!f(cluster))
                return;
            cluster = next(cluster);
        }
    }
    // Calls f for every sector of a cluster chain until it returns false.
    template <typename F> bool chain(uint32_t cluster, F f)
    {
        for (int guard = 0; cluster >= 2 && cluster < 0x0FFFFFF8 && guard < 1 << 22; guard++)
        {
            for (uint32_t s = 0; s < sectorsPerCluster; s++)
            {
                uint8_t b[512];
                if (!card.peek(dataStart + (cluster - 2) * sectorsPerCluster + s, b) || !f(b))
                    return false;
            }
            cluster = next(cluster);
        }
        return true;
    }
    bool list(uint32_t cluster, std::vector<CardEntry>& out)
    {
        std::u16string longName;
        bool end = false;
        chain(cluster, [&](const uint8_t* b) {
            for (int i = 0; i < 512; i += 32)
            {
                const uint8_t* e = b + i;
                if (e[0] == 0)
                {
                    end = true;
                    return false;
                }
                if (e[0] == 0xE5)
                {
                    longName.clear();
                    continue;
                }
                if (e[11] == 0x0F) // a piece of a long name, last piece first
                {
                    static const int kAt[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                    std::u16string part;
                    for (int k : kAt)
                    {
                        char16_t c = (char16_t)le16(e + k);
                        if (c == 0 || c == 0xFFFF)
                            break;
                        part += c;
                    }
                    longName = (e[0] & 0x40) ? part : part + longName;
                    continue;
                }
                if (e[11] & 0x08) // volume label
                {
                    longName.clear();
                    continue;
                }
                CardEntry entry;
                if (!longName.empty())
                    for (char16_t c : longName)
                        entry.name += c < 128 ? (char)c : '?';
                else
                {
                    auto part = [&](int from, int n, bool lowerCase) {
                        std::string s;
                        for (int k = from; k < from + n && e[k] != ' '; k++)
                            s += lowerCase ? (char)std::tolower(e[k]) : (char)e[k];
                        return s;
                    };
                    entry.name = part(0, 8, e[12] & 0x08);
                    std::string ext = part(8, 3, e[12] & 0x10);
                    if (!ext.empty())
                        entry.name += "." + ext;
                }
                longName.clear();
                entry.folder = e[11] & 0x10;
                entry.size = le32(e + 28);
                entry.cluster = (uint32_t)le16(e + 20) << 16 | le16(e + 26);
                out.push_back(entry);
            }
            return true;
        });
        (void)end;
        return true;
    }
};

bool sameName(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i]))
            return false;
    return true;
}

// Finds the entry of a path; the root is a folder entry with the root cluster.
bool find(Volume& v, const std::string& path, CardEntry& found, std::string& error)
{
    found = CardEntry{ "/", true, 0, v.rootCluster };
    size_t pos = 0;
    while (pos < path.size())
    {
        while (pos < path.size() && path[pos] == '/')
            pos++;
        size_t end = path.find('/', pos);
        std::string part = path.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? path.size() : end;
        if (part.empty())
            break;
        if (!found.folder)
        {
            error = path + ": not a folder";
            return false;
        }
        std::vector<CardEntry> entries;
        v.list(found.cluster ? found.cluster : v.rootCluster, entries);
        bool ok = false;
        for (const CardEntry& e : entries)
            if (sameName(e.name, part))
            {
                found = e;
                ok = true;
                break;
            }
        if (!ok)
        {
            error = path + " is not on the card";
            return false;
        }
    }
    return true;
}
} // namespace

bool listCardFolder(SdCard& card, const std::string& path, std::vector<CardEntry>& entries, std::string& error)
{
    Volume v(card);
    CardEntry folder;
    if (!v.mount(error) || !find(v, path, folder, error))
        return false;
    if (!folder.folder)
    {
        error = path + ": not a folder";
        return false;
    }
    entries.clear();
    return v.list(folder.cluster ? folder.cluster : v.rootCluster, entries);
}

bool readCardFile(SdCard& card, const std::string& path, std::vector<uint8_t>& data, std::string& error)
{
    Volume v(card);
    CardEntry file;
    if (!v.mount(error) || !find(v, path, file, error))
        return false;
    if (file.folder)
    {
        error = path + " is a folder";
        return false;
    }
    data.clear();
    data.reserve(file.size);
    v.chain(file.cluster, [&](const uint8_t* b) {
        size_t n = std::min<size_t>(512, file.size - data.size());
        data.insert(data.end(), b, b + n);
        return data.size() < file.size;
    });
    if (data.size() != file.size)
    {
        error = path + ": the file ends early on the card";
        return false;
    }
    return true;
}

//---------------------------------------------------------------- writing

namespace
{
void put16(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
void put32(uint8_t* p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}
constexpr uint32_t kEndOfChain = 0x0FFFFFFF;

struct Writer
{
    Volume& v;
    std::string& error;

    bool fail(const std::string& why)
    {
        error = why;
        return false;
    }
    bool io(bool ok) { return ok || fail("the card image cannot be written"); }

    // The same entry in every copy of the FAT; the top 4 bits are kept.
    bool setNext(uint32_t cluster, uint32_t value)
    {
        for (uint32_t f = 0; f < v.fatCount; f++)
        {
            uint32_t block = v.fatStart + f * v.fatSize + cluster / 128;
            uint8_t b[512];
            if (!io(v.card.peek(block, b)))
                return false;
            uint8_t* e = b + (cluster % 128) * 4;
            put32(e, (Volume::le32(e) & 0xF0000000) | (value & 0x0FFFFFFF));
            if (!io(v.card.poke(block, b)))
                return false;
        }
        return true;
    }
    // Free clusters from the start of the card, linked into one chain.
    bool allocate(uint32_t count, std::vector<uint32_t>& out)
    {
        out.clear();
        uint8_t b[512];
        uint32_t loaded = ~0u;
        for (uint32_t c = 2; c < v.clusterCount + 2 && out.size() < count; c++)
        {
            if (c / 128 != loaded)
            {
                loaded = c / 128;
                if (!io(v.card.peek(v.fatStart + loaded, b)))
                    return false;
            }
            if ((Volume::le32(b + (c % 128) * 4) & 0x0FFFFFFF) == 0)
                out.push_back(c);
        }
        if (out.size() < count)
            return fail("the SD card is full");
        for (size_t i = 0; i < out.size(); i++)
            if (!setNext(out[i], i + 1 < out.size() ? out[i + 1] : kEndOfChain))
                return false;
        // The free count is no longer known; FAT drivers count again.
        uint8_t info[512];
        if (v.fsInfo && v.card.peek(v.fsInfo, info) && Volume::le32(info) == 0x41615252 &&
            Volume::le32(info + 484) == 0x61417272)
        {
            put32(info + 488, 0xFFFFFFFF);
            if (!io(v.card.poke(v.fsInfo, info)))
                return false;
        }
        return true;
    }
    bool writeClusters(const std::vector<uint32_t>& chain, const uint8_t* data, size_t size)
    {
        size_t done = 0;
        for (uint32_t cluster : chain)
            for (uint32_t s = 0; s < v.sectorsPerCluster; s++)
            {
                uint8_t b[512] = {};
                if (done < size)
                    memcpy(b, data + done, std::min<size_t>(512, size - done));
                done += 512;
                if (!io(v.card.poke(v.firstBlock(cluster) + s, b)))
                    return false;
            }
        return true;
    }

    static void stamp(uint8_t* e)
    {
        time_t now = time(nullptr);
        tm t = *localtime(&now);
        uint32_t clock = t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec / 2;
        uint32_t date = std::max(0, t.tm_year - 80) << 9 | (t.tm_mon + 1) << 5 | t.tm_mday;
        put16(e + 14, clock);
        put16(e + 16, date);
        put16(e + 18, date);
        put16(e + 22, clock);
        put16(e + 24, date);
    }
    static void shortEntry(uint8_t* e, const uint8_t* brief, uint8_t attributes, uint32_t cluster, uint32_t size)
    {
        memset(e, 0, 32);
        memcpy(e, brief, 11);
        e[11] = attributes;
        stamp(e);
        put16(e + 20, cluster >> 16);
        put16(e + 26, cluster);
        put32(e + 28, size);
    }

    // The 8.3 names in a folder, to make a new one that is not there yet
    bool shortNames(uint32_t folder, std::vector<std::string>& names)
    {
        v.chain(folder, [&](const uint8_t* b) {
            for (int i = 0; i < 512; i += 32)
            {
                if (b[i] == 0)
                    return false;
                if (b[i] != 0xE5 && b[i + 11] != 0x0F)
                    names.emplace_back((const char*)b + i, 11);
            }
            return true;
        });
        return true;
    }
    bool makeShortName(uint32_t folder, const std::string& name, uint8_t brief[11])
    {
        auto fit = [](char c) -> char {
            c = (char)std::toupper((unsigned char)c);
            return std::isalnum((unsigned char)c) || strchr("$%'-_@~`!(){}^#&", c) ? c : 0;
        };
        size_t dot = name.rfind('.');
        std::string base, ext;
        for (size_t i = 0; i < (dot == std::string::npos ? name.size() : dot); i++)
            if (char c = fit(name[i]); c && base.size() < 6)
                base += c;
        if (dot != std::string::npos)
            for (size_t i = dot + 1; i < name.size(); i++)
                if (char c = fit(name[i]); c && ext.size() < 3)
                    ext += c;
        if (base.empty())
            base = "FILE";
        std::vector<std::string> taken;
        shortNames(folder, taken);
        for (int n = 1; n < 1000000; n++)
        {
            std::string tail = "~" + std::to_string(n);
            std::string s = base.substr(0, 8 - tail.size()) + tail;
            s.resize(8, ' ');
            s += ext;
            s.resize(11, ' ');
            if (std::find(taken.begin(), taken.end(), s) == taken.end())
            {
                memcpy(brief, s.data(), 11);
                return true;
            }
        }
        return fail("no short name is left in the folder");
    }

    // Puts the entries (long name pieces, then the short entry) into a free
    // run of a folder, which grows by a cluster when there is none.
    bool addEntries(uint32_t folder, const std::vector<std::array<uint8_t, 32>>& entries)
    {
        std::vector<std::pair<uint32_t, int>> run; // block and offset of free entries in a row
        uint32_t last = folder;
        bool ended = false;
        v.clusters(folder, [&](uint32_t cluster) {
            last = cluster;
            for (uint32_t s = 0; s < v.sectorsPerCluster && run.size() < entries.size(); s++)
            {
                uint8_t b[512];
                if (!v.card.peek(v.firstBlock(cluster) + s, b))
                    return false;
                for (int i = 0; i < 512 && run.size() < entries.size(); i += 32)
                {
                    if (ended || b[i] == 0 || b[i] == 0xE5)
                    {
                        ended |= b[i] == 0; // all behind the end are free
                        run.push_back({ v.firstBlock(cluster) + s, i });
                    }
                    else
                        run.clear();
                }
            }
            return run.size() < entries.size();
        });
        while (run.size() < entries.size())
        {
            std::vector<uint32_t> grown;
            if (!allocate(1, grown) || !writeClusters(grown, nullptr, 0) || !setNext(last, grown[0]))
                return false;
            last = grown[0];
            for (uint32_t s = 0; s < v.sectorsPerCluster; s++)
                for (int i = 0; i < 512; i += 32)
                    run.push_back({ v.firstBlock(last) + s, i });
        }
        for (size_t k = 0; k < entries.size(); k++)
        {
            uint8_t b[512];
            if (!io(v.card.peek(run[k].first, b)))
                return false;
            memcpy(b + run[k].second, entries[k].data(), 32);
            if (!io(v.card.poke(run[k].first, b)))
                return false;
        }
        return true;
    }
    // A name with its long name pieces in front of the short entry
    bool addNamed(uint32_t folder, const std::string& name, uint8_t attributes, uint32_t cluster, uint32_t size)
    {
        uint8_t brief[11];
        if (!makeShortName(folder, name, brief))
            return false;
        uint8_t sum = 0;
        for (int k = 0; k < 11; k++)
            sum = (uint8_t)((sum >> 1 | sum << 7) + brief[k]);
        uint32_t pieces = (uint32_t)(name.size() + 12) / 13;
        std::vector<std::array<uint8_t, 32>> entries(pieces + 1);
        for (uint32_t part = pieces; part > 0; part--)
        {
            static const uint8_t kOffsets[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
            uint8_t* e = entries[pieces - part].data();
            e[0] = (uint8_t)(part | (part == pieces ? 0x40 : 0));
            e[11] = 0x0F;
            e[13] = sum;
            for (int k = 0; k < 13; k++)
            {
                size_t pos = (part - 1) * 13 + k;
                put16(e + kOffsets[k], pos < name.size() ? (uint8_t)name[pos] : pos == name.size() ? 0 : 0xFFFF);
            }
        }
        shortEntry(entries[pieces].data(), brief, attributes, cluster, size);
        return addEntries(folder, entries);
    }
    bool makeFolder(uint32_t parent, const std::string& name, uint32_t& made)
    {
        std::vector<uint32_t> chain;
        if (!allocate(1, chain) || !writeClusters(chain, nullptr, 0))
            return false;
        made = chain[0];
        uint8_t b[512] = {};
        const uint8_t dot[11] = { '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
        const uint8_t dots[11] = { '.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
        shortEntry(b, dot, 0x10, made, 0);
        shortEntry(b + 32, dots, 0x10, parent == v.rootCluster ? 0 : parent, 0);
        return io(v.card.poke(v.firstBlock(made), b)) && addNamed(parent, name, 0x10, made, 0);
    }
};

bool plainName(const std::string& name)
{
    if (name.empty() || name.size() > 100 || name == "." || name == "..")
        return false;
    for (char c : name)
        if (c < 0x20 || c > 0x7E || strchr("/\\:*?\"<>|", c))
            return false;
    return true;
}
} // namespace

bool writeCardFile(SdCard& card, const std::string& folder, const std::string& name,
                   const std::vector<uint8_t>& data, std::string& path, std::string& error)
{
    Volume v(card);
    Writer w{ v, error };
    if (!v.mount(error))
        return false;
    if (!plainName(name))
        return w.fail(name + ": only plain letters, digits and signs can be put onto the card");

    // The folder, made where it is missing
    uint32_t at = v.rootCluster;
    std::string sofar;
    for (size_t pos = 0; pos < folder.size();)
    {
        size_t end = folder.find('/', pos);
        std::string part = folder.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? folder.size() : end + 1;
        if (part.empty())
            continue;
        if (!plainName(part))
            return w.fail(folder + ": not a folder name for the card");
        sofar += "/" + part;
        CardEntry found;
        std::string ignored;
        if (find(v, sofar, found, ignored))
        {
            if (!found.folder)
                return w.fail(sofar + " is a file on the card");
            at = found.cluster ? found.cluster : v.rootCluster;
        }
        else if (!w.makeFolder(at, part, at))
            return false;
    }

    // A free name, or the same file that is there already
    size_t dot = name.rfind('.');
    std::string stem = dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
    std::string ext = stem.size() == name.size() ? std::string() : name.substr(dot);
    std::string chosen;
    for (int n = 1; n < 1000 && chosen.empty(); n++)
    {
        std::string candidate = n == 1 ? name : stem + " " + std::to_string(n) + ext;
        CardEntry found;
        std::string ignored;
        if (!find(v, sofar + "/" + candidate, found, ignored))
        {
            chosen = candidate;
            break;
        }
        std::vector<uint8_t> there;
        if (!found.folder && readCardFile(card, sofar + "/" + candidate, there, ignored) && there == data)
        {
            path = sofar + "/" + candidate;
            return true; // dropped before
        }
    }
    if (chosen.empty())
        return w.fail(name + ": too many files of that name on the card");

    uint32_t bytesPerCluster = v.sectorsPerCluster * 512;
    std::vector<uint32_t> chain;
    if (!data.empty() &&
        (!w.allocate((uint32_t)((data.size() + bytesPerCluster - 1) / bytesPerCluster), chain) ||
         !w.writeClusters(chain, data.data(), data.size())))
        return false;
    if (!w.addNamed(at, chosen, 0x20, chain.empty() ? 0 : chain[0], (uint32_t)data.size()))
        return false;
    path = sofar + "/" + chosen;
    return true;
}