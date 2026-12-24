#pragma once

#include "PolySynth/FileSystem.h"
#include "PolySynth/Synth.h"
#include "instrument/InstrumentTypeRegistry.h"

#include <vector>

namespace polysynth
{

class PsynLoader
{
  public:
    static constexpr size_t kArenaSize = 3 * 640 * 1024; // 1,920 KB in external SDRAM
    static constexpr size_t kMaxPreloadBytes = 1024 * 1024; // Preload up to 1 MB of .psyn images at boot

    struct RescanResult
    {
        std::vector<int> addedTypeIds;
        std::vector<int> updatedTypeIds;
    };

    /**
     * Scan /Synths/<name>.psyn via synthsFs, register all discovered synth engines in
     * registry and the dynamic engine descriptor table, and preload their code images
     * into the external SDRAM arena.
     */
    static void scanAndRegister(FileSystem& synthsFs,
                                InstrumentTypeRegistry& registry,
                                const Synth::Allocator& largeBuffersAlloc,
                                bool isWaveDevice);

    /**
     * Incrementally rescan /Synths/<name>.psyn without invalidating existing plugin indices.
     * Newly discovered .psyn files are registered in `registry` and the dynamic engine table.
     * Existing .psyn files whose header or binary payload changed have their cached SDRAM image
     * evicted when activeVoices == 0, or are reported in `updatedTypeIds` so the caller can
     * tear down active voices and call finishPluginReload(typeId).
     */
    static RescanResult rescan(FileSystem& synthsFs,
                               InstrumentTypeRegistry& registry,
                               const Synth::Allocator& largeBuffersAlloc,
                               bool isWaveDevice);

    /**
     * Complete hot-reload for an updated plugin after its active voices have been torn down
     * (activeVoices == 0). Evicts any stale SDRAM image, refreshes header metadata from SD,
     * updates the dynamic engine descriptor, and preloads if arena budget permits.
     */
    static bool finishPluginReload(InstrumentTypeRegistry& registry, int typeId);

    /**
     * Bind the samples FileSystem (/Samples or /SynthSamples) and ensure sample folders
     * exist on the SD card for all sample-based synth engines.
     */
    static void setSamplesFileSystem(FileSystem& samplesFs);

    /**
     * Create the built-in silent fallback synth ("NONE") used only when /Synths/ has no .psyn files.
     */
    static std::unique_ptr<InstrumentType> createFallbackSynth();

    /**
     * Returns true if the loaded .psyn engine for `typeId` advertises PSYN_FLAG_HAS_RANDOMIZE_PATCH.
     */
    static bool supportsRandomizePatch(int typeId);

    /**
     * Invokes the .psyn engine's randomize_patch(host_patch, seed) callback.
     * Caller should wrap in audio critical section + Patch::startBatchUpdate()/finishBatchUpdate().
     */
    static bool randomizePatch(int typeId, Patch& patch, uint32_t seed);
};

} // namespace polysynth
