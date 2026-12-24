// Tests the files on the emulated card (cardfs.h): an image made from a folder,
// reading from it, and putting files onto it.
//   card_test <work folder>
#include "../src/cardfs.h"
#include "../src/sdcard.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace
{
int failures = 0;
void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}
void put(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0); // every line even if something crashes
    if (argc < 2)
        return 2;
    fs::path work = argv[1];
    fs::remove_all(work);
    fs::path content = work / "content", image = work / "card.img";
    std::string sample(100000, 's');
    put(content / "Projects/song/project.mt", "project");
    put(content / "Projects/song/samples/kick.wav", sample);
    put(content / "Workspace/project.mt", "workspace");
    put(content / "Other/notes.txt", "other");

    std::string error;
    check(createCardImage(content.string(), image.string(), 300, error), "card image made");
    SdCard card;
    check(card.open(image.string(), error), "card image opened");
    if (!card.inserted())
    {
        printf("     %s\n", error.c_str());
        return 1;
    }
    // Files put onto the card (samples dropped onto the window)
    std::vector<uint8_t> wav(70000);
    for (size_t i = 0; i < wav.size(); i++)
        wav[i] = (uint8_t)(i * 7);
    std::string where;
    check(writeCardFile(card, "/Samples/Dropped", "Kick Drum 01.wav", wav, where, error) &&
              where == "/Samples/Dropped/Kick Drum 01.wav",
          "a file goes into new folders");
    std::vector<uint8_t> back;
    check(readCardFile(card, where, back, error) && back == wav, "and reads back the same");
    check(writeCardFile(card, "/Samples/Dropped", "Kick Drum 01.wav", wav, where, error) &&
              where == "/Samples/Dropped/Kick Drum 01.wav",
          "the same file again is used as it is");
    wav[5] ^= 1;
    check(writeCardFile(card, "/Samples/Dropped", "Kick Drum 01.wav", wav, where, error) &&
              where == "/Samples/Dropped/Kick Drum 01 2.wav" && readCardFile(card, where, back, error) && back == wav,
          "other content gets a new name");
    bool allOk = true;
    for (int i = 0; i < 200 && allOk; i++) // more than a cluster of entries: the folder grows
    {
        std::vector<uint8_t> small(i, (uint8_t)i);
        std::string name = "a sample with a long name number " + std::to_string(i) + ".wav";
        allOk = writeCardFile(card, "/Samples/Dropped", name, small, where, error) &&
              readCardFile(card, where, back, error) && back == small;
    }
    check(allOk, "200 more files with long names");
    std::vector<CardEntry> entries;
    check(listCardFolder(card, "/Samples/Dropped", entries, error) && entries.size() == 204, "all of them listed");
    check(readCardFile(card, "/Projects/song/samples/kick.wav", back, error) &&
              back == std::vector<uint8_t>(sample.begin(), sample.end()),
          "what was on the card stays");
    check(!writeCardFile(card, "/Samples", "bad:name.wav", wav, where, error), "a name the card cannot take fails");

    card.close();
    printf(failures ? "CARD TESTS FAILED\n" : "all card tests passed\n");
    return failures ? 1 : 0;
}
