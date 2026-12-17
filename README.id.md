# etherforge

[English](README.md) | Bahasa Indonesia

Kumpulan komponen sistem kecil dalam C11 murni untuk jaringan rumah/lab: transport UDP real-time, filesystem virtual berbasis WAL yang tersinkron antar-node, tracer proses, dan inti synth FM. Semua modul tanpa dependensi eksternal (kecuali FUSE yang opsional), tanpa heap di jalur panas, dan dirancang *fail-closed*.

> **Status:** prototipe yang sudah diuji lintas platform. Sync antar-node bisa dienkripsi dan diautentikasi dengan `--sync-key`. Lihat [Keamanan](#keamanan).

## Daftar isi

- [Arsitektur](#arsitektur)
- [Modul](#modul)
- [Platform yang didukung](#platform-yang-didukung)
- [Mulai cepat](#mulai-cepat)
- [Build dan tes](#build-dan-tes)
- [Pemakaian](#pemakaian)
  - [semfsd: filesystem + sync](#semfsd-filesystem--sync)
  - [Akses lewat FUSE](#akses-lewat-fuse)
  - [Akses lewat 9P](#akses-lewat-9p)
  - [chrono: tracer proses](#chrono-tracer-proses)
  - [fmdsp: synth FM offline](#fmdsp-synth-fm-offline)
  - [wirebus probe: uji jaringan](#wirebus-probe-uji-jaringan)
- [Jaminan data](#jaminan-data)
- [Batas yang diketahui](#batas-yang-diketahui)
  - [Kapasitas](#kapasitas)
- [Keamanan](#keamanan)
- [Struktur repositori](#struktur-repositori)
- [Konvensi pengembangan](#konvensi-pengembangan)
- [Dokumen lanjutan](#dokumen-lanjutan)

## Arsitektur

```
             klien 9P (AF_UNIX)        mount FUSE         chrono run --wal
                     │                     │                    │
                     ▼                     ▼                    │
              ┌─────────────┐       ┌────────────┐              │
              │   semfsd    │       │ semfs_fuse │              │
              └──────┬──────┘       └─────┬──────┘              │
                     │   sf_index_write / sf_index_commit       │
                     ▼                     ▼                    ▼
              ┌──────────────────────────────────────────────────────┐
              │ index (arena tetap)  ◄── replay ──  WAL "SFW1" (CRC)  │
              └──────────────────────────────────────────────────────┘
                     │ record WAL (fragmen "SS", resend "SR")
                     ▼
              ┌─────────────┐   UDP, jitter buffer, SACK, XOR FEC   ┌─────────────┐
              │ wirebus v2  │ ◄───────────────────────────────────► │ wirebus v2  │
              └─────────────┘                                        └─────────────┘
                  node A                                                 node B
```

- **WAL** adalah satu-satunya sumber kebenaran. Index dibangun ulang dari WAL saat start.
- Setiap tulisan melewati satu jalur: *preflight* kapasitas → append WAL → terapkan ke index → `fsync`. Karena itu WAL tidak pernah berisi record yang gagal di-replay.
- `wirebus` hanya pipa transport. Sinkronisasi mengirim record WAL apa adanya beserta stempelnya (origin, oseq, Lamport). Jumlah node bebas: setiap node menyimpan version vector, setiap key adalah register *last-writer-wins*, dan record diteruskan antar peer, jadi semua node konvergen ke isi yang sama (lihat [semfs/DESIGN.id.md](semfs/DESIGN.id.md#replikasi-n-node-version-vector--lww)).

## Modul

| Modul | Isi | Dokumen |
|---|---|---|
| [`wirebus`](wirebus/) | Transport UDP v2: jitter buffer adaptif, SACK, retry berbasis deadline, paritas XOR, `probe` untuk benchmark | [DESIGN](wirebus/DESIGN.id.md) |
| [`semfs`](semfs/) | WAL `SFW1`, graph/directory index, server 9P2000, daemon `semfsd` dengan sync N node (version vector + LWW + GC tombstone), adapter FUSE | [DESIGN](semfs/DESIGN.id.md) |
| [`chrono`](chrono/) | Tracer `chrono run -- CMD`: event START/EXIT/RESOURCE (48 byte per event) di ring buffer, bisa ditulis ke WAL semfs | [DESIGN](chrono/DESIGN.id.md) |
| [`fmdsp`](fmdsp/) | Inti synth FM 6 operator fixed-point (deterministik lintas arsitektur), envelope, CLI render PCM | [DESIGN](fmdsp/DESIGN.id.md) |

Dependensi antarmodul: `semfs` memakai `wirebus` (transport dan `monotime.h`), `chrono` memakai `semfs` (WAL + index) dan `wirebus/monotime.h`. `fmdsp` berdiri sendiri.

## Platform yang didukung

Kode memakai C11 + POSIX.1-2008, dengan fallback C99 + POSIX.1-2001 untuk sistem lama. Byte order selalu diserialisasi eksplisit, jadi tidak bergantung pada endianness, dan `off_t` 64-bit dipaksa lewat `-D_FILE_OFFSET_BITS=64`. Satu-satunya bagian non-POSIX adalah adapter FUSE (opsional).

Matriks yang **sudah diverifikasi** (18 Desember 2026; semua baris dijalankan pada kode final):

| OS | Arsitektur | Kompiler / libc | `make test` C11 | C99 (`STD=-std=c99`) | ASan + UBSan | FUSE nyata |
|---|---|---|---|---|---|---|
| macOS 27 | arm64 | Apple clang | ✅ | ✅ | ✅ | ✅ macFUSE |
| Debian 12 (Raspberry Pi OS) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | ✅ | ✅ fuse3, v9fs (9P) |
| FreeBSD 15.1 | amd64 | clang 19.1 | ✅ | ✅ | ✅ | ✅ fusefs |
| FreeBSD 15.1 (lib32) | i386 | clang 19.1 `-m32` | ✅ | - | - | - |
| FreeBSD 13.0 (VM UTM) | arm64 | clang 11.0.1 | ✅ | ✅ | - | - |
| OpenBSD 8.0 (VM UTM) | arm64 | clang 22.1.6 | ✅ | ✅ | - (tidak ada ASan di target ini) | - |
| Mac OS X 10.6.8 Snow Leopard (VM UTM) | x86_64 | clang dengan SDK 10.6, di-build di macOS 27 | ✅ | ✅ | - | - |
| Windows XP + Cygwin 2.5.2 (VM UTM) | i386 | gcc 5.4.0, newlib | ✅ | ✅ | - | - |
| Userland FreeBSD 10.4, 2017 (chroot) | amd64 | clang 3.4.1 | ✅ | ✅ | - | - |
| Userland FreeBSD 9.3, 2014 (chroot) | amd64 | gcc 4.2.1, clang 3.4.1 | ✅ clang | ✅ gcc, clang | - | - |
| Debian 12 (container) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | - | - |
| Alpine 3.25 (container) | aarch64 | gcc 15.2, **musl** | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | x86_64 | gcc 15.2, musl | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | **s390x big-endian** | gcc 15.2, musl | ✅ | ✅ | - | - |
| Debian 8 jessie, 2015 (container) | aarch64 | gcc 4.9.2, glibc 2.19 | ✅ | ✅ | - | - |
| Ubuntu 14.04, 2014 (container) | aarch64 | gcc 4.8.4, glibc 2.19 | ✅ | ✅ | - | - |
| CentOS 7, 2014 (container) | aarch64 | gcc 4.8.5, glibc 2.17 | ✅ | ✅ | - | - |
| Debian 7 wheezy, 2013 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.7.2, glibc 2.13 | ✅ | ✅ | - | - |
| Debian 6 squeeze, 2011 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.4.5, glibc 2.11 | - (tanpa C11) | ✅ | - | - |

Dengan `-Werror` di semua baris. gcc 4.8 tidak punya `<stdatomic.h>`: fmdsp otomatis memakai fallback `volatile` (aman karena hanya load/store relaxed int32 selaras). Jalur jam Darwin lama (`mach_absolute_time`) dijalankan di `test_frame` dengan `CLOCK_MONOTONIC` disembunyikan. Binary Snow Leopard di-cross-build di macOS 27 (target deployment 10.6, jadi memakai jalur jam `mach_absolute_time`) lalu dijalankan di instalasi 10.6.8 asli. XP butuh paket Cygwin `gcc-core`, `make`, dan `diffutils`. Tes properti dan stress: lihat [Build dan tes](#build-dan-tes).

**Sistem lama dan khusus** (belum ada mesinnya untuk diuji, jadi statusnya *belum diverifikasi*; jalur kodenya sudah ada):

| Sistem | Cara build | Catatan |
|---|---|---|
| Toolchain native Mac OS X 10.6 (Xcode 3.2, gcc 4.2 / clang 1.x) | `make test STD=-std=c99` | Berjalan di 10.6.8 sudah diverifikasi di atas dengan binary hasil cross-build; build dengan Xcode 3.2 sendiri belum diuji. FUSE: OSXFUSE lama tidak menyediakan fuse3, jadi pakai 9P |
| Linux lebih lama, glibc < 2.11 (CentOS 5, kernel 2.6.18) | `make test STD=-std=c99 LDLIBS=-lrt` | `-lrt` untuk `clock_gettime`. glibc 2.11 dengan gcc 4.4 sudah diverifikasi (Debian 6 di atas); gcc 4.1 seharusnya bisa dengan C99, tetapi belum diuji |
| Kernel FreeBSD lama (8 sampai 10) | `make test` (clang) atau `STD=-std=c99` (gcc 4.2 base) | Userland 9.3 dan 10.4 (libc, compiler) sudah diverifikasi di atas, tetapi di chroot pada kernel 15.1; kernel lamanya sendiri belum diuji. API yang dipakai (`poll`, `pread`, `writev`, `fcntl` lock, `getaddrinfo`, `CLOCK_MONOTONIC`) sudah ada sejak FreeBSD 7 |
| OpenBSD lama (sebelum 8.0) | `make test STD=-std=c99` (gcc 4.2.1 base di rilis lama) | OpenBSD 8.0 sudah diverifikasi di atas. VM OpenBSD 6.0 sudah dicoba, tapi instalasinya tidak selesai. `make` BSD didukung |
| Windows 10/11 | WSL2 (direkomendasikan) atau Cygwin/MSYS2 | - |
| Big-endian lain (PowerPC, MIPS, SPARC) | `make test` | s390x big-endian sudah lulus; format sama karena diserialisasi byte demi byte |

## Mulai cepat

```sh
cd etherforge
make test        # semua modul berurutan, berhenti di kegagalan pertama
```

Kebutuhan minimum: kompiler C99 atau lebih baru dan `make` (GNU make atau BSD make). Default `-std=c11`; kompiler lama memakai `make STD=-std=c99` (lihat [Platform](#platform-yang-didukung)). Opsional: `pkg-config` + fuse3 untuk `semfs_fuse`.

Baru mengenal kodenya? [docs/WALKTHROUGH.id.md](docs/WALKTHROUGH.id.md) memberi urutan membaca kode dan menjalankan sync tiga node di satu mesin.

## Build dan tes

`make test` dan `make clean` di root menjalankan target yang sama di keempat modul. Setiap modul juga punya `Makefile` sendiri yang bisa dijalankan dari foldernya; variabel di bawah berlaku di keduanya.

| Perintah | Fungsi |
|---|---|
| `make test` | Build + seluruh tes modul |
| `make test WERROR=-Werror` | Mode ketat: warning dianggap error (dipakai untuk verifikasi) |
| `make test CC=gcc` / `CC=clang` / `CC="cc -m32"` | Pilih kompiler/target. `CC` juga bisa dari environment |
| `make CFLAGS="..."` | Ganti seluruh flag, misalnya untuk sanitizer (lihat di bawah) |
| `make test CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576"` | Ubah kapasitas saat compile (lihat [Kapasitas](#kapasitas)) |
| `make test STD=-std=c99` | Mode C99 untuk kompiler lama (gcc < 4.7, Xcode 3). Shim `_Static_assert` dan atomics aktif otomatis |
| `make test LDLIBS=-lrt` | glibc < 2.17 (mis. CentOS 6): `clock_gettime` ada di `librt` |
| `make -C semfs stress` | Uji properti acak panjang: 2000 seed × 1000 langkah merge 4 node (±2 menit) |
| `make -C semfs benchmark` | Benchmark index + WAL (`./bench [entri] [byte]`) |
| `make clean` | Hapus hasil build |
| `make -C semfs semfs_fuse` | Build adapter FUSE (perlu fuse3) |
| `sh semfs/test_fuse_mount.sh` | Uji mount FUSE kernel nyata (manual, tidak mengubah konfigurasi sistem) |
| `sh semfs/test_9p_mount.sh` | Mount v9fs Linux ke `semfsd` (manual, butuh `sudo` untuk `mount`) |
| `make -C wirebus test-probe` | Uji `probe` v2 di loopback |

`-Werror` sengaja tidak aktif default, supaya build tidak gagal hanya karena kompiler versi baru menambah jenis warning.

**Sanitizer** (ASan + UBSan):

```sh
SAN='-O1 -g -std=c11 -Wall -Wextra -Werror -pedantic -D_FILE_OFFSET_BITS=64 -I../wirebus -I../semfs -fsanitize=address,undefined -fno-omit-frame-pointer'
for m in wirebus semfs chrono fmdsp; do (cd "$m" && make clean && make test CFLAGS="$SAN") || break; done
```

**Cakupan tes:**

| Tes | Isi |
|---|---|
| `test_wal` | Replay, torn tail (termasuk record robek diikuti nol), CRC rusak, lock antarproses dan dalam proses, campuran record v1/v2, record meta (NOOP/IDENT/HORIZON), stempel terlindungi CRC, window baca setelah truncate dan buka ulang, append gagal (batas ukuran file) tidak meninggalkan byte |
| `test_index` | Compaction arena dan slot, preflight kapasitas, semantik `pwrite`/truncate, create/remove/rename, tag/edge ikut pindah saat rename dan ikut terhapus saat unlink |
| `test_gc` | Index 8 slot: tombstone menahan key baru, horizon membuang tepat tombstone yang stabil, record `HORIZON` membuat replay identik, origin tak dikenal di bawah watermark ditolak, horizon tanpa peer tidak melebihi Lamport, tabel origin penuh ditolak sebelum masuk WAL |
| `test_converge` | Uji properti acak terhadap oracle: 4 node, tulis/hapus/kirim acak (termasuk duplikat), restart (replay), GC. Setelah tiap ronde semua node harus sama dengan oracle `max(lamport, origin)` per key. Deterministik per seed: `./test_converge SEED_COUNT STEPS` |
| `test_sync` | Fragmen, gap/resend, duplikat, LWW dengan tie-break origin, relay lewat node ketiga, zombie kalah dari tombstone, penolakan (gap origin, origin sendiri, origin tak dikenal di bawah watermark), retire (cut maksimum saat konkuren, tulisan sebelum cut tetap sampai, node yang di-retire jadi baca-saja, replay) |
| `test_p9`, `test_p9_server` | Batas `msize`, listing direktori per entri utuh, `OTRUNC`, `create`/`remove`/`wstat`; `test_p9_server` menguji socket `semfsd` sungguhan (frame terpecah dan oversized, disconnect, mode `0600`) |
| `test_auth` | Vektor SHA-256, HMAC RFC 4231, ChaCha20 RFC 8439, tamper, kunci salah, refleksi, replay epoch, replay di dalam epoch (jendela 64), isolasi kunci antar-link, kunci channel TCP dan UDP terpisah |
| `test_daemon` | End-to-end lewat UDP terenkripsi: 2 node, IPv6 bila tersedia, konvergensi tulisan konkuren, peer dijeda 1,5 detik, rantai 3 node A-B-C (relay dua arah), `--retire` lewat CLI lalu tersinkron ke node lain, key longgar ditolak, `chrono` ditolak saat WAL dipegang, catch-up 3000 record lewat TCP dan sekali lagi dengan TCP diblokir (hanya `wirebus`, keadaan akhir sama) |
| `test_mount`, `test_fuse_mount.sh`, `test_9p_mount.sh` | Adapter mount, mount FUSE nyata, mount 9P Linux nyata |
| `test_fuzz` | Semua parser yang membaca byte dari peer atau klien (frame `wirebus`, SACK dan parity, paket tersegel, record WAL dan file WAL utuh, fragmen sync dan payload terkemas, request 9P), diberi input valid yang dimutasi dan input berformat benar dengan field bermusuhan. Cek: output dalam batas, paket palsu atau replay tidak pernah terbuka, record yang lolos parse tidak punya byte sisa, WAL hasil merge di-replay ke version vector yang sama. Hanya library standar; deterministik per seed: `./test_fuzz ITERASI SEED`, paling baik di bawah sanitizer di atas |
| `test_frame`, `test_transport` | Format datagram, jitter buffer, SACK, paritas; jam fallback (jalur Snow Leopard/`gettimeofday`), seq habis dan restart stream |

Suite semfs juga pernah dijalankan dengan kapasitas besar (`SF_WAL_VALUE_MAX=1 MiB`, index 32 MiB, 16384 entri).

**Benchmark** (`make -C semfs benchmark`; file 256 B, setiap tulisan di-flush ke media):

| Operasi | macOS arm64, SSD USB | Pi 4 aarch64, SSD USB | FreeBSD amd64, ZFS |
|---|---:|---:|---:|
| create / rewrite | 3,8 / 3,8 ms | 1,1 / 1,2 ms | 0,81 / 0,82 ms |
| lookup acak (termasuk `snprintf` nama) | 0,15 µs | 0,67 µs | 0,55 µs |
| replay WAL saat start | 0,44 µs/record | 1,25 µs/record | 1,21 µs/record |
| sync live lewat `wirebus`, record 316 byte, 2 node di localhost | 363 KB/s | - | - |
| catch-up lewat TCP, 100.000 record 316 B (31 MB), localhost | 86 MB/s | 18,5 MB/s | 36,8 MB/s |

Waktu tulis adalah biaya fisik flush cache disk (tanpa `F_FULLFSYNC`, macOS mencatat 16 µs, tetapi data masih di cache dan bisa hilang saat listrik padam). Di luar flush, CPU per tulisan sekitar 16 µs. Lookup memakai hash FNV-1a open addressing, replay memakai CRC slicing-by-8 dan membaca log lewat window 320 KiB (sebelumnya dua `pread` per record, 3,4x sampai 5,6x lebih lambat), dan jalur tulis satu `writev` per record. Sync live mengirim satu payload per slot 2,5 ms dan mengemas record kecil ke dalamnya, jadi satu link membawa paling banyak sekitar 400 KB/s; itu batas pacing `wirebus`, bukan CPU. Peer yang tertinggal lebih dari 1000 record menerima backlog-nya lewat satu stream TCP, dan di sana batasnya CPU (HMAC-SHA256, dan satu `writev` per record yang di-merge). Tes 3000 record di `test_daemon` selesai dalam 0,05 detik lewat TCP dan 2,5 detik dengan `wirebus` saja.

## Pemakaian

### semfsd: filesystem + sync

Satu node, akses lewat socket 9P lokal:

```sh
cd semfs && make semfsd
./semfsd --wal ~/brain.wal --socket /tmp/semfs.sock
```

Beberapa node yang saling sinkron, terenkripsi dengan kunci bersama. Setiap node cukup mengenal sebagian node lain (maks. 8 peer per daemon); record diteruskan, jadi graf yang terhubung (rantai, bintang, mesh) sudah cukup:

```sh
# sekali: buat kunci, salin ke node lain lewat kanal aman (scp/ssh)
(umask 077 && head -c 32 /dev/urandom > sync.key)

# node A (192.0.2.10)
./semfsd --wal a.wal --socket /tmp/a.sock \
  --sync-port 31001 --sync-peer 192.0.2.5:31002 \
  --sync-session 101 --sync-peer-session 102 --sync-key sync.key

# node B (192.0.2.5): terhubung ke A dan C
./semfsd --wal b.wal --socket /tmp/b.sock \
  --sync-port 31002 --sync-session 102 --sync-key sync.key \
  --sync-peer 192.0.2.10:31001 --sync-peer-session 101 \
  --sync-peer 192.0.2.7:31003 --sync-peer-session 103

# node C (192.0.2.7): hanya kenal B, tetap menerima tulisan A lewat B
./semfsd --wal c.wal --socket /tmp/c.sock \
  --sync-port 31003 --sync-peer 192.0.2.5:31002 \
  --sync-session 103 --sync-peer-session 102 --sync-key sync.key
```

Node baru (WAL kosong) menolak tulisan lokal sampai log semua peer-nya tersusul sekali; setelah itu berjalan normal.

**Mengeluarkan node yang hilang selamanya** (disk rusak, perangkat dijual). Node itu menahan GC tombstone sampai dikeluarkan:

```sh
./semfsd --wal b.wal --members            # daftar penulis: origin, jumlah tulisan, status
# hentikan semfsd di node ini dulu (WAL dikunci), lalu:
./semfsd --wal b.wal --retire 3323322723  # origin dari --members
# jalankan semfsd lagi: record RETIRE tersinkron ke semua node
```

Jalankan di node yang sudah tersusul (kolom `writes` origin itu sama di semua node). Hapus juga `--sync-peer` miliknya dari node yang dulu terhubung langsung, karena link yang tidak pernah terdengar juga menahan GC.

| Opsi | Keterangan |
|---|---|
| `--wal PATH` | File WAL (dibuat bila belum ada). Hanya satu proses boleh memegangnya |
| `--socket PATH` | Socket 9P `AF_UNIX`, mode `0600`. Maks 103 byte di macOS/BSD, 107 di Linux |
| `--sync-port PORT` | Port UDP lokal. Dengan `--sync-key`, juga port TCP bernomor sama untuk catch-up (buka keduanya di firewall) |
| `--sync-peer ADDR` | `IPv4:PORT`, `[IPv6]:PORT`, atau `hostname:PORT`. Boleh diulang (maks. 8) |
| `--sync-session ID` | Id sesi `wirebus` node ini |
| `--sync-peer-session ID` | Id sesi peer, dipasangkan dengan `--sync-peer` sesuai urutan. Semua id wajib berbeda |
| `--sync-key FILE` | Kunci bersama (≥ 32 byte acak, mode `0600`). Mengaktifkan enkripsi + autentikasi. Tanpa opsi ini daemon memberi peringatan dan mengirim plaintext |
| `--wifi` | Profil `wirebus` untuk Wi-Fi (cadangan burst lebih besar) |

`SIGINT`/`SIGTERM` menghentikan daemon dengan rapi: koneksi ditutup, WAL di-`fsync`, socket dihapus.

### Akses lewat FUSE

```sh
make -C semfs semfs_fuse
mkdir -p ~/brain
./semfs/semfs_fuse --wal ~/brain.wal ~/brain        # tambah -f untuk foreground
umount ~/brain                                      # Linux: fusermount3 -u ~/brain
```

Yang didukung: `getattr`, `readdir`, `open`, `read`, `write` (semantik `pwrite`), `truncate`, `create`, `mkdir`, `unlink`, `rmdir`, `rename`, serta `utimens`/`chmod`/`chown` (diterima, tidak disimpan). Shell `>`, `>>`, `dd conv=notrunc`, `mkdir`, `mv` (file dan folder berisi), `rm`, `rmdir` sudah diuji di mount nyata. Rename folder yang berisi dijawab `EXDEV`, sehingga `mv` otomatis menyalin lalu menghapus. Adapter memegang WAL secara eksklusif, jadi jangan menjalankannya bersamaan dengan `semfsd` pada WAL yang sama.

### Akses lewat 9P

`semfsd` melayani 9P2000 di socket `AF_UNIX`, maksimal 4 klien sekaligus dan 32 fid per sesi. Message yang didukung: `version`, `attach`, `walk`, `open` (termasuk `OTRUNC`), `create` (file dan direktori), `read`, `write`, `stat`, `wstat` (rename dalam direktori yang sama dan ubah panjang; mode/waktu diterima tanpa disimpan), `remove` (direktori harus kosong), `clunk`, `flush`. `auth` ditolak; akses dibatasi permission socket. `msize` dinegosiasikan (256 sampai 65536) dan dipatuhi di setiap balasan.

Linux bisa me-mount-nya dengan klien 9P kernel; `sh semfs/test_9p_mount.sh` menjalankan operasi file yang sama dengan uji FUSE terhadapnya:

```sh
sudo mount -t 9p -o trans=unix,version=9p2000,dfltuid=$(id -u),dfltgid=$(id -g) /tmp/semfs.sock /mnt
```

plan9port seharusnya juga bisa (`9p -a unix!/tmp/semfs.sock ls /`); belum diuji.

### chrono: tracer proses

```sh
cd chrono && make chrono
./chrono run -- /bin/sleep 1                      # event START/EXIT/RESOURCE
./chrono run --summary -- make -C ../fmdsp test   # ringkasan durasi, CPU, maxrss
./chrono run --filter EXIT -- ls                  # hanya jenis tertentu
./chrono run --wal ~/brain.wal -- ./build.sh      # simpan ke semfs: /chrono/<detik_mulai>-<pid>
```

Satu run disimpan sebagai satu file (satu baris per event) dalam satu record WAL, jadi tidak pernah tersimpan setengah. Exit code `chrono` mengikuti perintah yang dijalankan: 127 bila perintah tidak ditemukan, 126 bila tidak bisa dieksekusi, 128+n bila mati oleh sinyal n, dan 1 bila `chrono` sendiri gagal (misalnya WAL sedang dipegang `semfsd`). Selama menunggu, `chrono` mengabaikan SIGINT/SIGQUIT seperti `time(1)`, sehingga Ctrl-C menghentikan perintah tetapi hasilnya tetap dilaporkan. Untuk merekam ke node yang sedang berjalan, tulis ke WAL yang tidak dipakai daemon, atau hentikan daemon dulu.

### fmdsp: synth FM offline

```sh
cd fmdsp && make fmdsp_cli
./fmdsp_cli --frames 48000 --rate 48000 --freq 440 --attack 480 --release 4800 \
  --release-at 24000 --op 0:131072:12000 --out tone.pcm
# Putar (PCM s16le mono):  ffplay -f s16le -ar 48000 -ac 1 tone.pcm
```

`--freq` 1 sampai 65535 Hz (batas Q16.16), `--rate` 8000 sampai 192000 Hz. Output deterministik: input yang sama menghasilkan byte yang sama di semua arsitektur.

### wirebus probe: uji jaringan

```sh
cd wirebus && make probe
./probe serve 192.0.2.5 192.0.2.10                     # sisi server (IPv4 atau IPv6)
./probe ping  192.0.2.10 192.0.2.5                     # RTT v1
./probe v2 ping 192.0.2.10 192.0.2.5 burst 30 42       # aliran v2: clean|random|burst
./probe serve fd00::5 fd00::10                             # IPv6; link-local: fe80::1%en0
sh mesh.sh 30 42                                           # uji 3 node (butuh SSH ke node)
```

Cara membaca hasil dan baseline pengukuran ada di [wirebus/DESIGN.id.md](wirebus/DESIGN.id.md).

## Jaminan data

| Aspek | Jaminan |
|---|---|
| Integritas | Setiap record WAL ber-CRC32. Ekor robek (append terputus atau zero-fill setelah crash) dipotong saat open. Record rusak di tengah membuat open gagal tanpa memotong apa pun, jadi record valid sesudahnya tidak hilang |
| Atomisitas | Preflight kapasitas sebelum append: WAL dan index tidak pernah berbeda, dan replay selalu berhasil |
| Durabilitas | Tulisan 9P/FUSE di-flush ke media sebelum dibalas sukses, tahan listrik padam: `fsync`, atau `F_FULLFSYNC` di macOS (di sana `fsync` hanya sampai cache disk). WAL dan file epoch di-flush sebelum apa pun dikirim ke peer, jadi crash tidak pernah menarik kembali tulisan atau nonce yang sudah dilihat node lain |
| Penulis tunggal | Lock `fcntl` antarproses + registri dev/inode dalam proses. Penulis kedua gagal, tidak menimpa |
| Konsistensi sync | Semua node yang sudah saling menerima log berisi sama per key (*strong eventual consistency*), diuji dengan oracle acak (`test_converge`). Version vector sama |
| Konflik | Tulisan konkuren ke key yang sama: stempel `(lamport, origin)` terbesar menang di semua node, termasuk melawan hapus (tombstone). Tanpa rebase, tanpa rollback |
| Tulisan ganda / hilang | Dedup per dot `(origin, oseq)`. Lubang di stream satu origin, dot milik sendiri yang kembali (restore backup), atau node asing dengan stempel di bawah horizon GC ditolak (*fail-closed*) |
| Rename | Dua record (tulis nama baru, lalu hapus nama lama). Crash di antaranya menyisakan kedua nama, tidak pernah kehilangan keduanya |
| Paket sync (dengan `--sync-key`) | Dienkripsi ChaCha20 dan diautentikasi HMAC-SHA256 (encrypt-then-MAC). Paket palsu, rusak, atau replay dari sesi lama dibuang seperti paket hilang |

## Batas yang diketahui

| Area | Batas | Alasan / jalan keluar |
|---|---|---|
| Kapasitas | Tetap saat compile (default di bawah). Penulisan yang melebihi batas ditolak sebelum masuk WAL | Arena tanpa heap. Naikkan lewat `CPPFLAGS`, lihat [Kapasitas](#kapasitas) |
| File besar di sync | Satu record dikirim utuh. Bila satu fragmen hilang, seluruh record dikirim ulang | Dengan `SF_WAL_VALUE_MAX` besar di jaringan yang sering drop paket, sync jadi lebih lambat (data tetap benar) |
| Sync N node | Maks. 8 peer langsung dan 32 origin (node penulis) seumur WAL. Record dari origin ke-33 ditolak sebelum masuk WAL (WAL tetap bisa di-replay); origin yang sudah di-retire tetap menempati slot | Batas arena tetap; naikkan `SF_SYNC_PEERS_MAX`/`SF_INDEX_ORIGINS_MAX` lewat `CPPFLAGS` |
| Throughput sync | Record live: sekitar 400 KB/s per link (satu payload 1020 byte per slot 2,5 ms, record kecil dikemas). Backlog lebih dari 1000 record lewat TCP (86 MB/s di localhost); satu stream catch-up ke tiap arah per daemon, peer lain menunggu giliran | `wirebus` diatur untuk latensi. Tanpa `--sync-key`, atau bila port TCP diblokir, catch-up tetap lewat `wirebus`: hasil sama, lebih lambat |
| Echo | Satu link memutar ulang seluruh log pengirim, termasuk record yang ditulis penerima sendiri; record itu dibuang sebagai duplikat saat tiba | Setiap link memutar ulang log secara berurutan (anti-entropy Bayou). Melewatinya butuh frame skip di protokol (belum diimplementasikan). Echo lewat TCP berjalan setelah catch-up, tidak pernah bersamaan |
| Node yang hilang selamanya | Menahan GC tombstone sampai operator menjalankan `semfsd --retire` (lihat [semfsd](#semfsd-filesystem--sync)). Retire hanya aman bila node itu benar-benar mati dan semua tulisannya sudah tersebar (jumlah `writes` di `--members` sama di semua node) | Sama dengan `removenode` Cassandra. Node yang ternyata masih hidup menjadi baca-saja; bergabung lagi dengan WAL baru |
| Konflik | Last-writer-wins per key: tulisan konkuren yang kalah tidak terlihat (tetap ada di WAL sebagai NOOP) | Pilihan sengaja; merge isi file tidak dikenal di level byte |
| Rename konkuren | Rename = tulis nama baru + hapus nama lama. Dua node me-rename file yang sama secara bersamaan bisa menghasilkan dua salinan | Tidak pernah kehilangan data (Kleppmann dkk. 2022 membahas operasi *move* atomik) |
| Rename | 9P: hanya di dalam direktori yang sama (batas protokol 9P2000). FUSE: folder berisi dipindah lewat salin+hapus (`EXDEV`) | Setiap entri adalah record sendiri, jadi memindah satu pohon tidak bisa atomik |
| Metadata | Mode, owner, dan timestamp tidak disimpan | Graph semantik sengaja terpisah dari isi file. Tag dan edge ikut pindah/terhapus bersama path-nya |
| Konkurensi | Satu thread per proses (FUSE dipaksa `-s`) | Sengaja: jalur tulis dibatasi flush ke media (lihat Benchmark), lookup di bawah 1 µs; lock hanya menambah biaya tanpa throughput |
| Upgrade dari WAL v1 | Node yang sinkron dengan versi lama harus sudah saling sinkron sebelum upgrade | Record v1 tidak punya stempel, jadi dianggap satu riwayat bersama |
| chrono | Hanya proses anak sendiri, tanpa syscall tracing/PMU | Lihat [chrono/DESIGN.id.md](chrono/DESIGN.id.md) |
| fmdsp | Belum ada SysEx DX7/FM-1, MIDI/BLE, atau backend audio | Lihat [fmdsp/DESIGN.id.md](fmdsp/DESIGN.id.md) |

### Kapasitas

| Macro | Default | Arti |
|---|---|---|
| `SF_INDEX_MAX_ENTRIES` | 4096 | Jumlah path/tag/edge hidup. Slot yang dihapus dipakai ulang |
| `SF_INDEX_KEY_BYTES` | 256 KiB | Total byte nama path/tag/edge |
| `SF_INDEX_VALUE_BYTES` | 4 MiB | Total isi file hidup (dikompaksi otomatis) |
| `SF_WAL_VALUE_MAX` | 64 KiB | Ukuran maksimum satu file (4 KiB sampai 16 MiB). **Harus sama di semua node yang sinkron**; node dengan batas lebih kecil menolak record lebih besar (*fail-closed*) |

Contoh: file sampai 1 MiB dengan index 64 MiB.

```sh
make -C semfs clean
make -C semfs semfsd CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576 -DSF_INDEX_VALUE_BYTES=67108864"
```

Memori statis proses kira-kira `SF_INDEX_VALUE_BYTES + SF_INDEX_KEY_BYTES + 48 × SF_INDEX_MAX_ENTRIES + 4 × SF_WAL_VALUE_MAX` (slot 40 byte + 2 bucket hash 4 byte per entri; default ≈ 4,7 MB).

## Keamanan

- **Sync:** dengan `--sync-key`, setiap datagram dienkripsi ChaCha20 dan diautentikasi HMAC-SHA256 (tag 16 byte, *encrypt-then-MAC*). Kunci enkripsi dan MAC diturunkan per pasangan (pengirim, penerima) dari kunci bersama dan kedua id sesi, sehingga dua link tidak pernah memakai kunci dan nonce yang sama, dan paket untuk satu peer tidak diterima peer lain. Nonce terdiri dari *epoch* (naik dan di-`fsync` ke `WAL.epoch` setiap start) dan penghitung per paket. Paket dari epoch lama ditolak; di dalam satu epoch, jendela geser 64 paket (RFC 4303 §3.4.3) menolak paket yang diputar ulang.
- **Jangan hapus `WAL.epoch` atau memulihkan salinan lamanya** selama kunci masih dipakai. Kalau file itu hilang, buat kunci baru, karena epoch akan mulai dari 1 lagi dan nonce bisa terulang.
- File kunci harus berupa file biasa dengan mode `0600` (seperti kunci SSH). Kunci yang bisa dibaca user lain ditolak dan daemon tidak start.
- Tanpa `--sync-key`, sync berjalan plaintext tanpa autentikasi (kompatibel dengan versi lama) dan daemon menampilkan peringatan. Gunakan hanya di LAN tepercaya atau di atas tunnel (WireGuard/Tailscale).
- **Catch-up TCP** (hanya dengan `--sync-key`): daemon mendengarkan TCP di nomor port sync. Koneksi wajib mengirim hello terautentikasi dalam 2 detik dan ditutup pada frame pertama yang gagal verifikasi. Kuncinya berasal dari derivasi terpisah (channel `b`), jadi TCP dan UDP tidak pernah berbagi pasangan (kunci, nonce). Hanya satu stream dilayani pada satu waktu dan koneksi tambahan langsung ditutup, jadi banjir koneksi hanya bisa mengembalikan catch-up ke `wirebus`; banjir itu tidak bisa menghentikan sync atau mencapai kode merge.
- Kriptografi diimplementasikan sendiri tanpa dependensi dan diuji terhadap vektor resmi (FIPS 180-4, RFC 4231, RFC 8439), tetapi **belum diaudit pihak ketiga**. Untuk data sensitif, tetap jalankan di atas WireGuard.
- Socket 9P dibuat dengan mode `0600`, hanya user pemilik yang bisa terhubung. Daemon menolak menimpa path socket yang bukan socket.
- Semua input jaringan dan protokol divalidasi panjang dan rentangnya. Message yang tidak dikenal atau rusak ditolak (*fail-closed*). `semfs/test_fuzz` memberi setiap parser tersebut input termutasi dan bermusuhan; jalankan di bawah ASan/UBSan untuk sesi panjang dengan `./test_fuzz 2000000 SEED`.
- Tidak ada perintah di repo ini yang mengubah konfigurasi sistem, firewall, atau memasang paket.

## Struktur repositori

```
etherforge/
├── README.md            dokumen ini (README.id.md: bahasa Indonesia)
├── LICENSE              0BSD
├── CONTRIBUTING.md      cara melaporkan bug dan mengirim patch
├── CHANGELOG.md
├── Makefile             make test / make clean untuk semua modul
├── .github/workflows/   CI: Linux, macOS, FreeBSD
├── docs/WALKTHROUGH.md  tur terpandu kode
├── wirebus/             transport UDP v2 + probe + mesh.sh
├── semfs/               WAL, index, 9P, sync, semfsd, semfs_fuse
│   ├── wal.[ch]         format SFW1, lock, cursor baca, truncate
│   ├── index.[ch]       arena index, compaction, commit/write/truncate/create/remove/rename
│   ├── test_converge.c  uji properti N node terhadap oracle (make stress)
│   ├── test_fuzz.c      fuzzer library standar untuk semua parser jaringan dan 9P
│   ├── bench.c          benchmark index + WAL (make benchmark)
│   ├── auth.[ch]        SHA-256, HMAC, ChaCha20, segel paket sync
│   ├── p9.[ch]          handler 9P2000
│   ├── p9_server.[ch]   socket listen AF_UNIX khusus pemilik
│   ├── sync.[ch]        fragmen, resend, merge record peer
│   ├── fallback.[ch]    API mount (SfMount) untuk FUSE
│   ├── semfsd.c         daemon
│   ├── semfs_fuse.c     adapter FUSE3
│   └── test_*.c, test_fuse_mount.sh, test_9p_mount.sh
├── chrono/              tracer + bridge WAL
└── fmdsp/               synth FM + CLI
```

## Konvensi pengembangan

- **Bahasa:** C11 + POSIX.1-2008, dengan fallback C99 untuk kompiler lama. Tanpa ekstensi kompiler, tanpa dependensi baru.
- **Memori:** tanpa heap di jalur panas. Buffer berukuran tetap, batas eksplisit di header.
- **Error:** *fail-closed*. Fungsi mengembalikan `bool`/enum. Input ditolak sebelum dicatat ke WAL, sehingga WAL tidak pernah berisi record yang ditolak replay.
- **Tes dulu:** setiap perbaikan bug membawa tes regresi. Sebelum selesai, jalankan `make test WERROR=-Werror` dan sanitizer di semua modul. Untuk perubahan portabilitas, ulangi di Linux dan BSD.
- **Komentar:** jelaskan *mengapa*, bukan *apa*. Jalan pintas ditandai `shortcut: <batas>, <kapan diganti>`.

## Dokumen lanjutan

- [docs/WALKTHROUGH.id.md](docs/WALKTHROUGH.id.md): urutan membaca, satu tulisan diikuti dari awal sampai akhir, invarian, lab, tempat membuat perubahan
- [CONTRIBUTING.id.md](CONTRIBUTING.id.md): aturan kode, perintah tes yang dijalankan sebelum patch
- [wirebus/DESIGN.id.md](wirebus/DESIGN.id.md): format datagram, transport v2, profil, hasil pengukuran
- [semfs/DESIGN.id.md](semfs/DESIGN.id.md): format WAL, index, 9P, sync, resolusi konflik, daemon, FUSE
- [chrono/DESIGN.id.md](chrono/DESIGN.id.md): struktur event, format output, integrasi WAL
- [fmdsp/DESIGN.id.md](fmdsp/DESIGN.id.md): model FM fixed-point, envelope, API

## Lisensi

[0BSD](LICENSE): bebas dipakai, diubah, dan disebarkan untuk tujuan apa pun, tanpa syarat atribusi.
