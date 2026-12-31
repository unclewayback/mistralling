# AGENTS.md — `RTFM1`

## 1. Project Overview & Goal
Build a suite of Pure Data (Pd) externals in C/C++ on **Debian 13 (Trixie)** that allows multiple M-VAVE FM-1 community firmwares to run concurrently as headless DSP engines inside Pd patches while dynamically routing physical hardware I/O (240×240 RGB565 display, LEDs, keys, encoders, buttons) to a single selected instance.

### Core Externals
1. **`[fm1_core~ <path/to/firmware.rfm1|core.so>]`**
   - Instantiates one firmware core per Pd object.
   - Runs audio DSP continuously on Pd's audio thread (`perform` routine) without spawning GUI/X11 windows.
   - Exposes inlets for virtual panel controls (keys, encoders, buttons, MIDI) and outlets for stereo audio (`~`), MIDI out, and frame/LED state notifications.
   - Supports loading **`.rfm1` WebAssembly modules** (from `Quixotic7/RemoteFM1FW`) via an embedded lightweight C WASM runtime (e.g., **WAMR** / `iwasm` or **wasm3**) AND/OR native `fm1core` ABI 6 shared objects (`.so` compiled from `Quixotic7/FM1VST`).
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
  - Embedded WASM runtime (vendor **WAMR / `wasm-micro-runtime`** in interpreter or AOT mode—no JIT required, single-threaded execution matches `.rfm1` spec).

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

1. **Audio Thread (`[fm1_core~]` `perform`):**
   - Advance the core's internal `1 ms` `tick` counter and render audio samples into Pd's `t_sample*` output vectors (converting `int16`/`float` core buffers as defined by `fm1core_t`).
   - Apply any queued panel state changes (keys/knobs) atomically via a lock-free ring buffer before ticking audio.
   - Do **not** call `rfm1_frame()` or compress display tiles on the audio thread unless lightweight; prefer driving `rfm1_frame()` on a dedicated UI/worker timer or thread at 30–60 Hz.
2. **Hardware I/O Thread (`[fm1_hardware]`):**
   - Spawn a background `pthread` in `[fm1_hardware]` to manage USB/ALSA device discovery (`FM-1` port), `HELLO` handshakes, reading hardware input packets, and pushing `TILES` packets.
   - Pass incoming hardware events back to Pd's main thread using `clock_delay(x->x_clock, 0)` so outlet messages (`key`, `enc`, `btn`) are emitted safely on Pd's scheduler thread.
3. **Focus Switching & Shared State:**
   - Support routing between `[fm1_core~]` instances via either:
     - **Explicit Pd patching:** `[fm1_hardware]` outputs panel messages (`[route key enc btn]`) to a `[gate]`/`[spigot]` matrix in Pd, and the active `[fm1_core~]` sends a pointer/symbol bus name (`[send fm1_fb_bus]`) to `[fm1_hardware]` to read its `240×240` RGB565 framebuffer.
     - **Named registry (`focus <instance_name>`):** `[fm1_core~ cz101]` registers its `fm1panel_t` + framebuffer struct in a process-local table; sending `focus cz101` to `[fm1_hardware]` atomically swaps the active target pointer (protected by a spinlock/atomic swap during frame reads).

---

## 5. Pd Object Interface Specification

### `[fm1_core~ <name> <firmware_path>]`
- **Creation args:**
  - `<name>`: Unique symbol identifier (e.g., `cz101`, `choralroot`) for focus routing and flash persistence (`~/.local/share/RTFM1/<name>.flash`).
  - `<firmware_path>`: Path to `.rfm1` or `.so` file.
- **Inlets:**
  - `load <path>`: Hot-swap firmware file.
  - `key <0..26> <0|1>`: Press/release physical key.
  - `btn <id> <0|1>`: Press/release function button (`PLAY`, `SHIFT`, `HOME`, `GLO`, `FX`, `SELECT`, etc.).
  - `enc <0..4> <delta>`: Relative encoder turn (`KN1..KN4`, `MASTER`).
  - `midi <byte1> <byte2> <byte3>`: Raw MIDI input to core.
  - `save`: Persist virtual flash state to disk.
- **Outlets:**
  - Outlet 1 (`signal`): Left audio out.
  - Outlet 2 (`signal`): Right audio out.
  - Outlet 3 (`anything`): MIDI out bytes / core status messages.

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
2. **Milestone 2 — Linux Hardware Bridge (`[fm1_hardware]`):**
   - Implement `PROTOCOL.md` handshake (`HELLO`) and `TILES` encoder on Linux over ALSA rawmidi (`snd_rawmidi`) first, then add `libusb-1.0` bulk endpoint support for high-FPS screen updates.
3. **Milestone 3 — Multi-Instance Focus Switching & Persistence:**
   - Run 3+ `[fm1_core~]` instances simultaneously in a single Pd patch, verify zero audio dropouts when switching `focus <name>`, and implement per-instance virtual flash save/load.

---

## 7. Coding Conventions & Verification
- **Language:** C11 (preferred for Pd externals and WAMR integration) or C++17 with `extern "C"` setup entry points (`fm1_core_tilde_setup`, `fm1_hardware_setup`).
- **No Global Mutable State (except the core registry):** Multiple `[fm1_core~]` instances must have completely isolated WASM linear memory and flash buffers.
- **Testing:** Include a headless CLI test harness (`tests/test_rfm1_headless.c`) that loads a `.rfm1` binary, ticks 1000 audio frames, verifies non-zero audio output, and dumps a PNG/PPM of the `240×240` framebuffer before testing inside Pd.
