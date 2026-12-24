// Checks the firmware library: identifying, importing, listing and refreshing.
//   library_test <empty work folder> <firmware files...>
#include "../src/firmware_library.h"

#include <cstdio>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;

int main(int argc, char** argv)
{
    if (argc < 3)
        return 2;
    fs::path work = argv[1], library = work / "firmware";
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        failed += !ok;
    };
    for (int i = 2; i < argc; i++)
    {
        FirmwareInfo info = identifyFirmware(argv[i]);
        printf("%s -> family \"%s\", version \"%s\"\n", argv[i], info.family.c_str(), info.version.c_str());
        std::string error;
        fs::path in = importFirmware(library, argv[i], error);
        check(!in.empty() && fs::exists(in), "imported");
        check(in.parent_path().filename().string() == info.family, "in the folder of its family");
        check(importFirmware(library, in, error) == in, "a file in the library stays where it is");
        check(eepromFor(library, in) == in.parent_path() / "eeprom.bin", "eeprom next to it");
        check(eepromFor(library, argv[i]).empty(), "no eeprom for a file outside");
    }
    for (const LibraryEntry& e : listLibrary(library))
        printf("menu: %s\n", e.label.c_str());

    // A new build of the original is fetched again, an unchanged one is not.
    fs::path original = work / "MyTracker_CE_9.9.9.ptf";
    fs::copy_file(argv[2], original, fs::copy_options::overwrite_existing);
    std::string error;
    fs::path copy = importFirmware(library, original, error);
    check(!refreshFirmware(library, copy), "unchanged build is not copied");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::ofstream f(original, std::ios::app);
        f << ":00000001FF\n";
    }
    check(refreshFirmware(library, copy), "new build is copied");
    check(fs::file_size(copy) == fs::file_size(original), "copy has the new size");

    // What the bootloader flashed from the card goes into the folder of its family.
    {
        std::ifstream f(argv[argc - 1], std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        fs::path stored = storeFirmwareImage(library, "PolyendTrackerFromCard.ptf", text, error);
        FirmwareInfo expected = identifyFirmware(argv[argc - 1]);
        check(!stored.empty() && stored.parent_path().filename().string() == expected.family,
              "flashed image stored with its family");
        check(fs::file_size(stored) == text.size(), "flashed image stored whole");
    }
    printf("%s\n", failed ? "TESTS FAILED" : "all tests passed");
    return failed;
}
