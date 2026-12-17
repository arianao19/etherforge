# fmdsp — deterministic FM DSP core

[English](DESIGN.md) | Bahasa Indonesia

## Tujuan

`fmdsp` adalah fondasi DSP live-coding dan pengendali synth FM (target akhir M-VAVE FM-1 / DX7-compatible). Fase pertama fokus pada inti sintesis FM deterministik dalam C11 murni, tanpa dependensi eksternal dan tanpa alokasi heap di jalur render/parameter panas.

## Scope fase pertama

- Model 6 operator fixed-point integer; routing tetap 3 pasang modulator→carrier: `op0→op1`, `op2→op3`, `op4→op5`. Output = jumlah carrier `op1`/`op3`/`op5`, saturasi int16.
- Parameter operator: `ratio_q16` (rasio frekuensi Q16.16, 0..32×) dan `level_q15` (0..32767). Frekuensi dasar diberikan saat render sebagai `base_hz_q16`; sample rate disimpan di voice (8000-192000 Hz).
- Sine memakai tabel quarter-wave Q15 tetap (65 nilai) + interpolasi integer; tidak ada floating point pada render sehingga hasil deterministik lintas arsitektur.
- Parameter live disimpan dalam `FmdspLive` berisi `_Atomic int32_t params[12]` plus `_Atomic int32_t attack_frames/release_frames`; audio block melakukan snapshot atomic per parameter di awal blok (tanpa lock/heap). Tidak ada jaminan snapshot lintas parameter yang atomik; penulis mengubah parameter lewat `fmdsp_live_publish`/`fmdsp_live_set`/`fmdsp_live_set_envelope` yang memvalidasi rentang.
- Envelope amplitudo deterministik fixed-point: attack linear 0→32768 selama `attack_frames` (0 berarti langsung penuh), sustain sampai `fmdsp_voice_release`, lalu release linear dari level saat release turun ke 0 selama `release_frames` (0 berarti langsung nol). Semua `uint32_t`/int32 tanpa alokasi.
- State voice (`FmdspVoice`) berisi fase 32-bit per operator, sample rate, dan state envelope (`env_pos`, `env_level_q15`, `releasing`, `release_pos`, `release_start_q15`); seluruhnya fixed/preallocated.

## Batas fase pertama

- Belum ada pengiriman CoreMIDI/BLE, SysEx DX7/FM-1 packing 155-byte, enum algoritma DX7 lengkap, envelope per operator atau ADSR penuh (envelope yang ada hanya attack/release amplitudo per voice), LFO, atau efek. Packing SysEx FM-1 ditunda sampai ada dump perangkat/referensi yang bisa diverifikasi.
- Belum ada audio device callback; `fmdsp_render` adalah fungsi murni yang bisa dipanggil backend CoreAudio/ALSA/`/dev/dsp` atau uji offline.
- Tidak ada perubahan konfigurasi sistem, firewall, atau instalasi paket.

## API inti

- `fmdsp_patch_init_default/validate/set_op/set_envelope`: patch kanonik tervalidasi.
- `fmdsp_live_init/publish/set/set_envelope`: publikasi parameter atomik ke state audio.
- `fmdsp_voice_init/reset/release`: state fase voice; `release` memulai fase release envelope.
- `fmdsp_render(voice, live, base_hz_q16, out, frames)`: render blok int16 (`frames` sampel) tanpa alokasi.

## Tata letak file

- `DESIGN.md`: dokumen ini.
- `fmdsp.h`, `fmdsp.c`: inti FM fixed-point + envelope + atomic live params.
- `fmdsp_cli.c`: CLI offline render `int16_t` little-endian PCM ke stdout/`--out` (`--frames`, `--rate`, `--freq` 1-65535 Hz (batas Q16.16 32-bit), `--attack`, `--release`, `--release-at`, `--op OP:RATIO_Q16:LEVEL_Q15`, `--out`).
- `test_fmdsp.c`: uji validasi patch, render deterministik (termasuk checksum golden yang harus sama di semua arsitektur), modulasi, envelope attack/release, update atomik, validasi argumen.
- `test_cli.sh`: uji determinisme file PCM, ukuran output, ekor release nol, stdout, dan argumen invalid.
- `Makefile`: `make test` (unit + CLI), target `fmdsp_cli`.

## Tahap berikutnya

- Envelope per operator (DX7 EG 4-rate/4-level), LFO dan algoritma DX7, lalu SysEx 155-byte + checksum setelah verifikasi dump FM-1.
- Backend audio/CoreMIDI dan integrasi `wirebus`/`semfs` bila loop perangkat tersedia.
