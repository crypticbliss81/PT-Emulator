// Builds FAT32 card images from a folder.
#include "sdcard.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <set>

namespace fs = std::filesystem;

namespace
{
constexpr uint32_t kPartition = 2048;      // first sector of the partition
constexpr uint32_t kReserved = 32;         // sectors before the first FAT
constexpr uint32_t kSectorsPerCluster = 8; // 4 KB
constexpr uint32_t kClusterBytes = kSectorsPerCluster * 512;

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
void putBig(uint8_t* p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++)
        p[i] = (uint8_t)(v >> ((bytes - 1 - i) * 8));
}

struct Builder
{
    FILE* f = nullptr;
    std::string error;
    uint32_t fatSectors = 0, clusters = 0, next = 2;
    std::vector<uint32_t> fat;
    uint16_t dosDate = 0, dosTime = 0;

    bool fail(const std::string& why)
    {
        if (error.empty())
            error = why;
        return false;
    }
    bool writeAt(uint64_t sector, const void* data, size_t bytes)
    {
        if (fseeko64(f, (int64_t)sector * 512, SEEK_SET) || fwrite(data, 1, bytes, f) != bytes)
            return fail("cannot write to the card image (disk full?)");
        return true;
    }
    uint64_t clusterSector(uint32_t c) const
    {
        return kPartition + kReserved + 2ull * fatSectors + (uint64_t)(c - 2) * kSectorsPerCluster;
    }
    // Files are laid out without fragmentation. Returns 0 when nothing is needed.
    bool allocate(uint64_t bytes, uint32_t& first)
    {
        uint64_t count = (bytes + kClusterBytes - 1) / kClusterBytes;
        first = 0;
        if (!count)
            return true;
        if (count > clusters + 2ull - next)
            return fail("the folder does not fit on the card");
        first = next;
        for (uint64_t i = 0; i < count; i++, next++)
            fat[next] = i + 1 == count ? 0x0FFFFFFF : next + 1;
        return true;
    }

