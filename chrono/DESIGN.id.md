# chrono — tracer ring buffer C11

[English](DESIGN.md) | Bahasa Indonesia

## Tujuan

`chrono` adalah fondasi tracer system/performa ringan untuk `etherforge`:

- Mencatat event bertimestamp monotonic ke ring buffer berukuran tetap yang disediakan pemanggil.
- Tidak ada alokasi heap pada jalur pencatatan/ring; tidak ada dependensi eksternal.
- Fase pertama dibatasi pada proses anak milik sendiri (`chrono run -- CMD ...`), belum attach ke proses lain dan belum melakukan tracer syscall kernel.

## Prinsip dan guardrail

- C11 murni dengan API POSIX tipis untuk jam monotonic dan proses anak.
- Record event berukuran tetap 48 byte; timestamp `CLOCK_MONOTONIC` dalam nanodetik.
- Ring menyimpan kapasitas tetap; saat penuh, event tertua ditimpa dan penghitung `dropped` naik.
- `seq` monoton mulai 1, diberikan oleh ring; celah `seq` tidak terjadi pada ring lokal karena penimpaan menandai `dropped`.
- Tidak ada perubahan konfigurasi sistem, firewall, atau router; tidak ada paket yang dipasang.
- Tracer tidak meng-attach proses milik pengguna lain; hanya proses anak yang dibuat sendiri.

## Struktur event

| Field | Ukuran | Arti |
|---|---:|---|
| `seq` | 8 | nomor urut monoton dari ring |
| `ts_ns` | 8 | timestamp monotonic lokal (ns) |
| `arg0` | 8 | argumen tambahan (mis. durasi/alamat) |
| `arg1` | 8 | argumen tambahan |
| `code` | 8 | kode event (mis. exit status) atau metrik tambahan |
| `pid` | 4 | PID anak/proses pencatat |
| `kind` | 2 | jenis event |
| `flags` | 2 | flag masa depan |

Total tetap 48 byte. Jenis event: `START`, `STOP`, `MARK`, `SYSCALL`, `SIGNAL`, `EXIT`, `SAMPLE`, `RESOURCE`. Untuk `RESOURCE`: `arg0 = maxrss_bytes`, `arg1 = user_cpu_ns`, `code = sys_cpu_ns`. Telemetri diambil dengan `getrusage(RUSAGE_CHILDREN)` setelah `waitpid`; `ru_maxrss` dinormalisasi ke byte (macOS sudah byte, Linux/FreeBSD dikali 1024).

CLI `chrono run` mendukung `--summary` (satu baris ringkas `summary events=... dropped=... exit=... duration_ns=... user_ns=... sys_ns=... maxrss_bytes=...`) dan `--filter K1,K2,...` (`ALL`, `START`, `EXIT`, `RESOURCE`, dst.; nama tidak dikenal keluar dengan kode 2).

## Format output CLI

Setiap event satu baris:

```text
seq=1 ts_ns=... kind=START pid=123 code=0 arg0=0 arg1=0
seq=2 ts_ns=... kind=EXIT pid=123 code=0 arg0=... arg1=0
```

`chrono run -- CMD [ARGS...]` menjalankan child lewat `fork`/`execvp`, mencatat `START` sebelum menunggu, `EXIT` setelah `waitpid` dengan `code` status keluar (atau `128 + sinyal`) dan `arg0` durasi ns, lalu `RESOURCE` dari `getrusage`. Kode keluar CLI mengikuti status child: kode keluarnya sendiri, `128 + n` bila mati oleh sinyal n, 127 bila perintah tidak ditemukan dan 126 bila tidak bisa dieksekusi (konvensi shell; pesan error `execvp` dicetak ke stderr). Selama menunggu child, `chrono` mengabaikan SIGINT dan SIGQUIT seperti `time(1)`: Ctrl-C dari terminal menghentikan child, lalu `chrono` tetap mencetak dan menyimpan hasilnya.

## Integrasi WAL `semfs`

`chrono_wal.h`/`chrono_wal.c` menulis ring event ke WAL `semfs` (`SFW1`) tanpa heap pada jalur pencatatan:

- Satu run = satu file = satu record WAL. Key `p/chrono/<detik_mulai>-<pid>` (namespace path `p` semfs; `<detik_mulai>` adalah waktu Unix saat `chrono` mulai, dicatat sebelum `fork`). Value: semua event hasil `chrono_format_event`, satu baris per event diakhiri newline.
- `chrono run --wal PATH -- CMD...` membuka/membuat WAL (`repair_tail=true`), memuat index semfs, lalu menulis run lewat satu `sf_index_commit` (preflight kapasitas, jadi WAL selalu bisa di-replay `semfsd`) dan `fsync`. Satu record berarti run tidak pernah tersimpan setengah, dan hanya memakai satu slot index.
- PID bisa dipakai ulang oleh OS. Bila nama yang sama sudah ada (PID sama di detik yang sama), run berikutnya diberi akhiran `.1`, `.2`, dst.; run lama tidak pernah ditimpa.
- Listing `/chrono` terurut leksikografis, jadi urut waktu mulai (sampai tahun 2286, saat waktu Unix menjadi 11 digit).
- Gagal membuka/menulis WAL membuat CLI keluar kode 1 (fail-closed); ring tetap dibangun lebih dulu.

## API inti

- `chrono_ring_init(ring, storage, capacity)`: mengikat ring ke storage tetap milik pemanggil.
- `chrono_record(ring, ts_ns, kind, pid, code, arg0, arg1)`: menambah event; `false` hanya untuk argumen tidak valid.
- `chrono_ring_count/at`: membaca event dari yang tertua tanpa salinan.
- `chrono_format_event`: memformat satu event ke buffer pemanggil.
- `chrono_wal_write(path, ring, pid, started)`: menulis seluruh ring sebagai satu file `/chrono/<started>-<pid>` di WAL `semfs`.
- `chrono_now_ns`: jam monotonic lokal.

## Tata letak file

- `DESIGN.md`: dokumen ini.
- `chrono.h`, `chrono.c`: API dan implementasi ring/format/jam.
- `chrono_wal.h`, `chrono_wal.c`: bridge event ring ke WAL `semfs`.
- `chrono_main.c`: CLI `chrono run [--summary] [--filter ...] [--wal PATH] -- CMD...` + telemetri `getrusage`.
- `test_chrono.c`: uji deterministik ring, wrap/dropped, urutan, format, jam monotonic.
- `test_chrono_wal.c`: uji persistensi run ke WAL `semfs` (satu file per run), PID dipakai ulang di detik yang sama (akhiran `.1`), urutan listing, dan replay setelah reopen.
- `test_cli.sh`: uji CLI: event START/EXIT/RESOURCE, filter, summary, exit code, filter invalid, `--wal`.
- `Makefile`: `make test` (unit + WAL + CLI) dan target `chrono` (`SEMFS_DIR ?= ../semfs`).

## Tahap berikutnya

- Backend pengamatan child per OS (mis. ptrace/ktrace pada FreeBSD/Linux atau instrumentasi `chrono_record` di dalam child) dengan batas tetap proses anak sendiri.
- Event sampel periodik dan ekspor binary/teks; tetap zero heap di jalur panas.
