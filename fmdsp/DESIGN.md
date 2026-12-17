# fmdsp: deterministic FM DSP core

English | [Bahasa Indonesia](DESIGN.id.md)

## Goal

`fmdsp` is the foundation for live-coding DSP and an FM synth controller (final target M-VAVE FM-1 / DX7-compatible). The first phase focuses on a deterministic FM synthesis core in pure C11, with no external dependencies and no heap allocation on the hot render/parameter path.

## First-phase scope

- Fixed-point integer 6-operator model; fixed routing of 3 modulator→carrier pairs: `op0→op1`, `op2→op3`, `op4→op5`. Output = sum of carriers `op1`/`op3`/`op5`, saturated to int16.
- Operator parameters: `ratio_q16` (Q16.16 frequency ratio, 0..32×) and `level_q15` (0..32767). The base frequency is given at render time as `base_hz_q16`; the sample rate is stored in the voice (8000-192000 Hz).
- Sine uses a fixed Q15 quarter-wave table (65 values) + integer interpolation; there is no floating point in rendering, so the results are deterministic across architectures.
- Live parameters are stored in `FmdspLive`, which holds `_Atomic int32_t params[12]` plus `_Atomic int32_t attack_frames/release_frames`; the audio block takes an atomic snapshot per parameter at the start of the block (no lock/heap). There is no guarantee that the snapshot is atomic across parameters; writers change parameters through `fmdsp_live_publish`/`fmdsp_live_set`/`fmdsp_live_set_envelope`, which validate ranges.
- Deterministic fixed-point amplitude envelope: linear attack 0→32768 over `attack_frames` (0 means full immediately), sustain until `fmdsp_voice_release`, then a linear release from the level at release time down to 0 over `release_frames` (0 means zero immediately). All `uint32_t`/int32, no allocation.
- Voice state (`FmdspVoice`) holds a 32-bit phase per operator, the sample rate, and envelope state (`env_pos`, `env_level_q15`, `releasing`, `release_pos`, `release_start_q15`); all fixed/preallocated.

## First-phase limits

- No CoreMIDI/BLE sending yet, no DX7/FM-1 155-byte SysEx packing, no full DX7 algorithm enum, no per-operator envelope or full ADSR (the existing envelope is only per-voice amplitude attack/release), no LFO, and no effects. FM-1 SysEx packing is postponed until a device dump or verifiable reference is available.
- No audio device callback yet; `fmdsp_render` is a pure function that can be called by a CoreAudio/ALSA/`/dev/dsp` backend or by offline tests.
- No changes to system configuration or firewall, and no package installation.

## Core API

- `fmdsp_patch_init_default/validate/set_op/set_envelope`: validated canonical patch.
- `fmdsp_live_init/publish/set/set_envelope`: atomic parameter publishing to the audio state.
- `fmdsp_voice_init/reset/release`: voice phase state; `release` starts the envelope release phase.
- `fmdsp_render(voice, live, base_hz_q16, out, frames)`: renders an int16 block (`frames` samples) without allocation.

## File layout

- `DESIGN.md`: this document.
- `fmdsp.h`, `fmdsp.c`: fixed-point FM core + envelope + atomic live params.
- `fmdsp_cli.c`: offline CLI that renders `int16_t` little-endian PCM to stdout/`--out` (`--frames`, `--rate`, `--freq` 1-65535 Hz (32-bit Q16.16 limit), `--attack`, `--release`, `--release-at`, `--op OP:RATIO_Q16:LEVEL_Q15`, `--out`).
- `test_fmdsp.c`: tests for patch validation, deterministic rendering (including a golden checksum that must match on all architectures), modulation, attack/release envelope, atomic updates, and argument validation.
- `test_cli.sh`: tests for PCM file determinism, output size, zero release tail, stdout, and invalid arguments.
- `Makefile`: `make test` (unit + CLI), `fmdsp_cli` target.

## Next steps

- Per-operator envelope (DX7 EG 4-rate/4-level), LFO and DX7 algorithms, then 155-byte SysEx + checksum after verifying an FM-1 dump.
- Audio/CoreMIDI backend and `wirebus`/`semfs` integration when a device loop is available.