    static bool plainShortName(const std::u16string& name, char (&out)[12])
    {
        memset(out, ' ', 11);
        out[11] = 0;
        size_t dot = name.find(u'.');
        size_t baseLength = std::min(dot, name.size());
        size_t extLength = dot == std::u16string::npos ? 0 : name.size() - dot - 1;
        if (!baseLength || baseLength > 8 || extLength > 3 || (dot != std::u16string::npos && !extLength))
            return false;
        auto valid = [](char16_t c) {
            return (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_' || c == u'-';
        };
        for (size_t i = 0; i < baseLength; i++)
        {
            if (!valid(name[i]))
                return false;
            out[i] = (char)name[i];
        }
        for (size_t i = 0; i < extLength; i++)
        {
            if (!valid(name[dot + 1 + i]))
                return false;
            out[8 + i] = (char)name[dot + 1 + i];
        }
        return true;
    }
    static void tailShortName(const std::u16string& name, std::set<std::string>& used, char (&out)[12])
    {
        auto pick = [](std::u16string_view part, size_t limit) {
            std::string s;
            for (char16_t c : part)
            {
                if (c == u' ' || c == u'.')
                    continue;
                if (c >= u'a' && c <= u'z')
                    c -= 32;
                bool ok = (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_' || c == u'-';
                if (s.size() < limit)
                    s += ok ? (char)c : '_';
            }
            return s;
        };
        std::u16string_view view = name;
        size_t dot = view.rfind(u'.');
        std::string base = pick(view.substr(0, dot), 8);
        std::string ext = dot == std::u16string_view::npos ? "" : pick(view.substr(dot + 1), 3);
        for (int n = 1;; n++)
        {
            std::string tail = "~" + std::to_string(n);
            std::string s = base.substr(0, 8 - tail.size()) + tail;
            s.resize(8, ' ');
            s += ext;
            s.resize(11, ' ');
            if (used.insert(s).second)
            {
                memcpy(out, s.c_str(), 12);
                return;
            }
        }
    }

    void shortEntry(uint8_t* e, const char* name, uint8_t attributes, uint32_t cluster, uint32_t size)
    {
        memcpy(e, name, 11);
        e[11] = attributes;
        put16(e + 14, dosTime);
        put16(e + 16, dosDate);
        put16(e + 18, dosDate);
        put16(e + 20, cluster >> 16);
        put16(e + 22, dosTime);
        put16(e + 24, dosDate);
        put16(e + 26, cluster);
        put32(e + 28, size);
    }

    bool copyFile(const fs::path& path, uint64_t size, uint32_t first)
    {
        FILE* in = _wfopen(path.c_str(), L"rb");
        if (!in)
            return fail("cannot read " + path.string());
        std::vector<uint8_t> buffer(1 << 20);
        uint64_t sector = first ? clusterSector(first) : 0, done = 0;
        bool ok = true;
        while (ok && done < size)
        {
            size_t n = (size_t)std::min<uint64_t>(buffer.size(), size - done);
            if (fread(buffer.data(), 1, n, in) != n)
                ok = fail("cannot read " + path.string());
            else
                ok = writeAt(sector + done / 512, buffer.data(), n);
            done += n;
        }
        fclose(in);
        return ok;
    }

    // The directory gets its clusters before its children do, because they refer to it.
    bool directory(const fs::path& path, uint32_t parent, bool root, uint32_t& first)
    {
        std::vector<fs::directory_entry> children;
        std::error_code ec;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory() || it->is_regular_file())
                children.push_back(*it);
        if (ec)
            return fail("cannot list " + path.string() + ": " + ec.message());
        std::sort(children.begin(), children.end());

        struct Name
        {
            std::u16string full;
            char brief[12];
            uint32_t longEntries;
        };
        std::vector<Name> names(children.size());
        std::set<std::string> used;
        size_t entries = root ? 1 : 2; // volume label or "." and ".."
        for (size_t i = 0; i < children.size(); i++)
        {
            Name& n = names[i];
            n.full = children[i].path().filename().u16string();
            n.longEntries = 0;
            if (plainShortName(n.full, n.brief))
                used.insert(n.brief);
            else
                n.longEntries = (uint32_t)(n.full.size() + 12) / 13;
            entries += n.longEntries + 1;
        }
        for (Name& n : names)
            if (n.longEntries)
                tailShortName(n.full, used, n.brief);

        if (!allocate((entries + 1) * 32, first))
            return false;
        std::vector<uint8_t> table(((entries + 1) * 32 + kClusterBytes - 1) / kClusterBytes * kClusterBytes, 0);
        uint8_t* e = table.data();
        if (root)
        {
            shortEntry(e, "PTEMU      ", 0x08, 0, 0);
            e += 32;
        }
        else
        {
            shortEntry(e, ".          ", 0x10, first, 0);
            shortEntry(e + 32, "..         ", 0x10, parent, 0);
            e += 64;
        }
        for (size_t i = 0; i < children.size(); i++)
        {
            const Name& n = names[i];
            uint32_t cluster = 0, size = 0;
            bool isDirectory = children[i].is_directory();
            if (isDirectory)
            {
                if (!directory(children[i].path(), root ? 0 : first, false, cluster))
                    return false;
            }
            else
            {
                uint64_t bytes = children[i].file_size();
                if (bytes > 0xFFFFFFFFull)
                    return fail(children[i].path().string() + " is too big for FAT32");
                size = (uint32_t)bytes;
                if (!allocate(size, cluster) || !copyFile(children[i].path(), size, cluster))
                    return false;
            }
            uint8_t sum = 0;
            for (int k = 0; k < 11; k++)
                sum = (uint8_t)((sum >> 1 | sum << 7) + (uint8_t)n.brief[k]);
            for (uint32_t part = n.longEntries; part > 0; part--, e += 32)
            {
                static const uint8_t kOffsets[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                e[0] = (uint8_t)(part | (part == n.longEntries ? 0x40 : 0));
                e[11] = 0x0F;
                e[13] = sum;
                for (int k = 0; k < 13; k++)
                {
                    size_t pos = (part - 1) * 13 + k;
                    put16(e + kOffsets[k], pos < n.full.size() ? n.full[pos] : pos == n.full.size() ? 0 : 0xFFFF);
                }
            }
            shortEntry(e, n.brief, isDirectory ? 0x10 : 0x20, cluster, size);
            e += 32;
        }
        return writeAt(clusterSector(first), table.data(), table.size());
    }

    bool vhdFooter(uint64_t bytes)
    {
        uint8_t v[512] = {};
        memcpy(v, "conectix", 8);
        putBig(v + 8, 2, 4);
        putBig(v + 12, 0x00010000, 4);
        putBig(v + 16, ~0ull, 8);
        putBig(v + 24, (uint64_t)time(nullptr) - 946684800, 4);
        memcpy(v + 28, "ptem", 4);
        putBig(v + 32, 0x00010000, 4);
        memcpy(v + 36, "Wi2k", 4);
        putBig(v + 40, bytes, 8);
        putBig(v + 48, bytes, 8);
        // Geometry as computed in the VHD specification
        uint64_t total = std::min<uint64_t>(bytes / 512, 65535ull * 16 * 255);
        uint64_t perTrack, heads, tracks;
        if (total >= 65535ull * 16 * 63)
        {
            perTrack = 255;
            heads = 16;
            tracks = total / perTrack;
        }
        else
        {
            perTrack = 17;
            tracks = total / perTrack;
            heads = std::max<uint64_t>((tracks + 1023) / 1024, 4);
            if (tracks >= heads * 1024 || heads > 16)
            {
                perTrack = 31;
                heads = 16;
                tracks = total / perTrack;
            }
            if (tracks >= heads * 1024)
            {
                perTrack = 63;
                heads = 16;
                tracks = total / perTrack;
            }
        }
        putBig(v + 56, tracks / heads, 2);
        v[58] = (uint8_t)heads;
        v[59] = (uint8_t)perTrack;
        putBig(v + 60, 2, 4); // fixed disk
        uint64_t id = (uint64_t)std::chrono::system_clock::now().time_since_epoch().count();
        putBig(v + 68, id, 8);
        putBig(v + 76, id * 0x9E3779B97F4A7C15ull, 8);
        uint32_t sum = 0;
        for (uint8_t b : v)
            sum += b;
        putBig(v + 64, ~sum, 4);
        return writeAt(bytes / 512, v, 512);
    }

    bool build(const fs::path& folder, uint32_t megabytes)
    {
        uint32_t total = megabytes * 2048;
        uint32_t partition = total - kPartition;
        clusters = (partition - kReserved) / kSectorsPerCluster;
        fatSectors = (clusters + 2 + 127) / 128;
        clusters = (partition - kReserved - 2 * fatSectors) / kSectorsPerCluster;
        fat.assign((size_t)fatSectors * 128, 0);
        fat[0] = 0x0FFFFFF8;
        fat[1] = 0x0FFFFFFF;

        time_t now = time(nullptr);
        tm t = *localtime(&now);
        dosDate = (uint16_t)((t.tm_year - 80) << 9 | (t.tm_mon + 1) << 5 | t.tm_mday);
        dosTime = (uint16_t)(t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec / 2);

        // The footer goes first: it sets the final size of the file.
        uint32_t root;
        if (!vhdFooter((uint64_t)total * 512) || !directory(folder, 0, true, root))
            return false;

        uint8_t mbr[512] = {};
        put32(mbr + 440, (uint32_t)now);
        uint8_t* p = mbr + 446;
        p[1] = p[5] = 0xFE;
        p[2] = p[3] = p[6] = p[7] = 0xFF;
        p[4] = 0x0C; // FAT32 with LBA
        put32(p + 8, kPartition);
        put32(p + 12, partition);
        put16(mbr + 510, 0xAA55);

        uint8_t boot[512] = { 0xEB, 0x58, 0x90 };
        memcpy(boot + 3, "MSDOS5.0", 8);
        put16(boot + 11, 512);
        boot[13] = kSectorsPerCluster;
        put16(boot + 14, kReserved);
        boot[16] = 2;
        boot[21] = 0xF8;
        put16(boot + 24, 63);
        put16(boot + 26, 255);
        put32(boot + 28, kPartition);
        put32(boot + 32, partition);
        put32(boot + 36, fatSectors);
        put32(boot + 44, root);
        put16(boot + 48, 1); // FSInfo
        put16(boot + 50, 6); // backup boot sector
        boot[64] = 0x80;
        boot[66] = 0x29;
        put32(boot + 67, (uint32_t)now);
        memcpy(boot + 71, "PTEMU      FAT32   ", 19);
        put16(boot + 510, 0xAA55);

        uint8_t info[512] = {};
        put32(info, 0x41615252);
        put32(info + 484, 0x61417272);
        put32(info + 488, clusters + 2 - next);
        put32(info + 492, next);
        put32(info + 508, 0xAA550000);

        size_t fatBytes = (size_t)fatSectors * 512;
        return writeAt(0, mbr, 512) && writeAt(kPartition, boot, 512) && writeAt(kPartition + 1, info, 512) &&
               writeAt(kPartition + 6, boot, 512) && writeAt(kPartition + 7, info, 512) &&
               writeAt(kPartition + kReserved, fat.data(), fatBytes) &&
               writeAt(kPartition + kReserved + fatSectors, fat.data(), fatBytes);
    }
};
} // namespace

bool createCardImage(const std::string& folder, const std::string& image, uint32_t megabytes, std::string& error)
{
    // FAT32 needs at least 65525 clusters; FAT sector numbers limit the other end.
    if (megabytes < 300 || megabytes > 65536)
    {
        error = "the card size has to be between 300 and 65536 MB";
        return false;
    }
    if (!fs::is_directory(folder))
    {
        error = folder + " is not a folder";
        return false;
    }
    if (fs::exists(image))
    {
        error = image + " exists already";
        return false;
    }
    Builder b;
    b.f = fopen(image.c_str(), "w+b");
    if (!b.f)
    {
        error = "cannot create " + image;
        return false;
    }
    bool ok = b.build(folder, megabytes);
    if (fclose(b.f) != 0 && ok)
        ok = b.fail("cannot finish the card image");
    if (!ok)
    {
        std::error_code ec;
        fs::remove(image, ec);
        error = b.error;
    }
    return ok;
}
