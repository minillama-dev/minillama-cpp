# MiniLlama (Native C++20)

Standalone, zero-Python-dependency native C++20 runtime for MiniLlama — featuring instant startup, native DXGI/Metal/Linux hardware telemetry, a modern dark studio web dashboard with a real-time available-VRAM trending model recommender, multi-threaded FP8/4-Bit/8-Bit SD checkpoint conversion, self-extracting modular GUI installers for **Windows, macOS, and Linux**, an **optional Embedded Python runtime** for Python add-ons like ComfyUI, and the companion **Android APK** (`mobile/android/`).

---

> Prefer the pure-Python edition (`pip` wheel + modular `install.py`)? See the companion **[minillama-py](https://github.com/minillama-dev/minillama-py)** repository.

## Features

- **Single Native Binary**: Runs with zero Python or external runtime DLL dependencies (~1.7–2.7 MB across Windows, Linux, and macOS).
- **Modern Dark Web Dashboard**: Pitch-dark obsidian & emerald-sapphire UI with a clean minimal studio layout — collapsible sidebar with instant search and floating `More` menu, centered pill composer with `+` tools popover, responsive mobile layout, and zero ads or subscription banners.
- **First-Start Setup Wizard & Live Available-VRAM Recommender**:
  - Measures **real-time available (free) VRAM** on your GPU (or available RAM on Android) *before* recommending models.
  - Fetches live trending **Hugging Face** models for **LLMs (GGUF)**, **Images**, **Video**, and **Music** filtered to fit your hardware budget.
  - Supports both **PC** and **Phone** targets, skipping setup, or entering any custom Hugging Face repo / model name manually — with anonymous requests and zero device fingerprinting.
- **Modular Self-Extracting GUI Installers (Windows, macOS & Linux)**:
  - Dark-themed visual setup wizard on all three desktop platforms with custom install directory + native OS folder picker, checkboxes (`Core`, `llama.cpp`, `Embedded Python + ComfyUI`, `Add minillama to PATH`, `Desktop Launcher`), live streaming install logs, and built-in uninstaller.
  - Automatic headless terminal (`--cli` / `--silent`) fallback on Linux/macOS servers without a display.
- **Optional Embedded Python (`minillama python install` / `minillama comfy install`)**: Core MiniLlama runs 100% natively in C++20; when you opt into ComfyUI Media Studio or Python tooling, MiniLlama automatically sets up an isolated portable Python 3.11 runtime.
- **Multi-Threaded Native SD Converter (`minillama convert`)**: Streaming `.safetensors` converter producing OCP **FP8** (`*_fp8.safetensors`), **8-Bit `Q8_0`** GGUF v3, or **4-Bit `Q4_0`** GGUF v3 at **>1.5 GB/s** using a 65 KB FP16/BF16 LUT and parallel worker threads.
- **OpenAI-Compatible Local API & System Tray**: Drop-in `/v1/*` and `/api/*` endpoints on `127.0.0.1:11434`, native desktop tray integration, and optional **Phone Link** LAN QR pairing.
- **Self-Contained Android APK (`mobile/android/`)**: Runs GGUF LLMs and Stable Diffusion directly on Android via Vulkan GPU, CPU, Hybrid, or NPU modes, with hardened zero-leak privacy headers and a built-in **GitHub Releases Self-Updater** (SHA-256 verified in-place upgrades with zero PC required).

---

## Performance vs Python

Measured on Windows 11 x64:

| Benchmark | Python | Native C++20 | Speedup |
| :--- | ---: | ---: | ---: |
| CLI Cold Start (`--help`) | `117.0 ms` | `15.9 ms` | **7.4x faster** |
| Hardware & GPU Detection | `727.5 ms` | `24.5 ms` | **29.7x faster** |
| GGUF + SD Checkpoint Scan (`list`) | `105.3 ms` | `27.6 ms` | **3.8x faster** |
| SD Convert 512 MB -> FP8 | `941 ms` | `227 ms` | **4.1x faster** |
| SD Convert 512 MB -> 4-Bit Q4_0 | `3514 ms` | `470 ms` | **7.5x faster** |

---

## Download & Install (Prebuilt Releases)

Every release ships with **self-extracting modular GUI installers**, **standalone single-file binaries**, the signed **Android APK**, and a **`SHA256SUMS.txt`** verification manifest.

### Windows (`x64`)
- **GUI Installer**: Double-click **`MiniLlama-Setup.exe`**
  - Choose install folder, toggle `llama.cpp`, `Embedded Python + ComfyUI`, `PATH` (`minillama`), and Start Menu / Desktop shortcuts.
  - Registers a clean Windows Installed Apps uninstaller.
  - Silent CLI flags: `MiniLlama-Setup.exe /S /D=C:\Path /NO-ENGINE /NO-COMFY` (or `/UNINSTALL`).
- **Standalone Binary**: `minillama-windows-x64.exe`

### macOS (`Apple Silicon ARM64` & `Intel x86_64`)
- **Double-Clickable App Installer**: Unzip **`MiniLlama-Setup-macos-arm64.app.zip`** (M1/M2/M3/M4) or **`MiniLlama-Setup-macos-x86_64.app.zip`** (Intel) and double-click **`Install MiniLlama.app`**.
  - Opens the dark modular GUI installer with native Finder folder picker, registers `~/.local/bin/minillama` in `~/.zshrc` / `~/.bashrc` / `~/.profile`, creates `~/Applications/MiniLlama.app` with an `.icns` icon, and writes `uninstall-minillama.sh`.
- **Terminal / Raw Installer**:
  ```bash
  chmod +x MiniLlama-Setup-macos-arm64
  ./MiniLlama-Setup-macos-arm64
  # Optional headless flags:
  # --dir=/custom/path --silent --cli --no-llm --no-comfy --no-path --no-launcher --uninstall
  ```
- **Standalone Binaries**: `minillama-macos-arm64`, `minillama-macos-x86_64`

### Linux (`x86_64` & `ARM64`)
- **Modular GUI / CLI Installer**:
  ```bash
  chmod +x MiniLlama-Setup-linux-x86_64
  ./MiniLlama-Setup-linux-x86_64
  ```
  - Automatically launches the dark modular GUI wizard with `zenity`/`kdialog` folder browsing on desktop sessions, or falls back cleanly to interactive terminal / `--silent` mode on headless servers.
  - Links `~/.local/bin/minillama`, updates shell `PATH`, installs an XDG `.desktop` launcher + icon, and creates `uninstall-minillama.sh`.
  - Optional flags: `--dir=/custom/path`, `--silent`, `--cli`, `--no-llm`, `--no-comfy`, `--no-path`, `--no-launcher`, `--uninstall`.
- **Standalone Binaries**: `minillama-linux-x86_64`, `minillama-linux-arm64`

### Android
- Install **`MiniLlama.apk`** on Android 10+ (`arm64-v8a`) for on-device GGUF LLM & Stable Diffusion inference and optional PC Phone Link pairing.

### Verify Release Checksums
```bash
# Linux / macOS
sha256sum -c SHA256SUMS.txt

# Windows PowerShell
Get-FileHash MiniLlama-Setup.exe -Algorithm SHA256
```

---

## CLI Usage

```bash
minillama app                                         # Start daemon, open Dashboard, run tray icon
minillama daemon --port 11434                         # Headless HTTP daemon + OpenAI API
minillama hw                                          # Native CPU, RAM & GPU (free/total VRAM) summary
minillama list                                        # List local GGUF models & SD checkpoints
minillama pull bartowski/Qwen2.5-7B-Instruct-GGUF:Q4_K_M  # Pull GGUF from Hugging Face
minillama engines install                             # Download best llama.cpp build for this GPU
minillama convert checkpoint.safetensors --format fp8 # Convert to OCP FP8 safetensors
minillama convert checkpoint.safetensors --format fp4 # Convert to 4-Bit Q4_0 GGUF v3
minillama convert checkpoint.safetensors --format q8  # Convert to 8-Bit Q8_0 GGUF v3
minillama python status                               # Check optional Embedded Python runtime
minillama python install                              # Install isolated portable Python 3.11 + pip
minillama comfy install                               # Install ComfyUI Media Studio
minillama comfy status                                # Check ComfyUI status
```

---

## Building from Source

Requires **CMake 3.20+**, **Ninja** (or Make/MSBuild), and a **C++20 compiler** (Clang, GCC, or MSVC):

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 8
./build/test_minillama_cpp
```

### Packaging the Self-Extracting Modular Installers

Every installer uses the 24-byte `MLLMPACK` trailer format generated by `minillama_packer`.

**Windows:**
```powershell
./build/minillama_packer.exe ./build/minillama_installer_stub.exe ./dist/MiniLlama-Setup.exe ^
  minillama.exe=./build/minillama.exe ^
  assets/dashboard.html=./assets/dashboard.html ^
  assets/minillama.png=./assets/minillama.png ^
  assets/icon-192.png=./assets/icon-192.png ^
  assets/icon-512.png=./assets/icon-512.png ^
  assets/icon-maskable-512.png=./assets/icon-maskable-512.png ^
  assets/apple-touch-icon.png=./assets/apple-touch-icon.png ^
  assets/minillama.ico=./assets/minillama.ico ^
  assets/manifest.json=./assets/manifest.json ^
  assets/sw.js=./assets/sw.js
```

**macOS / Linux:**
```bash
./build/minillama_packer ./build/minillama_installer_unix_stub ./dist/MiniLlama-Setup \
  minillama=./build/minillama \
  assets/dashboard.html=./assets/dashboard.html \
  assets/minillama.png=./assets/minillama.png \
  assets/icon-192.png=./assets/icon-192.png \
  assets/icon-512.png=./assets/icon-512.png \
  assets/icon-maskable-512.png=./assets/icon-maskable-512.png \
  assets/apple-touch-icon.png=./assets/apple-touch-icon.png \
  assets/minillama.ico=./assets/minillama.ico \
  assets/manifest.json=./assets/manifest.json \
  assets/sw.js=./assets/sw.js
chmod +x ./dist/MiniLlama-Setup
```

---

## Privacy & Security

- **100% Local Execution**: All inference, checkpoint conversions, and media pipelines run locally on your machine.
- **Zero Telemetry & Zero Phone Leakage**: External Hugging Face catalog queries use generic anonymous headers (`Mozilla/5.0`) and never send device IDs, hardware serials, or local file paths.
- **Loopback by Default**: HTTP server binds strictly to `127.0.0.1` unless **Phone Link (LAN mode)** is explicitly enabled with token / pairing-code authentication.
- **Reproducible Clean Builds**: Compiled with stripped symbols and source path remapping (`-ffile-prefix-map`) so no build machine paths appear inside release binaries.

---

## License

MIT — see [LICENSE](LICENSE).
