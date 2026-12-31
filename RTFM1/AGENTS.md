# AGENTS.md — `RTFM1`

## 1. Project Overview & Goal
Build a suite of Pure Data (Pd) externals in C/C++ on **Debian 13 (Trixie)** that allows multiple M-VAVE FM-1 community firmwares to run concurrently as headless DSP engines inside Pd patches while dynamically routing physical hardware I/O (240×240 RGB565 display, LEDs, keys, encoders, buttons) to a single selected instance.

### Core Externals
1. **`[fm1_core~ <path/to/firmware.rfm1|core.so>]`**
   - Instantiates one firmware core per Pd object.
   - Runs audio DSP continuously on Pd's audio thread (`perform` routine) without spawning GUI/X11 windows.
   - Exposes inlets for virtual panel controls (keys, encoders, buttons, MIDI) and outlets for stereo audio (`~`) and MIDI out / status messages (see §5).
   - Loads **`.rfm1` WebAssembly modules** (from `Quixotic7/RemoteFM1FW`) via the embedded **WAMR** runtime (interpreter + WASI libc; the modules import `wasi_snapshot_preview1`). Native `fm1core` ABI 6 modules (`.fm1core`, compiled from `Quixotic7/FM1VST`) are a possible later optimization, not a Milestone 1 goal: they must be built per architecture and are unsandboxed.
2. **`[fm1_hardware]`**
   - Singleton hardware bridge communicating with a physical M-VAVE FM-1 running the `RemoteFM1` firmware over Linux USB (ALSA rawmidi / `libusb` bulk transfer).
   - Routes incoming hardware panel events (keys, encoders, buttons) to the currently focused `[fm1_core~]` instance.
   - Pulls the `240×240` RGB565 framebuffer and LED states from the focused `[fm1_core~]` instance, encodes dirty tiles (`TILES` protocol), and pushes them to the FM-1 hardware without blocking Pd's audio thread.

---

## 2. Target Environment & Dependencies (Debian 13)
- **OS:** Debian 13 (Trixie) Linux (`x86_64` or `aarch64`).
- **Build System:** CMake (≥ 3.20) or `pd-lib-builder` (`Makefile`).
- **System Libraries:**
  - `puredata-dev` (`m_pd.h`)
  - `libasound2-dev` (ALSA MIDI for SysEx transport)
  - `libusb-1.0-0-dev` (USB bulk transport for high-FPS screen updates, per `RemoteFM1/docs/PROTOCOL.md`)
  - Embedded WASM runtime (vendor **WAMR / `wasm-micro-runtime`**, interpreter + fast interp, **WASI libc required** — `.rfm1` modules import `wasi_snapshot_preview1`: `fd_write`, `clock_time_get`, `proc_exit`, ..; no JIT/AOT, single-threaded execution matches the `.rfm1` spec).
  - `libsamplerate0-dev`: each core runs natively at 44100 Hz; the SRC converts its audio to Pd's sample rate (the user often runs 48 kHz). Pd's block size is decoupled by the core's audio ring buffer, so 64 vs 128 frames is not an issue.

---

## 3. Upstream Reference Repositories & Specs
Before writing protocol or loader code, inspect or vendor headers/specs from these upstream repositories:
- **`Quixotic7/RemoteFM1`** (`vendor/RemoteFM1/docs/PROTOCOL.md`, `vendor/RemoteFM1/host/libremotefm1`, `vendor/RemoteFM1/firmware/src/rfm_draw.c`):
  - Defines the wire framing (`HELLO`, `TILES` RLE/raw RGB565 framebuffer compression, LED states, key/encoder event packets) over USB SysEx and USB Bulk.
  - Note: `host/libremotefm1` contains macOS CoreMIDI/IOKit backends; port or replace the transport layer with Linux ALSA `snd_rawmidi` + `libusb-1.0`.
