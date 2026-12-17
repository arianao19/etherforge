# Walkthrough

[English](WALKTHROUGH.md) | Bahasa Indonesia

Tur terpandu untuk engineer yang ingin membaca, mengubah, atau me-review etherforge. README menjelaskan apa yang dilakukan proyek ini dan dokumen modul menspesifikasikan format serta protokol. Dokumen ini memberi urutan membaca kode, mengikuti satu tulisan melewati seluruh sistem, dan mendaftar aturan yang harus dijaga oleh setiap perubahan.

Siapkan waktu untuk membaca sekitar 6.000 baris C. Setiap fungsi yang disebut di sini memang ada; `grep -n 'name(' */*.c` menemukannya.

## Daftar isi

- [1. Peta](#1-peta)
- [2. Build, tes, dan lab pertama](#2-build-tes-dan-lab-pertama)
- [3. Urutan membaca](#3-urutan-membaca)
- [4. Satu tulisan, dari awal sampai akhir](#4-satu-tulisan-dari-awal-sampai-akhir)
- [5. Replikasi, langkah demi langkah](#5-replikasi-langkah-demi-langkah)
- [6. Bagian dalam wirebus](#6-bagian-dalam-wirebus)
- [7. chrono dan fmdsp](#7-chrono-dan-fmdsp)
- [8. Invarian dan tes yang menjaganya](#8-invarian-dan-tes-yang-menjaganya)
- [9. Lab lainnya](#9-lab-lainnya)
- [10. Tempat membuat perubahan](#10-tempat-membuat-perubahan)

## 1. Peta

```
fmdsp    standalone: fixed-point FM synth, no dependency
wirebus  UDP transport: framing, jitter buffer, SACK, deadline retry, XOR FEC
semfs    WAL + index + 9P + N-node sync (uses wirebus)
chrono   process tracer that can log a run into a semfs WAL (uses semfs)
```

Gaya kode di semua tempat: C11 dengan fallback C99, hanya POSIX, tanpa heap di jalur panas (semua state ada di array tetap yang ukurannya diatur macro di header), single-thread, setiap fungsi mengembalikan `bool` atau enum, dan input buruk ditolak sebelum ada yang diubah.

## 2. Build, tes, dan lab pertama

```sh
make test                      # every module, stops at the first failure
make test WERROR=-Werror       # what the verification runs use
make -C semfs stress           # 2000 random N-node merge runs (~2 min)
```

Lab pertama: tiga node sync di satu mesin, tanpa perlu FUSE atau klien 9P. Node C hanya mengenal B, tetapi tetap menerima apa yang ditulis A.

```sh
make -C semfs semfsd && make -C chrono chrono
mkdir -p /tmp/ef-lab && cp semfs/semfsd chrono/chrono /tmp/ef-lab && cd /tmp/ef-lab
(umask 077 && head -c 32 /dev/urandom > sync.key)
./chrono run --wal a.wal -- uname -a          # one record in A's WAL
./semfsd --wal a.wal --socket a.sock --sync-port 31001 --sync-session 101 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & A=$!
./semfsd --wal b.wal --socket b.sock --sync-port 31002 --sync-session 102 \
  --sync-key sync.key --sync-peer 127.0.0.1:31001 --sync-peer-session 101 \
  --sync-peer 127.0.0.1:31003 --sync-peer-session 103 & B=$!
./semfsd --wal c.wal --socket c.sock --sync-port 31003 --sync-session 103 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & C=$!
sleep 2; kill $A $B $C; wait
for n in a b c; do ./semfsd --wal $n.wal --members; done   # same origin, writes 1, on all three
cd / && rm -rf /tmp/ef-lab
```

## 3. Urutan membaca

Baca dari bawah ke atas. Setiap langkah hanya bergantung pada langkah sebelumnya.

| Langkah | File | Mulai dari | Yang perlu dipahami |
|---|---|---|---|
| 1 | `semfs/wal.h` | komentar header dan `enum` | Tata letak record: header v1 28 byte, v2 48 byte (origin, oseq, lamport), big-endian, CRC-32 (polinomial IEEE, slicing-by-8) atas semuanya kecuali field CRC |
| 2 | `semfs/wal.c` | `head_parse`, `scan_fd`, `sf_wal_open`, `sf_wal_append_stamped` | Satu parser untuk append, scan, dan read. Apa yang dihitung sebagai ekor robek (bisa diperbaiki) dan apa yang dihitung sebagai korupsi (menolak dibuka) |
| 3 | `semfs/index.h` | `SfIndex` | Setiap arena dan batasnya. Version vector (`origins`, `vv`, `retired`) ada di sini |
| 4 | `semfs/index.c` | `sf_index_apply`, `sf_index_can_apply`, `append_apply`, `sf_index_commit` | Replay dan tulisan live menjalankan `sf_index_apply` yang sama. Preflight, lalu append, lalu apply |
| 5 | `semfs/index.c` | `sf_index_commit_remote`, `stamp_newer`, `droppable`, `log_horizon` | Merge record dari peer: dot, last-writer-wins, GC tombstone |
| 6 | `semfs/p9.c` | `sf_p9_handle`, lalu `handle_walk`, `handle_write` | Pesan 9P diubah menjadi pemanggilan index |
| 7 | `semfs/sync.c` | `sf_sync_pack_fragment`, `sf_sync_rx_apply` | Record WAL dipotong menjadi fragmen ber-header 20 byte lalu disusun kembali |
| 8 | `semfs/auth.c` | `sf_auth_init`, `sf_auth_seal`, `sf_auth_open` | Kunci per link, encrypt-then-MAC, jendela replay |
| 9 | `wirebus/transport.h`, `transport.c` | `wb_send`, `wb_receive`, `wb_play` | Pengiriman real-time dengan deadline |
| 10 | `semfs/semfsd.c` | `main`, `run_daemon`, `sync_service`, `tx_step`, `sync_rx_play` | Bagaimana semuanya dirangkai dalam satu loop `poll` |

Tes adalah contoh terbaik untuk setiap API: `test_wal.c`, `test_index.c`, `test_sync.c` (`make_node`, `offer`), `test_converge.c` (run acak terhadap oracle).

## 4. Satu tulisan, dari awal sampai akhir

Sebuah klien 9P menulis `hello` ke `/notes/a`.

1. `run_daemon` mem-poll socket listen, socket UDP, dan sampai `SF_DAEMON_CLIENTS` socket klien. `accept_clients` memberi koneksi itu slot tetap dengan buffer dan `SfP9Session` sendiri.
2. `client_read` mengumpulkan byte sampai satu frame utuh masuk (ukuran 4 byte datang lebih dulu). `client_process_frame` meneruskannya ke `sf_p9_handle`, yang mengarahkannya ke `handle_write`.
3. `handle_write` memanggil `sf_index_write` dengan semantik `pwrite` (menimpa di offset, lubang diisi nol). Fungsi itu menyusun value baru dan memanggil `sf_index_commit` dengan key `p/notes/a`.
4. `sf_index_commit`:
   - menolak bila node ini frozen (node baru yang belum menyusul), sudah di-retire, atau record tidak muat (`sf_index_can_apply`, ditambah slot origin yang masih kosong);
   - memberi record stempel origin node ini, oseq berikutnya, dan `lamport + 1`;
   - `append_apply`: `sf_wal_append_stamped` menulis record dengan satu `writev`, lalu `sf_index_apply` menerapkannya. Bila apply gagal setelah append, record dipotong lagi, jadi WAL tidak pernah berisi sesuatu yang akan ditolak replay;
   - `sf_wal_sync`: `fsync`, atau `F_FULLFSYNC` di macOS (`sf_wal_durable`).
5. Balasan dikirim kembali lewat `client_write`. Baru pada titik ini klien melihat sukses, dan data sudah ada di disk.

Index setelah langkah 4: satu slot di `slots[]`, byte key di `keys[]`, byte value di `values[]`, ditemukan lagi lewat hash open-addressing FNV-1a yang memakai paling banyak separuh bucket.

## 5. Replikasi, langkah demi langkah

Setiap node menjalankan loop yang sama untuk setiap peer (sebuah *link*).

**Mengirim** (`tx_step`, setiap 2,5 ms):

1. `make_durable`, bila record berikutnya belum tersimpan di disk: tidak ada yang keluar dari node sebelum tersimpan, jadi crash tidak bisa menarik kembali stempel yang sudah dilihat peer.
2. `sf_wal_read` mengambil record berikutnya untuk link ini (`link->next_seq`), dan `sf_sync_pack_fragment` memotongnya menjadi fragmen berisi paling banyak 1000 byte record ditambah header 20 byte, satu fragmen per tick. Bila tidak ada yang dikirim, payload-nya heartbeat (`encode_heartbeat`: ujung WAL ditambah satu snapshot `(origin, n, lamport)` per origin yang dikenal, dipakai untuk GC).
3. `link_send` → `wb_send` menambah header `wirebus` dan, setiap K paket, satu paket paritas XOR. Bila sequence 32-bit habis, stream baru dimulai.
4. `send_udp` → `sf_auth_seal`: ChaCha20 dengan nonce `epoch || counter`, lalu HMAC-SHA256, kunci diturunkan per (pengirim, penerima).

**Menerima** (`handle_udp`, lalu `sync_service` → `sync_rx_play`):

1. `sf_auth_open` memeriksa tag dalam waktu konstan, menolak epoch lama dan counter yang diputar ulang, lalu mendekripsi.
2. `wb_receive` memasukkan paket ke jitter buffer (atau membangun ulang paket yang hilang dari paritas); `wb_sack` menjawab dengan selective ACK; `wb_retry` di sisi pengirim mengirim ulang yang hilang bila masih bisa tiba sebelum deadline playout-nya.
3. `wb_play` melepas paket berurutan pada waktu yang dijadwalkan, atau melaporkan gap.
4. `sf_sync_rx_apply` menyusun kembali fragmen; `apply_record` mem-parse record dan memanggil `sf_index_commit_remote`, yang:
   - melewati dot yang sudah dimiliki (`vv[origin] >= oseq`), menolak gap, menolak origin sendiri yang kembali;
   - menerapkan record bila `(lamport, origin)` lebih baru dari stempel key saat ini, selain itu mencatatnya sebagai NOOP agar version vector tetap tanpa gap;
   - menambahkannya ke WAL lokal dengan stempel asli, sehingga record itu diteruskan ke link lain (dengan cara inilah C mendapat tulisan A lewat B).
5. Saat ada gap, lubang playout, atau heartbeat yang menunjukkan record yang belum di-merge, `request_resend` meminta peer memulai ulang link itu di `agreed + 1`.

**Catch-up** (`bulk_connect`, `bulk_send`, `bulk_receive`). Bila satu link tertinggal lebih dari 1000 record dan kedua node berbagi kunci, pengirim membuka koneksi TCP ke nomor port yang sama. Penerima menjawab hello dengan `agreed + 1`, pengirim men-stream payload tersegel mulai dari sana, dan setiap payload melewati `merge_payload` yang sama dengan payload `wirebus`. Saat stream selesai atau gagal, `bulk_close` memanggil `request_resend` dan `wirebus` mengambil alih. Latihan yang bagus: jalankan `test_catch_up` di `test_daemon.c` dan baca dua angka waktu yang dicetaknya.

**Garbage collection.** Key yang dihapus meninggalkan tombstone. `update_horizon` menghitung H, nilai Lamport tertua yang diketahui sudah dilewati semua node, dari snapshot yang disebar lewat gossip. Tombstone yang lebih tua dari H boleh dibuang. H yang dipakai dicatat lebih dulu sebagai record `HORIZON`, jadi replay membuang tombstone yang persis sama. Node yang mati menahan H sampai operator menjalankan `semfsd --retire` (bagian "Retire" di [semfs/DESIGN.id.md](../semfs/DESIGN.id.md)).

## 6. Bagian dalam wirebus

`wirebus` memindahkan aliran paket berinterval tetap (di sini satu setiap T = 2,5 ms) dan memutarnya setelah jeda kecil yang adaptif. `wirebus` tidak menjamin pengiriman: paket yang tidak bisa tiba sebelum deadline-nya dilaporkan sebagai gap. semfs menambahkan resend sendiri di atasnya.

- `wb_send`: header (version, type, session, seq), paritas XOR opsional atas satu grup K paket, entri di pending ring untuk retry.
- `wb_receive` → `data_in` / `parity_in`: pemeriksaan jendela, deteksi duplikat, pemulihan XOR dengan rollback bila hasilnya tidak valid.
- `adapt`, `adjust_target`: kedalaman jitter buffer dari jitter kedatangan yang diukur, di antara batas per profil.
- `wb_sack` / `wb_ack`: mask selective ACK 64-bit, sampel RTT, p95.
- `wb_retry` dengan `playout_limit` dan `eligible`: kirim ulang hanya bila `age + RTT95 + 1 ms` masih muat sebelum penerima memutar slot itu.
- `expired`: satu detik tanpa paket valid menutup stream penerima; pemiliknya (semfsd) membuka yang baru.

`probe.c` adalah alat ukur di atas API yang sama; `mesh.sh` menjalankannya di tiga mesin.

## 7. chrono dan fmdsp

**chrono** (`chrono_main.c`): `fork` + `execvp`, abaikan `SIGINT`/`SIGQUIT` selama menunggu (seperti `time(1)`), catat event START, EXIT, dan RESOURCE (`getrusage`) di ring tetap (`chrono.c`). Dengan `--wal`, `chrono_wal_write` menyimpan seluruh run sebagai satu record `p/chrono/<start_seconds>-<pid>` lewat `sf_index_commit`, jadi satu run tidak pernah tersimpan setengah.

**fmdsp** (`fmdsp.c`): enam operator dalam tiga pasangan modulator ke carrier, akumulator fase dalam integer 32-bit, tabel sinus seperempat gelombang 65 entri dengan interpolasi integer, envelope attack/release linear. Tanpa floating point, jadi output identik bit demi bit di mana pun (`test_fmdsp.c` memeriksa checksum golden). `FmdspLive` menyerahkan parameter ke thread audio lewat load dan store atomik relaxed.

## 8. Invarian dan tes yang menjaganya

| Invarian | Alasan | Tes |
|---|---|---|
| WAL tidak pernah berisi record yang ditolak replay | Kalau tidak, node tidak bisa start ulang | `test_gc.c` (tabel origin penuh), `test_index.c` (preflight kapasitas) |
| Hanya ekor robek yang pernah dipotong; kerusakan yang diikuti data membuat open gagal | Jangan pernah membuang diam-diam tulisan yang sudah dikonfirmasi | `test_wal.c` |
| Tidak ada yang dikirim sebelum di-fsync | Peer tidak boleh melihat stempel yang bisa hilang di pengirim | `make_durable` di `semfsd.c`, restart di `test_daemon.c` |
| Record setiap origin tiba tanpa gap dan diterapkan sekali | Version vector tetap bermakna | `test_sync.c`, `test_converge.c` |
| Semua node berakhir dengan isi yang sama | Last-writer-wins atas `(lamport, origin)` adalah urutan total | `test_converge.c` (oracle), `make stress` |
| Tombstone hanya dibuang di bawah horizon yang sudah dilewati semua node | Tulisan lama yang terlambat tidak boleh menghidupkan kembali key | `test_gc.c`, `test_converge.c` |
| Tidak ada dua link yang berbagi kunci/nonce; replay ditolak | Pemakaian ulang keystream ChaCha20 membocorkan plaintext | `test_auth.c` |
| Byte dari peer atau klien 9P tidak pernah menyebabkan akses di luar batas atau undefined behaviour | Semua input jaringan tidak dipercaya, termasuk dari peer yang memegang kunci | `test_fuzz.c` di bawah ASan/UBSan |
| Replay WAL yang sama menghasilkan index yang sama | Index hanyalah cache dari WAL | setiap tes yang membuka ulang WAL |

## 9. Lab lainnya

- **Sanitizer:** `make clean && make test CC="cc -fsanitize=address,undefined -fno-sanitize-recover=all -g"`.
- **Kompiler lama:** `make test STD=-std=c99`; di glibc yang lebih tua dari 2.17 tambahkan `LDLIBS=-lrt`.
- **Partisi lalu pulih:** di lab di atas, jalankan A dan C saja (masing-masing dengan record sendiri dari `chrono run`), hentikan, lalu jalankan ketiganya. `--members` di setiap node mendaftar kedua origin.
- **Jeda satu node:** `kill -STOP` satu daemon selama dua detik, lalu `kill -CONT`. Stream penerima tertutup, dibuka lagi, dan resend menyusul (`test_daemon.c` melakukan ini).
- **Melihat isi WAL:** record berupa byte biasa. `xxd a.wal | head` menampilkan magic `SFW1` dan field header yang dijelaskan di [semfs/DESIGN.id.md](../semfs/DESIGN.id.md).
- **Index lebih besar:** `make -C semfs bench CPPFLAGS="-DSF_INDEX_MAX_ENTRIES=65536 -DSF_INDEX_VALUE_BYTES=67108864"`, lalu `./bench 60000 256`.

## 10. Tempat membuat perubahan

| Yang diubah | File yang disentuh | Perbarui juga |
|---|---|---|
| Format record WAL atau op baru | `wal.h`, `wal.c` (`head_parse`), `index.c` (`sf_index_apply`) | `test_wal.c`, tabel format di `semfs/DESIGN.md`. WAL lama harus tetap bisa dibuka |
| Aturan merge atau konflik | `index.c` (`sf_index_commit_remote`, `stamp_newer`) | `test_sync.c`, `test_converge.c`, jalankan `make stress` |
| GC | `index.c` (`droppable`, `log_horizon`), `semfsd.c` (`update_horizon`) | `test_gc.c` |
| Pesan 9P | `p9.c` | `test_p9.c` |
| Format wire sync (fragmen, resend, heartbeat) | `sync.c`, `semfsd.c` | `test_sync.c`, `test_daemon.c` |
| Kripto | `auth.c` | vektor `test_auth.c`. Minta review kedua |
| Opsi daemon | `semfsd.c` (`parse_options`) | tabel opsi di README |
| Perilaku transport | `wirebus/transport.c` | `test_transport.c`, jalankan ulang `probe` di jaringan nyata |
| Batas kapasitas | macro di bagian atas `index.h`, `wal.h`, `semfsd.c` | bagian "Capacity" di README (dan "Kapasitas" di README.id.md) |

Sebelum mengirim patch, ikuti [CONTRIBUTING.id.md](../CONTRIBUTING.id.md).
