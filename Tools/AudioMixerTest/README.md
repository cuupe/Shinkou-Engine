# Shinkou Audio Mixer Test

`shinkou_audio_mixer_test` is a native Win32 host for `AudioSystem`. It uses
common controls and does not create an engine window or a graphics device.
The four mono test tones use `AudioSystem::load_pcm` with about 750 KiB of
shared float samples. Startup requires no temporary files or writable directory.
External WAV, MP3 and FLAC files use streamed playback when miniaudio is enabled.

## Mix a signal

1. Start with a low Master level. Click **Play** on one tone or **Play all**.
   Each tone has a dedicated track and a default bus. The two sliders on a tone
   control voice volume and pan. Bus faders, **Mute** and **Solo** affect the mix.
2. Under **Inserts and routing**, select a bus or test track, choose an effect
   and click **Add**. The second row selects a specific insert. **Duplicate**,
   **Up**, **Down**, **Remove** and **Bypass** edit that chain.
3. Choose a parameter on the third row. The slider reads its range and step
   from `audio_effect_parameters()`. Cutoff uses a logarithmic scale up to the
   mix rate's usable band. **Default** resets that parameter. Drag events are
   coalesced on the 50 ms UI timer and flushed before changing selections.
4. For a parallel return, select Music and send to UI. Add a fully wet delay
   on UI. Click **Route** on Music to apply its send level, pre/post choice
   and sidechain source. **Pre-fader** keeps the send independent of the Music
   fader. Mute silences both paths. For ducking, add a compressor on Music,
   choose Voice as its sidechain and click **Route**. Cycles are rejected and
   controls return to the last valid settings.

The tool exposes one adjustable bus send and one sidechain key per non-master
strip. The engine API allows additional routes. Insert edits use
`try_set_bus_effects` or `try_set_track_effects`. Routing uses `mix_snapshot`
and `apply_mix`. The UI reads `bus_meter`, `track_meter` and `diagnostics`.
Peaks and RMS display dBFS with a −120 dBFS floor. Clips count samples above
unity. Mix budget overruns and short or invalid mixer blocks are separate
counters. The latter cannot measure hardware driver dropouts.

## Save or load inserts

**Save FX** writes the selected target's ordered insert chain. **Load FX**
replaces only that chain, so a bus preset can also be applied to a track.
Faders, routes, running filter state and delay history are outside the file.

```cpp
#include "shinkou/audio/AudioPreset.h"

std::string error;
std::vector<shinkou::audio::AudioEffectDesc> chain;
if (shinkou::audio::load_audio_preset(path, chain, error))
    audio.try_set_bus_effects(shinkou::audio::AudioBus::Music, std::move(chain));
```

The UTF-8 text format starts with `ShinkouFX 1 <count>`. Each insert records
the numeric built-in type ID, bypass bit, quoted name and number of named float
fields, followed by the fields. Missing fields inherit descriptor defaults.
The reader rejects unknown versions, malformed records, duplicate or invalid
parameters, names over 512 bytes, files over 256 KiB and chains over 64 inserts.
Custom processor factories are runtime objects and cannot be saved. Saves use
a sibling staging directory and rename. On read failure the destination vector
is unchanged. Call these file helpers on the control thread.

## Build and smoke check

The standalone CMake project only builds the five audio translation units
and the selected target. Point it at a local miniaudio header for playback.
Omit that option for a device-free build with the silent backend and WAV codec.

```powershell
cmake -S Tools/AudioMixerTest -B out/audio-only -G "MinGW Makefiles" -DMINIAUDIO_INCLUDE_DIR=out/build/mingw-debug/pinned-src/miniaudio
cmake --build out/audio-only --target shinkou_audio_tests --parallel 1
ctest --test-dir out/audio-only --output-on-failure
cmake --build out/audio-only --target shinkou_audio_mixer_test --parallel 1
```

The device-free `shinkou_audio_tests` includes preset round trips and malformed
input checks. To exercise the native controls separately, start the utility,
play one tone, add a delay, and stop the tone to check its tail. Save the chain,
remove the delay, then load it on another track. Try a send to the same bus to
check rejection. Built-in tones should work even with an unavailable TEMP directory.