- **`Quixotic7/RemoteFM1IOS`** (`vendor/RemoteFM1IOS/docs/RFM1-FORMAT.md`):
  - Defines the `.rfm1` WebAssembly ABI (v1):
    - Required exports: `memory`, `rfm1_version` (`== 1`), `rfm1_get(abi)` (ABI 6 `fm1core_t` descriptor), `rfm1_layout(i)`, `rfm1_alloc`/`rfm1_free`, `rfm1_options`, `rfm1_boot_options`, `rfm1_init`, `rfm1_tick(ms)`, `rfm1_frame`, `rfm1_idle`.
    - Single-threaded execution model; host reads/writes `fm1panel_t` and audio buffers directly inside WASM linear memory using offsets queried via `rfm1_layout`.
- **`Quixotic7/FM1VST`** (`vendor/FM1VST/core-api/fm1core.h`):
  - C header defining `fm1core_t` and `fm1panel_t` (ABI 6) for native `.so` cores.
- **`Quixotic7/RemoteFM1FW`**:
  - Prebuilt `fixtures/*.rfm1` firmware binaries (e.g., CZ-101, ChoralRoot, FIZZ, Saadet, 386DX) for testing.

---

## 4. Architecture & Threading Rules (CRITICAL)
Pure Data's audio thread (`dsp_perform`) is strictly real-time. **Never perform USB I/O, ALSA I/O, malloc, or heavy tile compression inside `perform()`.**

The `fm1core_t` ABI has a **single-threaded contract**: every entry point of a core (and every read/write of its panel) must come from **one thread at a time, in order** — `tick(ms)` per device millisecond, `frame()` every 15 ms (or `idle()` otherwise), then `audio()` per 128-frame block due at 44100 Hz. Calling `tick`/`audio` from Pd's audio thread and `frame()` from a worker thread would violate this and force locks onto the real-time thread. Therefore:

