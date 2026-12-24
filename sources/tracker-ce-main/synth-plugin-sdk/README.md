# Polyend Loadable Synth Plugin SDK (`.psyn`)

Build standalone relocatable SD-card synthesizer engines (`/System/Synths/<NAME>.psyn` on Tracker CE, or `/Synths/<NAME>.psyn` on other CE devices) that run across all synth-capable Polyend Community Edition devices without recompiling firmware:

All `.psyn` binaries target **ARMv7E-M (`Cortex-M7`), Thumb-2, VFPv5 hard-float** (`-mcpu=cortex-m7 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mword-relocations`) and execute directly from the external SDRAM plugin arena ([`PsynLoader::kArenaSize`](../docs/memory_map.md#4-synthesizer-sdram-pool-psyn_ram_pool_size--imx) with automatic LRU eviction of inactive engines).

---

## SDK Layout

```text
synth-plugin-sdk/
├── Makefile                    # Builds reference CHIP.psyn & OXIDE.psyn using arm-none-eabi-g++
├── include/psyn/
│   ├── psyn_plugin.h           # Pure C plugin ABI (PsynHeader, PsynHostApi, PsynPluginApi)
│   └── psyn_cpp_bridge.h       # C++20 bridge (PSYN_REGISTER_CPP_VOICE) for PolySynth/sdk/
├── tools/
│   ├── psyn_builder.py         # Relocatable ELF -> .psyn binary packager
│   └── psyn.ld                 # Linker script linked at 0x00000000 with --emit-relocs
├── engines/
│   ├── chip.cpp                # Reference C++20 engine (CHIP / ChiptuneSynthVoice)
│   └── oxide.cpp               # Reference sample-slot C++20 engine (OXIDE / OxideSynthVoice)
└── examples/
    └── simple_sine.c           # Reference pure C engine (PSYN_PLUGIN_ENTRY example)
```

---

## Two Authoring Paths

1. **C++20 (`include/psyn/psyn_cpp_bridge.h`) — Recommended**
   Write a voice subclass using `polysynth::sdk::CustomSynthVoice` / `polysynth::InstrumentVoice` (see [`engines/chip.cpp`](engines/chip.cpp)) and export it in one macro:
   ```cpp
   PSYN_REGISTER_CPP_VOICE(MySynthVoice);
   ```
2. **Pure C (`include/psyn/psyn_plugin.h`)**
   Implement `const PsynPluginApi* psyn_plugin_entry(const PsynHostApi* host)` directly (see [`examples/simple_sine.c`](examples/simple_sine.c)) with zero C++ STL dependencies.

---

## Building & Packaging

From `synth-plugin-sdk/` (or from the repository root via `make -C synth-plugin-sdk`):

```bash
make -C synth-plugin-sdk
```

Output `.psyn` binaries are written to `build/` (`synth-plugin-sdk/build/CHIP.psyn` and `synth-plugin-sdk/build/OXIDE.psyn`).

### Reference Sample-Slot Engine: `OXIDE` (`OXIDE.psyn`)
[`engines/oxide.cpp`](engines/oxide.cpp) is a stereo C++20 `CustomSynthVoice` reference engine packaged with `--has-sample-slots 1`, demonstrating:
* 1 `SampleSlot` (`Tape Sample`) with safe bounds checking and an internal dark-pad fallback when no `.wav` is loaded
* 4-point cubic Hermite fractional sample interpolation driven by dual-rate tape **Wow & Flutter** and **Always / Overlap / Legato Glide**
* Pre-filter **Sub / Ring** (`-1 oct` sub-square or sample × sub ring modulation) and **Pre-Noise** injection into a nonlinear **Tape Bias (Slew-Rate Limiter)** and asymmetric **Preamp Gain** soft-clipper
* Zero-delay feedback Sallen-Key ("MS-20 / Polivoks") LP/BP morphing resonant filter with back-to-back diode feedback clipping, **Key Track**, and **Rail Sag**
* Independent inverse-envelope **Tape Dust** and **Bit / SR Crush** stages plus full **Amp ADSR** and **Filter ADSR** envelopes across 6 Tracker pages

**SD Card Installation for `OXIDE.psyn`:**
* Copy `synth-plugin-sdk/build/OXIDE.psyn` to `/Synths/OXIDE.psyn` (or `/System/Synths/OXIDE.psyn` on Tracker CE).
* Place your `.wav` samples in `/System/Synths/Samples/OXIDE/` on Tracker CE (auto-created on boot because `PSYN_FLAG_HAS_SAMPLE_SLOTS` is set) or `/Samples/OXIDE/` on Polyend Synth, then load them via the **Tape Sample** slot.

### Packaging with `tools/psyn_builder.py`
[`tools/psyn_builder.py`](tools/psyn_builder.py) converts an ARM Cortex-M7 ELF (`-Wl,--emit-relocs -T tools/psyn.ld`) into a `.psyn` image with a 128-byte `PsynHeader`:

```bash
python3 tools/psyn_builder.py \
    --elf build/MySynth.elf \
    --out build/MYSYN.psyn \
    --code-name "MYSYN" \
    --display-name "My Synth" \
    --patch-folder "MYSYN" \
    --type-id-wave 0 \
    --type-id-play-tracker 0 \
    --default-voices 4 \
    --max-voices 8 \
    --output-channels 2 \
    --renders-aux 0 \
    --has-sample-slots 0 \
    --supports-idle-sleep 1 \
    --has-voice-tick-idle 0 \
    --has-randomize-patch 1
```

* Pass `--type-id-wave 0` and `--type-id-play-tracker 0` for community engines so the firmware assigns a deterministic runtime ID (`0x100+` from `PsynLoader`) that never collides with factory synth IDs.
* Pass `--has-sample-slots 1` whenever the engine declares sample or wavetable slots (`PSYN_FLAG_HAS_SAMPLE_SLOTS = 0x0001` in `PsynHeader::flags`).
* Pass `--supports-idle-sleep 1` (`PSYN_FLAG_SUPPORTS_IDLE_SLEEP = 0x0002`) when your voice accurately reports `isActive() == false` once silent; this enables zero-CPU idle sleep and adds the per-patch `Voice Sleep` (`On` / `Off`, default `On`) switch to the `Voice` layout.
* Pass `--has-voice-tick-idle 1` (`PSYN_FLAG_HAS_VOICE_TICK_IDLE = 0x0004`) if your voice also implements `InstrumentVoice::tickIdle()` / `voice_tick_idle()` to advance free-running oscillator/LFO/modulation state lightly while `Voice Sleep` is `Off` and `!isActive()`.
* Pass `--has-randomize-patch 1` (`PSYN_FLAG_HAS_RANDOMIZE_PATCH = 0x0008`) if your engine implements `VoiceClass::randomizePatch(Patch&, uint32_t)` / `randomize_patch(void* host_patch, uint32_t seed)` to support one-click patch randomization.

---

## SD Card Deployment & Sample-Based Engines

Copy the compiled `.psyn` file and any patches/samples onto your microSD card:

* **Plugin binary**: `/System/Synths/<CODE_NAME>.psyn` (or `/.system/Synths/<CODE_NAME>.psyn` on Tracker CE)
* **Patches**: `/System/Synths/Patches/<patch_folder>/*.patch`
* **Sample folders (engines with `--has-sample-slots 1`)**:
  * **Tracker+ / Tracker Mini**: Firmware automatically creates `/System/Synths/Samples/<CODE_NAME>/` on boot. Sample reads resolve relative paths under `/System/Synths/Samples/` and absolute paths anywhere on the SD card.
  * **Polyend Synth**: Uses `/Samples/<CODE_NAME>/`.

### Sample Slots & Direct SD/WAV I/O
* **Sample Slots (shared [`SamplePool`](../docs/memory_map.md#4-synthesizer-sdram-pool-psyn_ram_pool_size--imx) across active engines)**:
  * *C++20*: Add entries to `metadata.sampleSlots` (`displayName`, `defaultSamplePath`, `type` Sample/WaveTable, `section`, `subsection`) and include `SampleSlot` layout elements; read PCM inside the voice via `patch->getSample(slotId)` (`const polysynth::Sample*`).
  * *Pure C*: Register slots with `host->meta_add_sample_slot(meta_builder, &desc)` + `PsynLayoutElement{.type = 2, .id = slot_id}` and inspect via `host->patch_get_sample(host_patch, slot_id, &sample_data)`.
  * On hardware, Tracker opens [`GlobalFileBrowser`](../docs/global_file_browser.md) (`kLoadWav`, with audio preview and `Left`-arrow jump-to-top) whenever the user picks a file for a sample slot.
* **Direct SD & WAV Host Callbacks (`PsynHostApi`)**:
  Plugins can also use `host->read_file()`, `host->write_file()`, `host->load_wav_file()` (decodes 8/16/24/32-bit PCM & 32-bit float WAVs into an arena buffer), and `host->free_wav_file()` during **non-audio-thread** setup/teardown. Never call FatFs/SD I/O from `renderVoiceAudio()` or `voice_render_audio()`.

For the full step-by-step tutorial, API tables, and firmware workflow details, see [`docs/custom_synth_sdk.md`](../docs/custom_synth_sdk.md).
