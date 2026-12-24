# Upcoming Changes (Beta / Unreleased)

> **ℹ️ Note:** The features and fixes listed below have been merged since the **[v1.1.1](CHANGELOG.md)** stable release. They are **not yet in the stable release download**, but you can try them today via the **[Latest Beta Builds](README.md#latest-beta-builds)**.
>
> Looking for what's included in the current stable release? See **[`CHANGELOG.md`](CHANGELOG.md)**.

---

### Added

* **USB Bus Speed Selector & 2-Channel Stereo USB Audio Modes** (Tracker+ & Tracker Mini)**
	* **`Config → USB → Speed`**: Choose between **`High-Speed`** (`480 Mbps`, default, required for 28-channel USB Audio) and **`Full-Speed`** (`12 Mbps`, for improved compatibility with embedded/portable USB hosts such as the Teenage Engineering OP-XY).
	* **2-Channel Stereo USB Audio Output**: Added **`Output (2 out)`** and **`In/Out (2 in, 2 out)`** alongside the 28-channel multitrack modes so Tracker+ and Tracker Mini can stream stereo Master L/R audio in both High-Speed and Full-Speed modes.
	* **Reordered `Config → USB → Audio` List (Tracker+ & Tracker Mini)**: If you previously saved a 28-channel USB Audio mode on v1.1.x, re-select your preferred mode once after updating.
	* **Developer USB Debug Logging (`-DUSB_DEBUG_LOG`)**: Added opt-in `make mini-usb-debug` / `make plus-usb-debug` targets that log USB enumeration, control transfers, hardware port registers, and audio/MIDI stats to `/usb_debug.log` (see [`docs/developer_guide.md`](docs/developer_guide.md)).

### Changed & Fixed

* **Fixed Static Bursts During SD Sample Preview (All 3 Devices)**: Fixed an issue where previewing samples from the SD card (especially when adjusting `Start` on the Sample Loader crop/import screen with high-bitrate or 24-bit WAV files) could briefly play a burst of static noise before the audio recovered. [Bug Report](https://backstage.polyend.com/t/sample-import-preview-distortion/6100).
