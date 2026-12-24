// Checks the firmware writer without a real Tracker: the image check, the file
// names, writing into a folder that stands in for the card, and the test run.
//   writer_test <empty work folder> <firmware files...>
#include "../src/firmware_probe.h"
#include "../src/firmware_rules.h"
#include "../src/firmware_writer.h"

#include <cstdio>
#include <fstream>

namespace fs = std::filesystem;

static std::string readText(const char* path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// One Intel HEX record with its checksum.
static std::string record(uint16_t address, uint8_t type, const std::vector<uint8_t>& data)
{
    std::vector<uint8_t> rec = { (uint8_t)data.size(), (uint8_t)(address >> 8), (uint8_t)address, type };
    rec.insert(rec.end(), data.begin(), data.end());
    uint8_t sum = 0;
    for (uint8_t b : rec)
        sum += b;
    rec.push_back((uint8_t)-sum);
    std::string s = ":";
    char hex[3];
    for (uint8_t b : rec)
    {
        snprintf(hex, sizeof hex, "%02X", b);
        s += hex;
    }
    return s + "\r\n";
}

// Puts records right before the end record.
static std::string beforeEnd(const std::string& image, const std::string& records)
{
    size_t end = image.rfind(":00000001FF");
    return image.substr(0, end) + records + image.substr(end);
}

int main(int argc, char** argv)
{
    if (argc < 3)
        return 2;
    fs::path card = fs::path(argv[1]) / "card";
    int failed = 0;
    auto check = [&](bool ok, const std::string& what) {
        printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
        failed += !ok;
    };

    // Real images pass the check and start in the emulator.
    for (int i = 2; i < argc; i++)
    {
        std::string image = readText(argv[i]);
        ImageCheck c = checkFirmwareImage(image);
        printf("%s: %zu bytes, stack %08X, start %08X, FSEC %02X %s\n", argv[i], c.bytes, c.stack, c.reset,
               c.flashSecurity, c.problem.c_str());
        check(c.ok, "image accepted");
        ProbeResult p = probeFirmware(image);
        printf("  test run: %llu display bytes, %llu faults %s\n", (unsigned long long)p.displayBytes,
               (unsigned long long)p.faults, p.problem.c_str());
        check(p.problem.empty(), "starts in the emulator");
    }

    // Damaged or foreign images are refused.
    std::string good = readText(argv[2]);
    {
        std::string bad = good;
        size_t at = bad.find('\n', 200) + 12; // a data digit of some record
        bad[at] = bad[at] == '0' ? '1' : '0';
        check(!checkFirmwareImage(bad).ok, "one changed digit is found by the checksum");
    }
    check(!checkFirmwareImage(good.substr(0, good.size() / 2)).ok, "a cut-off file is refused");
    check(!checkFirmwareImage(beforeEnd(good, record(0, 4, { 0x00, 0x10 }) + record(0, 0, { 1, 2, 3, 4 }))).ok,
          "data past 1 MB is refused (no Original Tracker image)");
    check(!checkFirmwareImage(beforeEnd(good, record(0, 4, { 0, 0 }) + record(0x40C, 0, { 0x00 }))).ok,
          "an image that secures the chip is refused");
    check(checkFirmwareImage(beforeEnd(good, record(0, 4, { 0, 0 }) + record(0x40C, 0, { 0xDE }))).ok,
          "an unsecured flash configuration is fine");
    check(!checkFirmwareImage("hello\n").ok, "text is refused");

    // A valid image that never switches the display on fails the test run.
    {
        std::string loop = record(0, 0, { 0x00, 0x00, 0x03, 0x20, 0x09, 0x00, 0x00, 0x00, 0xFE, 0xE7 }) +
                           record(0, 1, {});
        check(checkFirmwareImage(loop).ok, "a tiny endless loop is a valid image");
        check(!probeFirmware(loop, 1500).problem.empty(), "but its test run fails");
    }

    // Names the Tracker lists and its bootloader takes.
    struct
    {
        const char* in;
        const char* out;
    } names[] = {
        { "PolyendTracker_CE_1.1.1.ptf", "PolyendTracker_CE_1.1.1.ptf" },
        { "PolyendTrackerOTv228.ptf", "PolyendTrackerOTv228.ptf" },
        { "polyendtracker_ce_1.1.1.ptf", "PolyendTracker_ce_1.1.1.ptf" },
        { "MyTracker CE 9.9.9.ptf", "PolyendTracker_CE_9.9.9.ptf" },
        { "PolyendTracker_CE_1.1.1_with_a_long_name.ptf", "PolyendTracker_a_long_name.ptf" },
        { "fw.hex", "PolyendTracker_fw.ptf" },
    };
    for (auto& n : names)
    {
        std::string got = suggestFirmwareName(n.in);
        check(got == n.out && isWritableFirmwareName(got), std::string(n.in) + " -> " + got);
    }

    // Writing into a folder that stands in for the card.
    std::string error;
    check(listUpdateFiles(card).empty(), "empty card lists nothing");
    check(!writeFirmwareFile(card, "Firmware.ptf", good, error), "a name the Tracker would not list is refused");
    error.clear();
    check(writeFirmwareFile(card, "PolyendTracker_CE_1.1.1.ptf", good, error), "written " + error);
    check(sameFileOnCard(card, "PolyendTracker_CE_1.1.1.ptf", good), "the card holds the same bytes");
    std::string other = readText(argv[argc - 1]);
    error.clear();
    check(writeFirmwareFile(card, "PolyendTracker_CE_1.1.1.ptf", other, error), "overwritten " + error);
    check(sameFileOnCard(card, "PolyendTracker_CE_1.1.1.ptf", other), "the card holds the new bytes");
    check(writeFirmwareFile(card, "PolyendTrackerOTv228.ptf", other, error), "second firmware written");
    auto listed = listUpdateFiles(card);
    check(listed.size() == 2, "both are listed");
    size_t leftovers = 0;
    for (auto& f : fs::directory_iterator(card / "Firmware"))
        leftovers += f.path().extension() == ".part";
    check(!leftovers, "no temporary file stays");

    // Only shows what Windows has; nothing is written there.
    for (const TrackerDrive& d : findTrackerDrives())
        printf("drive: %s\n", d.describe().c_str());

    printf("%s\n", failed ? "TESTS FAILED" : "all tests passed");
    return failed;
}
