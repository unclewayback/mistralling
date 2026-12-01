# MTS-ESP for Pure Data

A Pure Data port of the [ODDSound MTS-ESP Max Package](https://github.com/ODDSound/MTS-ESP-Max-Package).
It lets a Pd patch act as a client in the [MTS-ESP](http://github.com/ODDSound/MTS-ESP)
microtuning system, retuning in real time from a running master plugin
(e.g. the free OddSound MTSMiniMaster). When no master is connected the
objects fall back to 12-TET tuning.

## Objects

- `[mts-mtof]` - MIDI note to frequency (control rate).
  - Left inlet: MIDI note number as float/int (floats are truncated to int
    before lookup, as in the Max package), a list of note numbers, or bang to
    re-output.
  - Right inlet: MIDI channel 1-16 (0 = unknown), as a float or list. A
    channel list pairs element-wise with a note list.
  - Outlets (left to right): frequency, ratio detune, semitone detune,
    play/ignore flag (1/0). Note lists produce lists at every outlet. Outlets
    fire right to left (Pd convention), so the play/ignore flag arrives
    first, e.g. to control a `[spigot]` before the frequency lands.
- `[mts-mtof~]` - signal-rate version. Left inlet: pitch as signal or float
  (floats truncated). Right inlet: MIDI channel as signal or float. Outlets:
  frequency, ratio detune, semitone detune (signals). Use `[mts-mtof]` at
  note-on to check the play/ignore flag, and `[mts-mtof~]` for continuous
  retuning.
- `[mts-ftom]` - frequency to MIDI note. The note returned is guaranteed to be
  mapped in the master. Left inlet: frequency (float or list); right inlet:
  destination MIDI channel 1-16 (0 = unknown). Outlets: MIDI note number
  (left), MIDI channel (right; 0 if unknown, else 1-16), firing right to
  left so the channel arrives first.

MIDI channel semantics match the Max package: channels 1-16 are converted to
the 0-15 range expected by the MTS-ESP client API; anything else means
"unknown" (-1).

All object instances in a patch share a single MTS-ESP client, so the patch
appears as one client to the master.

## Build

Requires a Pure Data installation for `m_pd.h` (no Pd binary needed to
compile), plus a C compiler and C++ compiler.

```
make                          # Linux, auto-detects extension (.pd_linux)
make PDINC=/path/to/pd/src    # custom m_pd.h location
```

On macOS the default include path is `/Applications/Pd.app/Contents/Resources/src`.
On Windows (MinGW/MSYS2) build with `make` from the MINGW shell (produces
`mts_esp.dll`).

`libMTSClient.cpp` locates the system-installed MTS-ESP dynamic library at
runtime (`libMTS.dylib` on macOS, `libMTS.so` on Linux, `LIBMTS.dll` on
Windows). Install it from the [MTS-ESP release](https://github.com/ODDSound/MTS-ESP)
if a master is to be used; without it the objects still run using 12-TET
tuning.

## Install

```
make install PDLIBDIR=~/.local/lib/pd/extra
```

Then load in a patch with `[declare -lib mts_esp]`, or add `mts_esp` to the
startup libraries in Pd preferences. The folder can also be used as a libdir:
rename/copy it to `mts_esp/` (containing `mts_esp-meta.pd`).

## Notes and differences from the Max package

- Object names differ from Pd's native `[mtof]`/`[ftom]`/`[mtof~]` to avoid
  confusion, mirroring the Max package's `MTS-ESP.*` names.
- Float MIDI notes are truncated to int before lookup (identical to the Max
  objects, unlike Pd's native float-capable `mtof`).
- The hidden `MTS-ESP.mtsclient` registry singleton of the Max package is
  replaced by a shared client inside the single external binary.
- SysEx tuning input (`MTS_ParseMIDIDataU`) is not exposed (parked for now).
- No multichannel (`mc.~`) variant; `[mts-mtof~]` is mono like the plain Max
  object. Multichannel signals connected to its inlets are processed
  sample-by-sample.

## Files

- `source/mts_esp.c` - the three object classes
- `source/libMTSClient.cpp`, `source/libMTSClient.h` - ODDSound MTS-ESP
  client library (unmodified, ISC licence, (C) ODDSound Ltd.)
- `mts-mtof-help.pd`, `mts-mtof~-help.pd`, `mts-ftom-help.pd` - help patches
- `mts_esp-meta.pd` - library metadata
