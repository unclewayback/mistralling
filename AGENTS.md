# AGENTS.md — CLAP Hosting Prototype for `vstplugin~` (Linux)

## 1. Project Goal & Context
We are prototyping native **CLAP (CLever Audio Plugin)** support inside `vstplugin~` (upstream: `https://github.com` / `https://iem.at`) on **Linux**.
- **Primary Musical Goal:** Unlock CLAP's native MPE and **polyphonic per-note parameter modulation** (`CLAP_EVENT_PARAM_MOD` and `CLAP_EVENT_NOTE_EXPRESSION`) directly inside Pure Data (`[vstplugin~]`).
- **Primary Test Target:** **Surge XT** (`Surge XT.clap`, typically located in `/usr/lib/clap/` or `~/.clap/`).
- **Workspace Layout:** This project lives in a subfolder of an experimental repository. Treat the `vstplugin` source tree inside this subfolder as a self-contained CMake project that we will eventually extract into a clean upstream fork/PR.

---

## 2. Architectural Principles & Scope (Phased Approach)
Do **not** try to implement cross-platform support, X11 GUIs, or subprocess sandboxing (`PluginBridge`) in Phase 1. Keep the prototype tightly scoped so we reach working audio and polyphonic modulation quickly:

### Phase 1: Headless In-Process Prototype (Current Focus)
1. **Dependencies:** Vendor or fetch `free-audio/clap` (C headers only, MIT license) via CMake (`FetchContent` or `extern/clap`). Do not add heavy third-party C++ abstractions unless strictly necessary.
2. **Core Backend (`vst/`):**
   - Implement `CLAPFactory` and `CLAPPlugin` subclassing `vst::IFactory` and `vst::IPlugin` (`vst/Interface.h`), using `vst/VST3Plugin.h` and `vst/VST3Plugin.cpp` as the primary structural reference.
   - Load `.clap` binaries on Linux via `dlopen` / `dlsym` (`clap_entry`).
   - Support basic lifecycle (`init`, `activate`, `start_processing`, `process`, `stop_processing`, `deactivate`, `destroy`) and stereo audio I/O (`clap_audio_buffer_t`).
   - Support parameter discovery (`clap_plugin_params`) and global parameter changes (`CLAP_EVENT_PARAM_VALUE`).
   - Support standard MIDI / MPE input (`CLAP_EVENT_MIDI`).
3. **Polyphonic Modulation Extension (`vst/` & `pd/`):**
   - Extend `vst::IPlugin` with virtual methods (with default no-op implementations so VST2/VST3 and SuperCollider builds do not break):
     - `setNoteModulation(int noteId, int channel, int key, int paramIndex, float offset)` -> emits `CLAP_EVENT_PARAM_MOD` (`note_id`, `port_index = 0`, `channel`, `key`, `param_id`, `amount`).
     - `sendNoteExpression(int noteId, int channel, int key, int expressionId, double value)` -> emits `CLAP_EVENT_NOTE_EXPRESSION`.
   - Expose new Pure Data message selectors in `pd/src/vstplugin~.cpp` routed through the existing lock-free `RTCommandQueue`:
     - `[note_mod <note_id> <channel> <key> <param_index> <offset>(` (allow `-1` as wildcard for `note_id`, `channel`, or `key` per the CLAP spec).
     - `[note_expr <note_id> <channel> <key> <expr_id> <value>(`.
4. **Testing Mode:** Run `[vstplugin~]` in-process (bypassing `PluginBridge` subprocess sandboxing) during Phase 1 so we can debug directly with GDB/LLDB and standard output.

### Phase 2: Deferred Features (Do Not Implement Yet)
- Linux X11 GUI embedding (`clap_plugin_gui` in `vst/WindowX11.cpp`).
- Subprocess IPC serialization (`vst/PluginBridge.cpp` / `vst/PluginClient.cpp`).
- Preset/state serialization (`clap_plugin_state`).
- `CLAP_EVENT_NOTE_END` output forwarding to Pd's info outlet.

---

## 3. Codebase Map (`vstplugin`)
- `vst/Interface.h`: Core interfaces (`IPlugin`, `IFactory`, `IWindow`). Add new virtual polyphonic modulation hooks here with safe default no-ops.
- `vst/Plugin.h` & `vst/Plugin.cpp`: Shared `PluginBase` logic (parameter info caching, command queuing).
- `vst/VST3Plugin.h` & `vst/VST3Plugin.cpp`: Reference implementation for event queues, buffer mapping, and parameter handling.
- `vst/host.cpp`: Factory registration and `.clap` file probing (`dlopen`).
- `pd/src/vstplugin~.h` & `pd/src/vstplugin~.cpp`: Pure Data external glue (`vstplugin_setup`, message handlers, `vstplugin_perform`).
- `CMakeLists.txt` & `vst/CMakeLists.txt`: Build configuration. Ensure Pure Data target (`PD=ON`) builds cleanly without requiring SuperCollider (`SC=OFF`).

---

## 4. Real-Time Audio & C++ Coding Rules
- **Strict Real-Time Safety:** Inside `CLAPPlugin::process()` and `vstplugin_perform()`, **never** allocate memory (`new`, `malloc`, `std::vector::push_back` without `reserve`), lock mutexes, perform file I/O, or log to `stdout`/`stderr`. Pre-allocate all `clap_event_*` buffers and sort events by sample offset (`header.time`) before calling `plugin->process()`.
- **CLAP Event Sorting:** CLAP strictly requires `clap_input_events_t` to be sorted chronologically by `header.time` (sample frame offset within the current block). Always sort or insert events in timestamp order.
- **Wildcard Targeting (`-1`):** Preserve CLAP's 4-tuple voice addressing (`note_id`, `port_index`, `channel`, `key`) where `-1` acts as a wildcard. This allows MPE workflows in Pd to target voices by `channel` alone (`note_id = -1, key = -1`) without manual voice ID tracking.
- **Style Consistency:** Match `Spacechild1/vstplugin`'s existing C++17 conventions, namespace (`vst::`), header guards, and error-logging macros (`LOG_DEBUG`, `LOG_ERROR`).

---

## 5. Build & Verification Workflow (Linux)
1. **Configure & Build Pd External Only:**
   ```bash
   cmake -B build -DPD=ON -DSC=OFF -DBUILD_WINE=OFF -DCMAKE_BUILD_TYPE=Debug
   cmake --build build -j\$(nproc)
   ```
2. **Verify against Surge XT:**
   - Ensure `Surge XT.clap` is installed and discoverable.
   - Test loading via a minimal Pure Data patch (`pd -nogui` or GUI) sending `[open "Surge XT.clap"(`, `[midi 144 60 100(`, and `[note_mod -1 0 60 1 0.5(`.
   - Check that non-CLAP builds or stubbed backends compile cleanly with zero warnings on new virtual methods.

---

## 6. A note on note_mod behaviour

note_mod amounts are passed through unmodified. JUCE-based CLAP plugins (Surge XT, most of the ecosystem) interpret them as normalized deltas (±1 = the parameter's full range, clamped at min/max); strictly spec-compliant plugins interpret them as plain-value deltas. Handle the difference in the Pure data patch, not the host — use [param_range <index>( (returns plain min/max) to scale amounts for spec-literal plugins. note_expr values are absolute with spec-fixed units (see clap/events.h).

Be aware that a JUCE-based plugin will typically return `[param_range <id> 0 1]` because that is what the plugin declares, whereas a spec-literal plugin should return the min/max values in units.