1. **One thread per core instance (the core thread):**
   - Runs the **entire ABI loop** for its `[fm1_core~]`: `tick` per ms, `frame`/`idle`, and `audio` per due 128-frame block, exactly as `FM1VST/tools/rfm1_run/rfm1_run.c` does (reference host implementation).
   - Applies queued panel input (keys/buttons/encoders/MIDI) between entry points.
   - Pushes rendered audio into a **lock-free ring buffer** and publishes a framebuffer snapshot for the hardware thread. Sample-rate conversion (44100 → Pd's rate, libsamplerate) happens on the core thread's output side.
2. **Pd's audio thread (`[fm1_core~]` `perform`):**
   - Only reads the ring buffer and writes Pd's `t_sample*` output vectors. No core calls, no allocation, no I/O.
3. **Hardware I/O Thread (`[fm1_hardware]`):**
   - Spawn a background `pthread` to manage USB/ALSA device discovery (`FM-1` port), `HELLO` handshakes, reading hardware input packets, and pushing `TILES` packets encoded from the focused core's **published framebuffer snapshot** (never touching the core itself).
   - Pass incoming hardware events back to Pd's main thread using `clock_delay(x->x_clock, 0)` so outlet messages (`key`, `enc`, `btn`) are emitted safely on Pd's scheduler thread; the patch forwards them to the focused core's input queue.
4. **Focus Switching & Shared State:**
   - **Named registry (`focus <instance_name>`):** `[fm1_core~ cz101]` registers its core thread + ring buffer + framebuffer snapshot in a process-local table; sending `focus cz101` to `[fm1_hardware]` atomically swaps the active target pointer (single atomic pointer swap; snapshots are double-buffered so frame reads never race a core write). Explicit `[gate]`/`[spigot]` patching remains possible for panel events, but the registry is the primary mechanism.

---

## 5. Pd Object Interface Specification

### `[fm1_core~ <name> <firmware_path>]`
- **Creation args:**
  - `<name>`: Unique symbol identifier (e.g., `cz101`, `choralroot`) for focus routing and flash persistence (`~/.local/share/RTFM1/<name>.flash`).
  - `<firmware_path>`: Path to `.rfm1` or `.so` file.
- **Inlets:**
  - `load <path>`: Hot-swap firmware file.
  - `key <0..26> <0|1>`: Press/release note key (27 keys, `FM1P_NKEY`).
  - `btn <id> <0|1>`: Press/release matrix button (14 buttons, ids `0..13` opaque; the firmware's `btn_id[]` map and `button_names[]` give labels such as `PLAY`, `HOME`, `GLO`, `FX`).
  - `enc <0..6> <delta>`: Relative turn of matrix encoder `0..6` (`FM1P_NENC`); the MASTER pot is a separate absolute value `0..1023` (`master`), not an encoder. Some firmwares group four encoders — the mapping is firmware-defined via `enc_id`/`enc_dir`.
  - `midi <byte1> <byte2> <byte3>`: Raw MIDI input to core.
  - `save`: Persist virtual flash state to disk (Milestone 3, not yet implemented).
- **Outlets:**
  - Outlet 1 (`signal`): Left audio out.
  - Outlet 2 (`signal`): Right audio out.
  - Outlet 3 (`anything`): `midi <b1> <b2> <b3>` messages (core MIDI out) and `status <text>` messages (load results, halt notifications).

### `[fm1_hardware]`
- **Inlets:**
  - `focus <name>`: Bind hardware screen/LEDs/controls to the named `[fm1_core~]` instance.
  - `connect [port]` / `disconnect`: Open/close FM-1 USB connection (auto-connects by default).
  - `fps <1..60>`: Set max display push rate (default `30` over bulk, `15` over SysEx).
- **Outlets:**
  - Outlet 1 (`anything`): Raw panel events (`key <idx> <val>`, `enc <idx> <delta>`, `btn <name> <val>`) for custom Pd routing.
  - Outlet 2 (`anything`): Connection status (`connected bulk`, `connected midi`, `disconnected`, `fps <n>`).

---

## 6. Development Milestones
1. **Milestone 1 — Minimal `.rfm1` Audio External (`[fm1_core~]`):**
   - Integrate WAMR, load a `.rfm1` file (`386dx` or `choralroot`), resolve `fm1core_t` ABI 6 layout offsets, and output clean stereo audio in Pd with simulated key presses (`key 0 1`).
   - **Status: done** — `src/rfm1_loader.c` (WAMR + WASI loader, ABI 6 boot per `RFM1-FORMAT.md` §7, layout validated against the wasm32 ABI), `tests/test_rfm1_headless.c`, and the `[fm1_core~]` external (`src/pd_fm1_core.c`: one core thread per instance running the whole ABI loop, audio via the lock-free `src/rfm1_pipe.c` ring with libsamplerate conversion, panel input through event queues, MIDI in/out, hot-swap `load`). Verified headless on 5 firmware; the Pd external itself needs testing inside Pd (see `fm1_core~-help.pd`).
2. **Milestone 2 — Linux Hardware Bridge (`[fm1_hardware]`):**
   - Implement `PROTOCOL.md` handshake (`HELLO`) and `TILES` encoder on Linux over ALSA rawmidi (`snd_rawmidi`) first, then add `libusb-1.0` bulk endpoint support for high-FPS screen updates.
3. **Milestone 3 — Multi-Instance Focus Switching & Persistence:**
   - Run 3+ `[fm1_core~]` instances simultaneously in a single Pd patch, verify zero audio dropouts when switching `focus <name>`, and implement per-instance virtual flash save/load.

---

## 7. Coding Conventions & Verification
- **Language:** C11 (preferred for Pd externals and WAMR integration) or C++17 with `extern "C"` setup entry points (`fm1_core_tilde_setup`, `fm1_hardware_setup`).
- **No Global Mutable State (except the core registry):** Multiple `[fm1_core~]` instances must have completely isolated WASM linear memory and flash buffers.
- **Testing:** `tests/test_rfm1_headless.c` loads a `.rfm1` binary, drives the device clock, reports audio and framebuffer stats, and dumps a PPM of the `240×240` framebuffer:
  ```sh
  cmake -S . -B build && cmake --build build
  ./build/test_rfm1_headless fixtures/386dx-2.0.rfm1 out.ppm
  ```
  It taps all matrix buttons at ms 500–1340 and holds note key 0 from ms 1500–4000 (some firmware start dark/silent until panel input), then passes when the firmware runs without halting and produces audio or a live screen. Fixtures are force-added past the `fixtures/*.rfm1` gitignore rule; more can be fetched from the `Quixotic7/RemoteFM1FW` `current` release with `git add -f`.
