# semfs — Offline-First Cross-OS Semantic & Graph Filesystem

[English](DESIGN.md) | Bahasa Indonesia

## Tujuan

`semfs` menyediakan satu ruang kerja virtual lintas OS (`~/brain`) untuk file, metadata, dan relasi graph. Data tetap dapat dibaca dan ditulis saat node remote atau jaringan Wi-Fi sedang putus. Sinkronisasi antar-node memakai `wirebus` v2 sebagai pipa transport, bukan sebagai penyimpanan kebenaran.

## Batas dan guardrail

- Inti penyimpanan dan index ditulis dalam C11 tanpa dependensi eksternal dan tanpa alokasi heap pada jalur paket/replay.
- Lapisan mount dipisahkan dari inti penyimpanan.
- Tidak ada bagian di sini yang memasang paket atau mengubah konfigurasi sistem atau firewall.
- `wirebus` v2 (P1/P2) dibekukan; P3 FEC interleaving tetap backlog opsional.
- `wirebus` sendiri tidak menyediakan autentikasi atau enkripsi. `semfsd --sync-key` menyegel setiap datagram di atasnya (lihat [Keamanan sync](#keamanan-sync)); tanpa kunci, hanya untuk LAN atau overlay tepercaya.
- Representasi wire memakai lebar eksplisit dan big-endian; tidak ada pointer atau padding ABI.

## Arsitektur lapisan

| Lapisan | Tanggung jawab | Status |
|---|---|---|
| WAL lokal | Catatan operasi append-only, CRC, urutan monoton, replay dan perbaikan tail | Selesai: `wal.c` |
| Graph/index | Pemetaan node, path virtual, edge, dan versi hasil replay WAL | Selesai: `index.c` |
| Sync engine | Record WAL ke N peer lewat `wirebus`, version vector, resume offline | Selesai: `sync.c`, `semfsd.c` |
| Mount/API lokal | 9P, FUSE, NFS loopback | 9P lewat `AF_UNIX` (`semfsd`) dan FUSE3 (`semfs_fuse`) selesai; NFS belum diimplementasikan |
| Blob store | Isi file besar di luar WAL, dirujuk oleh node | Belum diimplementasikan: value disimpan di WAL, sampai `SF_WAL_VALUE_MAX` |

## Format WAL prototipe

Satu record WAL adalah header big-endian (28 byte untuk v1, 48 byte untuk v2) diikuti key dan value:

| Offset | Ukuran | Field | Aturan |
|---:|---:|---|---|
| 0 | 4 | magic | ASCII `SFW1` |
| 4 | 1 | version | `1` (lama) atau `2` |
| 5 | 1 | op | `1` PUT, `2` DELETE; v2 juga `3` NOOP, `4` IDENT, `5` HORIZON, `6` RETIRE |
| 6 | 2 | flags | harus `0` |
| 8 | 8 | seq | mulai 1, selalu naik ketat |
| 16 | 4 | key_len | PUT/DELETE 1..1024; NOOP/IDENT/HORIZON/RETIRE 0 |
| 20 | 4 | value_len | PUT 0..`SF_WAL_VALUE_MAX` (default 65536); RETIRE tepat 12 (`origin` u32 + `oseq` u64); lainnya 0 |
| 24 | 4 | crc32 | CRC-32 IEEE atas seluruh header kecuali field ini, key, dan value |
| 28 | 4 | origin | v2: id node penulis (dot bagian 1) |
| 32 | 8 | oseq | v2: nomor tulis per origin, kontinu dari 1 (dot bagian 2) |
| 40 | 8 | lamport | v2: stempel Lamport |
| 28/48 | key_len | key | byte key |
| … | value_len | value | byte value |

Record v1 dibaca sebagai origin `0`, `oseq = lamport = seq`, jadi WAL lama tetap terbuka tanpa migrasi. CRC memakai slicing-by-8 (Kounavis & Berry 2005) yang merangkai byte secara eksplisit, sehingga hasilnya sama di semua endianness tanpa load tak-selaras.

Semantik:

- Writer hanya menambah record di akhir file; `next_seq = last_seq + 1`.
- `seq` adalah nomor log lokal, bukan nomor paket `wirebus`.
- `sf_wal_open` memegang lock tulis POSIX (`fcntl F_SETLK`) atas seluruh file sehingga proses kedua (mis. `chrono --wal` saat `semfsd` jalan) gagal fail-closed. Di dalam satu proses, registri dev/inode menolak `SfWal` kedua sebelum `open()`, karena lock POSIX lepas ketika fd *mana pun* ke file itu ditutup.
- `sf_wal_read` menyimpan sampai `SF_WAL_CURSORS` (16) cursor (seq, offset) dan melanjutkan dari cursor terdekat di atau sebelum seq yang diminta, jadi tiap link sync dan resend membaca berurutan dengan O(1) amortized walaupun posisi link berbeda-beda. Append menulis header+key+value dengan satu `writev` di offset file, yang oleh open, truncate, dan append yang gagal selalu ditaruh di `valid_end` (tanpa `lseek` per record); replay membaca log lewat window 320 KiB, dan `sf_wal_read` lewat window sendiri 128 KiB, satu `pread` per window. Byte di bawah `valid_end` tidak pernah berubah, dan open, truncate, serta close membuang window itu.
- `fsync`: tulisan pengguna (`sf_index_write`, dipakai 9P/FUSE) di-flush sebelum sukses dibalas lewat `sf_wal_durable`: `F_FULLFSYNC` di Darwin (`fsync` di sana tidak mengosongkan cache disk; man fsync(2) Apple), `fsync` di sistem lain. Record dari peer tidak di-fsync per record, tetapi `semfsd` mem-`fsync` WAL sebelum paket apa pun (record atau heartbeat) dikirim, sehingga crash tidak pernah menarik kembali dot atau nilai Lamport yang sudah dilihat peer.
- `DELETE` ditulis sebagai tombstone dengan value kosong.
- Replay memvalidasi magic, versi, panjang, urutan seq, dan CRC sebelum memanggil callback.
- Hanya ekor robek yang dipotong, dan hanya saat pembukaan dengan `repair_tail=true`: header tidak lengkap, record yang melewati EOF, record dengan CRC salah yang hanya diikuti nol sampai EOF (record terakhir, atau extent yang belum ter-flush saat listrik padam di antara append tanpa `fsync`), atau sisa file berisi nol. Record rusak yang masih diikuti data bukan-nol, dan record dengan CRC benar tetapi `seq` mundur, dianggap korupsi: pembukaan gagal dan tidak ada yang dipotong. Tanpa `repair_tail`, ekor robek juga membuat pembukaan gagal.
- Prototipe ini belum melakukan snapshot atau kompaksi file WAL (tombstone di *index* di-GC, lihat di bawah).

## Virtual directory dan graph index

Index (`SfIndex`) dibangun dari replay WAL oleh `sf_index_load`. Semua memori index berada di arena tetap dalam `SfIndex` (tanpa heap); pointer hasil lookup/listing/tag/edge dipinjam dari arena sampai mutasi berikutnya.

Namespace key WAL:

| Key | Arti | Value |
|---|---|---|
| `p` + `/path` | Node/path virtual | byte isi/metadata |
| `t` + `/path` + NUL + `tag` | Tag node | opsional, prototipe kosong |
| `e` + `/from` + NUL + `/to` | Edge graph berarah | opsional, prototipe kosong |
| `d` + `/path` | Direktori eksplisit (`mkdir`), agar direktori kosong tetap ada | kosong |

Aturan:

- Path wajib absolut, tanpa NUL, tanpa `//`, tanpa segmen `.`/`..`, dan tanpa slash penutup kecuali `/`.
- `PUT` membuat atau memperbarui entri; `DELETE` mematikan slot. Slot mati (dan byte key-nya) dipadatkan saat tabel slot atau arena key penuh, jadi churn create/remove tidak menghabiskan kapasitas.
- `seq` wajib lebih besar dari `index.last_seq`; duplikat/out-of-order ditolak tanpa mengubah state.
- Key dengan namespace/format tidak valid ditolak.
- Direktori virtual diturunkan dari prefix path node hidup dan dari key `d`; listing mengembalikan anak langsung, menggabungkan duplikat nama menjadi direktori bila perlu, dan diurutkan leksikografis.
- API query: `sf_index_lookup`, `sf_index_list`, `sf_index_tags`, `sf_index_edges`, `sf_index_backlinks`.
- Bila WAL dibuka dengan `repair_tail=true`, ekor rusak dipotong sebelum replay; index harus dibangun ulang dari WAL yang sudah direpair.
- Arena value dipadatkan (compaction in-place) saat penuh, jadi update berulang memakai ulang ruang. `sf_index_commit` memeriksa kapasitas/validitas (`sf_index_can_apply`) sebelum append WAL, sehingga record yang tercatat selalu bisa di-replay. Belum ada snapshot atau penghapusan subtree rekursif. Kapasitas ditetapkan saat compile (`SF_INDEX_MAX_ENTRIES` default 4096, `SF_INDEX_KEY_BYTES` 256 KiB, `SF_INDEX_VALUE_BYTES` 4 MiB), bisa di-override lewat `CPPFLAGS`.
- Operasi namespace: `sf_index_create` (file atau direktori; gagal bila path sudah ada), `sf_index_remove` (direktori harus kosong; menghapus key `p` dan/atau `d`), `sf_index_rename` (file atau direktori kosong; target boleh diganti bila jenisnya sama dan direktori target kosong). Rename menulis PUT nama baru lalu DELETE nama lama: crash di antaranya menyisakan dua nama, tidak pernah nol. Direktori berisi tidak di-rename (`busy_dir`); adapter FUSE menjawab `EXDEV` sehingga `mv` menyalin lalu menghapus.

## Pemetaan ke `wirebus` v2

- Satu stream `wirebus` per peer dan arah, diidentifikasi oleh session id node pengirim.
- Record WAL adalah unit replikasi. Setiap link memutar ulang WAL pengirim secara berurutan; penerima me-merge per dot `(origin, oseq)`, jadi duplikat tidak berbahaya, dan meminta resend dari `agreed + 1` saat melihat gap (lihat Replikasi N node).
- Payload `wirebus` 1184 byte (1182 dengan XOR); record dipecah menjadi fragmen dengan header 20 byte (lihat Sinkronisasi WAL).
- `wirebus` menangani jitter buffer, SACK, retry deadline, dan XOR FEC. `semfs` menangani urutan, dedup, dan resend.
- WAL tidak pernah dikompaksi: record tetap tersimpan selamanya, dan karena itu node yang sempat offline bisa menyusul dari titik mana pun.
- Setiap node menyimpan seluruh WAL dan index hasil replay; operasi baca tetap lokal saat peer tidak terjangkau.
- Konflik: last-writer-wins per key berdasarkan `(lamport, origin)`.

## Protokol 9P core

`p9.h`/`p9.c` menyediakan handler pesan 9P2000 deterministik di atas `SfWal` + `SfIndex`; socket di sekelilingnya milik `semfsd`. Semua pesan memakai little-endian sesuai 9P, buffer keluaran milik pemanggil, dan tabel fid tetap (`SF_P9_MAX_FIDS`).

Pesan yang didukung: `Tversion`/`Rversion` (`9P2000`), `Tattach`/`Rattach` (root `/`, tanpa auth), `Twalk`/`Rwalk`, `Topen`/`Ropen`, `Tread`/`Rread`, `Twrite`/`Rwrite`, `Tstat`/`Rstat`, `Tclunk`/`Rclunk`, `Tflush`/`Rflush`, `Tcreate`/`Rcreate` (file, atau direktori bila `perm` memuat `DMDIR`; fid menjadi file baru yang terbuka), `Tremove`/`Rremove` (fid selalu di-clunk, direktori harus kosong), `Twstat`/`Rwstat` (rename di direktori yang sama lewat field `name`, ubah ukuran lewat `length`; mode/waktu/uid diterima tanpa disimpan, mengubah bit `DMDIR` ditolak). `Tauth` dan tipe lain dikembalikan sebagai `Rerror`; tidak ada fallback diam-diam.

Pemetaan ke index:

- Fid menyimpan path absolut dan mode buka; walk menyusun path komponen dan memverifikasi keberadaan node/direktori virtual lewat `sf_index_exists`. Mengikuti walk(5): maksimal 16 nama, `newfid == fid` memindahkan fid itu sendiri, nama pertama yang gagal menghasilkan `Rerror`, nama berikutnya yang gagal menghasilkan `Rwalk` pendek.
- `Tversion` memulai sesi baru: semua fid ditutup dan msize dinegosiasikan ulang. `Twstat` all-or-nothing: rename diperiksa dulu sebelum truncate.
- Node `p` dipetakan ke file dengan isi value; direktori virtual dari prefix path dilisting lewat `sf_index_list` dan diurutkan leksikografis.
- `Tread` file membaca slice value pada offset; `Tread` direktori mengembalikan rangkaian stat entry 9P.
- `Twrite` mengikuti semantik `pwrite`: menimpa di offset, memperpanjang melewati akhir, mengisi lubang dengan nol; ukuran akhir maks `SF_WAL_VALUE_MAX` (default 64 KiB). `Topen` dengan `OTRUNC` mengosongkan file lewat `sf_index_truncate`. Semua lewat `sf_index_commit` (preflight → WAL → index) lalu `fsync`.
- Balasan dibatasi `msize` hasil negosiasi. `Tread` direktori hanya mengembalikan stat entry utuh; offset harus di batas entry.
- `Tstat` mengisi qid, mode (`DMDIR|0755` atau `0644`), panjang file, nama basename, dan uid/gid `semfs`. Qid path adalah hash FNV-1a 64-bit dari path.
- Tag `t` dan edge `e` belum diproyeksikan sebagai file virtual di 9P; akses graph tetap lewat API index. Proyeksi read-only (misalnya direktori `.graph/`) ditunda.

Batasan prototipe: satu sesi per `SfP9Session`, xattr/lock/symlink belum ada.

### Listener socket lokal

`p9_server.h`/`p9_server.c` menyediakan `sf_p9_listen`: socket listen `AF_UNIX`/`SOCK_STREAM` yang hanya bisa diakses pemilik (`0600`) sejak saat pertama (dibuat di bawah `umask 077`, tanpa jeda sebelum `chmod`). Socket lama di path itu diganti; file lain dibiarkan dan pemanggilan gagal. `semfsd` menangani framing: buffer tetap `SF_P9_MAX_MSG` per slot klien, partial read dan write nonblocking, `EINTR`, frame `< 7` byte atau lebih besar dari `SF_P9_MAX_MSG`/`msize` menutup koneksi, dan EOF di batas frame menutupnya dengan bersih. Setiap koneksi mendapat sesi 9P baru; klien yang gagal tidak pernah menghentikan klien lain.

## Fallback NFS / FUSE

`fallback.h`/`fallback.c` adalah adapter netral berisi `SfMount` dengan operasi `lookup`, `info`, `read`, `list`, dan `write` ke `SfIndex`/`SfWal`. Adapter NFS/FUSE memanggil antarmuka ini, bukan menulis langsung ke format WAL. `test_mount.c` menguji info/read/list/write dan persistensi WAL setelah reopen dan tidak memerlukan header FUSE, jadi berjalan di semua platform.

`semfs_fuse.c` adalah adapter FUSE3 high-level nyata untuk direktori virtual `semfs`:

- `getattr`, `readdir`, `open`, `read`, `write`, `truncate`, `utimens` (no-op) memakai `SfMount`; `readdir` mengirim seluruh listing dengan offset 0. Loop FUSE dipaksa single-thread (`-s`) karena WAL/index tidak thread-safe.
- `write` mengikuti semantik `pwrite` yang sama; `truncate` memakai `sf_index_truncate` (prefix/zero-fill). `create`, `mkdir`, `unlink`, `rmdir`, `rename` (flag `RENAME_NOREPLACE`/`RENAME_EXCL` didukung, flag lain `EINVAL`) memakai operasi namespace index; `chmod`/`chown`/`utimens` diterima tanpa disimpan agar `cp -p` dan salin-fallback `mv` berhasil. `xattr` dan symlink belum ada dan fail-closed lewat error bawaan FUSE.
- Mode file/direktori: file `0644`, direktori `0755`; uid/gid proses pemanggil; tanpa heap di callback hot path.
- Build: `make semfs_fuse` memakai `pkg-config fuse3` (macOS: macFUSE; FreeBSD: `pkg install fusefs-libs3`; Debian/Ubuntu: `apt install libfuse3-dev`). Tanpa itu target mencetak pesan skip; `make test` tidak memerlukannya.
- Pemakaian: `./semfs_fuse --wal PATH MOUNTPOINT [opsi FUSE]`. `sh test_fuse_mount.sh` adalah uji mount kernel manual (tidak di `make test`): baca, `>`, `>>`, truncate; lulus di macOS (macFUSE), FreeBSD 15.1 (fusefs) dan Linux (fuse3, Raspberry Pi OS). Di Linux, libfuse3 meneruskan `O_TRUNC` ke `open` alih-alih mengirim truncate terpisah, jadi `semfs_fuse` memotong file di sana.

- **9P:** `semfsd` melayani `sf_p9_handle` di socket `AF_UNIX` lokal. v9fs Linux me-mount-nya (`trans=unix`); `sh test_9p_mount.sh` adalah uji mount manualnya dan lulus di Raspberry Pi OS (kernel 6.12). `9p` dari plan9port seharusnya bisa, tetapi belum diuji. Klien kernel yang membutuhkan TCP (misalnya `mount_9p` macOS) tidak didukung.
- **FUSE:** `semfs_fuse` di macOS (macFUSE), FreeBSD (`fusefs.ko`), dan Linux (`libfuse3`).
- **NFS:** belum diimplementasikan. Server loopback read-only di atas `SfMount` akan menjadi langkah berikutnya yang wajar untuk klien yang tidak punya 9P maupun FUSE.
- **Windows/seluler:** tidak ada klien native. Di Windows, `semfsd` dan klien 9P userspace bisa berjalan di WSL2 atau Cygwin; perangkat mobile tidak didukung.

## Sinkronisasi WAL via `wirebus`

`sync.h`/`sync.c` mengirim record WAL mentah (`SFW1`, termasuk key/value/CRC) sebagai fragmen di atas payload DATA `wirebus` v2.

Header fragmen 20 byte big-endian:

| Offset | Ukuran | Field | Aturan |
|---:|---:|---|---|
| 0 | 2 | magic | ASCII `SS` |
| 2 | 1 | version | `1` |
| 3 | 1 | flags | harus `0` |
| 4 | 8 | wal_seq | seq record di WAL lokal pengirim |
| 12 | 4 | total_len | panjang record WAL penuh (28..`SF_WAL_RECORD_MAX`) |
| 16 | 2 | frag_index | 0..frag_count-1 |
| 18 | 2 | frag_count | jumlah fragmen |
| 20 | <=1000 | chunk | potongan record WAL |

Payload fragmen maksimum 1020 byte, muat di payload `wirebus` (`WB_BODY` 1184, atau 1182 dengan XOR). Satu record besar dipecah berurutan; receiver merakit di buffer tetap `SfSyncRx`, lalu memvalidasi WAL header/CRC/seq.

**Packing.** `semfsd` mengirim satu payload per slot 2,5 ms, jadi satu record per payload membatasi sync di 400 record/detik. Karena itu satu payload berisi satu fragmen dari record yang dipecah, atau beberapa record utuh berurutan, masing-masing sebagai frame satu fragmen (`frag_count` 1, header + `total_len` byte), sampai 1020 byte. Receiver menerapkan frame berurutan dan berhenti di frame pertama yang bukan hasil merge atau duplikat (gap atau frame tidak valid); record sebelumnya tetap ter-merge. Frame dengan `frag_count` > 1 hanya sah jika sendirian. Diukur di localhost dengan record 316 byte: 122 KB/s sebelumnya, 363 KB/s sesudahnya.

**Catch-up lewat TCP.** Slot 2,5 ms menjaga latensi live tetap rendah, tetapi membatasi satu link di sekitar 400 KB/s, sehingga backlog panjang (node baru, node yang kembali setelah seminggu offline) butuh beberapa menit. Pedoman untuk data massal lewat UDP adalah congestion control (RFC 8085 §3.1), dan sistem replikasi memisahkan dua tugas ini: Raft punya AppendEntries dan InstallSnapshot, PostgreSQL men-stream WAL lewat TCP. Jadi dengan `--sync-key`, pengirim yang unggul lebih dari 1000 record (`BULK_MIN`) di suatu link membuka satu koneksi TCP ke alamat sync peer (nomor port sama dengan UDP) dan mengirim backlog lewat sana; congestion control kernel yang mengatur lajunya.

Setiap frame TCP adalah `len[2]` (big-endian) + satu pesan tersegel seperti di UDP (`epoch[4] counter[8] ciphertext tag[16]`). Kuncinya berasal dari derivasi yang sama dengan byte channel `b` sebagai ganti `0` (lihat Keamanan sync), sehingga counter TCP, yang juga mulai dari 0, tidak pernah berbagi pasangan (kunci, nonce) dengan UDP.

1. Pengirim → penerima: hello, plaintext `'S' 'B' 1 seq[8]` dengan seq 0.
2. Penerima → pengirim: hello dengan seq = `agreed + 1` untuk link itu. Stream dimulai tepat di sana: tanpa gap, tanpa kiriman ganda.
3. Pengirim → penerima: payload sampai 16 KiB dengan tata letak seperti di Packing (satu fragmen, atau record satu fragmen yang utuh), hanya record yang sudah durable.
4. Pengirim menutup koneksi setelah seluruh log-nya terkirim. Penerima lalu meminta `agreed + 1` sekali di `wirebus`, dan record live berlanjut di sana.

Selama stream berjalan, penerima mengabaikan payload record dari peer itu di `wirebus` (heartbeat dan gossip tetap diproses), sedangkan pengirim hanya mengirim heartbeat di sana dan mengabaikan permintaan resend. Satu daemon menjalankan satu stream ke tiap arah; pengirim lain ditolak dan mencoba lagi setelah 2 detik. Timeout: 2 detik untuk hello, 5 detik tanpa kemajuan. Kegagalan apa pun (ditolak, timeout, frame yang gagal verifikasi, gap) menutup stream, dan `wirebus` melanjutkan dari `agreed + 1`: TCP mempercepat catch-up tetapi tidak pernah menentukan apa yang di-merge. Node tidak men-stream balik ke peer yang sedang men-stream ke node itu, karena isinya record milik peer itu sendiri; kirimannya menyusul setelahnya. Tiap sisi memproses sekitar 256 KiB per putaran loop, sehingga slot 2,5 ms link lain tetap tepat waktu.

`make_durable` hanya berjalan ketika record yang belum tersimpan di disk akan dikirim. Sebelumnya fungsi ini berjalan setiap slot, sehingga node yang sedang me-merge stream memanggil `F_FULLFSYNC` 400 kali per detik.

Diukur di localhost (macOS arm64): 100.000 record 316 B, 0,363 MB/s dengan `wirebus` saja, 86 MB/s lewat TCP; 30.000 record 2 KB, 99 MB/s; pada rantai A-B-C, C memiliki ke-100.000 record 0,71 detik setelah A mulai. Profil penerima pada laju itu: HMAC-SHA256 dan satu `writev` per record yang di-merge. `test_daemon.c` menjalankan 3000 record lewat TCP dan sekali lagi dengan listener yang tidak pernah menjawab (hanya wirebus), lalu memeriksa bahwa keadaan akhirnya sama.

### Replikasi N node (version vector + LWW)

Topologi bebas: setiap daemon punya 1..`SF_SYNC_PEERS_MAX` (default 8) peer, dan record diteruskan, jadi graf apa pun yang terhubung (mesh, rantai, bintang) konvergen. Desain ini mengikuti literatur yang sudah teruji:

| Mekanisme | Dasar |
|---|---|
| Stempel Lamport per tulisan, urutan total `(lamport, origin)` | Lamport, *Time, Clocks, and the Ordering of Events*, CACM 1978 |
| Dot `(origin, oseq)` + version vector (oseq kontinu tertinggi per origin) untuk dedup | Parker dkk., *Detection of Mutual Inconsistency*, IEEE TSE 1983; Almeida dkk., *dotted version vectors*, DAIS 2014 |
| Anti-entropy per link: log pengirim diputar ulang berurutan, penerima dedup per dot dan meneruskan | Demers dkk., *Epidemic Algorithms*, PODC 1987; Petersen dkk., *Bayou anti-entropy*, SOSP 1997 |
| Register last-writer-wins per key (komutatif, idempoten) | Shapiro dkk., *CRDTs*, SSS 2011 |
| GC tombstone saat stabil secara kausal (matrix clock) | Wuu & Bernstein, *Replicated Log and Dictionary*, PODC 1984 |

Aturan:

- **Penerimaan per link (`SfSyncRx.agreed`):** hanya record lokal peer `agreed + 1` yang diproses; `seq <= agreed` duplikat, `seq > agreed + 1` GAP (minta resend dari `agreed + 1`). Setiap link memutar ulang log peer secara berurutan.
- **Merge (`sf_index_commit_remote`):** dot `oseq <= vv[origin]` → duplikat. `oseq == vv+1` → bandingkan `(lamport, origin)` dengan stempel slot key (termasuk tombstone). Menang: record ditulis apa adanya (stempel asli) ke WAL lokal. Kalah: ditulis sebagai **NOOP** (hanya dot, tanpa key/value) agar version vector tetap kontinu dan record bisa diteruskan.
- **Replay tanpa membandingkan stempel:** record hanya masuk WAL sebagai PUT/DELETE bila menang saat di-append, jadi urutan WAL lokal sudah merupakan urutan pemenang. Replay deterministik dan sama dengan state live (diuji dengan restart acak di `test_converge.c`).
- **Fail-closed:** ditolak bila ada gap di stream satu origin, bila origin sama dengan diri sendiri (dot kembali, misalnya setelah restore backup), atau bila origin tak dikenal membawa stempel `<= gc_watermark` (bisa menghidupkan key yang tombstone-nya sudah di-GC, masalah "death certificate" Demers 1987 / *zombie* Cassandra).
- **Identitas node:** record `IDENT` dengan origin acak 32-bit (`/dev/urandom`, cadangan jam+pid) ditulis sebelum tulisan lokal pertama; jadi `semfsd`, `semfs_fuse`, dan `chrono` tidak pernah berbagi dot. Daemon sync menulisnya saat start agar bisa diumumkan sejak heartbeat pertama.
- **Node baru:** daemon sync dengan WAL kosong menolak tulisan lokal (`frozen`) sampai log setiap peer sudah tersusul sekali. Stempelnya lalu berada di atas horizon GC yang dipakai peer-peernya.
- **Hasil:** tidak ada rebase dan tidak ada "rollback sesaat". Klien hanya melihat nilai lama digantikan nilai pemenang.

### GC tombstone

Tombstone (slot mati yang tetap menyimpan stempel) diperlukan agar tulisan lama yang terlambat tiba tetap kalah. Tombstone dengan stempel `T` boleh dibuang bila `T <= H`, dengan:

```
H = min( lamport sendiri,
         untuk setiap node o yang dikenal: L_o bila vv[o] >= n_o, selain itu 0 )
```

`(n_o, L_o)` adalah snapshot node o (oseq miliknya dan jam Lamport-nya pada saat yang sama), disebar lewat gossip di heartbeat dan diteruskan antar node; snapshot hanya bertambah. H bernilai 0 selama ada peer langsung yang belum terdengar, atau ada origin di version vector yang belum pernah mengirim snapshot. Kebenarannya: setiap tulisan o setelah snapshot berstempel `> L_o >= T`, dan semua tulisan o sebelum snapshot sudah kita miliki (`vv[o] >= n_o`).

- Tanpa peer (FUSE, `semfsd` tanpa sync), horizon yang dicatat dibatasi ke Lamport tertinggi yang ada, bukan "tak terhingga"; WAL yang sama nanti bisa dipakai dengan sync tanpa membuang tombstone yang masih dibutuhkan.
- Horizon yang akan dipakai dicatat sebagai record `HORIZON` tepat sebelum kompaksi yang memakainya, jadi replay membuang tombstone yang sama di titik yang sama.
- Tanpa peer (mandiri), `gc_candidate` bernilai `UINT64_MAX` di memori, jadi semua tombstone bisa dibuang sekaligus; hanya nilai yang ditulis ke record `HORIZON` yang dibatasi, seperti di atas. Tombstone dari record v1 (origin 0) selalu bisa dibuang.
- Keanggotaan bersifat terbuka: node yang belum pernah terdengar dan menulis dengan stempel rendah ditolak (bukan menyebabkan divergensi).

### Retire: mengeluarkan penulis yang hilang

Node yang mati selamanya tidak pernah mengirim snapshot baru, jadi H berhenti naik (masalah klasik GC dengan keanggotaan dinamis; Bauwens & Gonzalez Boix, VMIL 2019). Operator mengeluarkannya dengan `semfsd --wal W --retire ORIGIN` (offline, WAL dikunci daemon). Perintah itu menulis record `RETIRE` (origin target + `vv[target]` di node itu) dengan dot milik node penerbit, jadi direplikasi, di-dedup, dan di-replay seperti record lain (Bayou juga memodelkan retirement sebagai *write*, Petersen dkk. 1997).

- **Cut:** beberapa RETIRE untuk target yang sama digabung dengan **maksimum** (komutatif). Setiap record target sampai cut ada di node penerbitnya, jadi pasti tersebar; cut minimum justru bisa membuat node yang sudah memegang record di atasnya berbeda dari node lain, dan link-nya macet (ditemukan oleh `test_retire` di `test_sync.c`).
- **Horizon:** target dilewati begitu `vv[target] >= cut` di node ini.
- **Record target setelah cut:** ditolak hanya bila stempelnya `<= gc_watermark` (bisa menghidupkan key yang tombstone-nya sudah dibuang). Stempel lebih tinggi menang melawan tombstone mana pun yang sudah dibuang, jadi aman diterapkan di semua node.
- **Node yang di-retire** menolak tulisan lokal (dan mencetak peringatan saat mengetahuinya), karena tulisannya tidak lagi ikut menahan GC. Ia bergabung lagi dengan WAL baru (origin baru).
- **Prasyarat operator:** target benar-benar mati dan semua tulisannya sudah tersebar (`--members` menunjukkan jumlah tulisan yang sama di semua node). Prasyarat yang sama berlaku untuk `nodetool removenode` di Cassandra.

### Fragmen dan kontrol

- Fragmen di luar urutan atau magic/versi/panjang/CRC salah ditolak `SF_SYNC_INVALID` tanpa mutasi. Record peer yang ditolak merge dicatat ke stderr dan link berhenti di situ (fail-closed).
- `sf_sync_send_wal` membaca record lokal berurutan lewat `sf_wal_read` dan memecahnya ke callback emit.
- **Hello catch-up (`SB`):** payload 11 byte `SB` + versi 1 + `seq` u64, hanya di stream catch-up TCP (lihat Catch-up lewat TCP).
- **Resend (`SR`):** payload 11 byte `SR` + versi 1 + `seq` u64. Saat GAP, gap playout `wirebus`, atau heartbeat menunjukkan peer punya record yang belum di-merge (`tip > agreed + 1`), penerima meminta `agreed + 1` (maks. sekali per 20 ms per link); pengirim menyetel ulang kursor link itu.
- **Heartbeat (`SH`):** `SH` + `tip` u64 + `count` u8 + `count` × (`origin` u32, `n` u64, `lamport` u64), maksimal `SF_INDEX_ORIGINS_MAX + 1` entri (static assert: muat satu payload). Format lama 2 dan 10 byte tetap diterima.

## Keamanan sync

`--sync-key FILE` (≥ 32 byte, file biasa mode `0600`) mengaktifkan `auth.c` di sekitar setiap datagram `wirebus` (data, paritas, SACK):

```
epoch[4] counter[8] ciphertext[n] tag[16]      (overhead 28 byte, MTU 1200 → 1228)
```

- Kunci per pasangan (pengirim, penerima): `enc = HMAC(psk, "sfe\0" || sender_be32 || receiver_be32)`, `mac = HMAC(psk, "sfm\0" || sender_be32 || receiver_be32)`. Stream catch-up TCP memakai `"sfeb"` dan `"sfmb"` sebagai ganti `"sfe\0"` dan `"sfm\0"`. Satu node dengan beberapa peer memakai epoch yang sama dan counter yang mulai dari 0 di setiap link; karena kuncinya berbeda per link, keystream tidak pernah berulang, dan paket yang disegel untuk satu peer gagal diverifikasi di peer lain. Semua node yang memegang PSK dipercaya: record yang diteruskan tidak diautentikasi per origin.
- Enkripsi ChaCha20 (RFC 8439) dengan nonce `epoch || counter`, lalu HMAC-SHA256 atas header + ciphertext, dipotong 16 byte (*encrypt-then-MAC*). Verifikasi tag memakai perbandingan waktu-konstan sebelum dekripsi.
- `epoch` dibaca dari `WAL.epoch`, dinaikkan, ditulis di tempat (baris lebar tetap 22 byte: baris 0 epoch sendiri, lalu satu baris `session epoch` per peer; file satu-peer lama tetap terbaca) dan di-`fsync` (plus `fsync` direktori saat file baru dibuat) sebelum paket pertama dikirim. Epoch peer tertinggi yang autentik ikut disimpan, sehingga paket dari epoch lama (rekaman sesi sebelumnya) ditolak, juga setelah restart. File ditulis ulang utuh dan di-`ftruncate`, sehingga baris peer lama tidak terbaca kembali; bila satu sesi muncul dua kali, epoch tertinggi yang dipakai. Di dalam satu epoch, jendela geser 64 paket atas `counter` (RFC 4303 §3.4.3) menolak paket yang diputar ulang, termasuk setelah stream `wirebus` dibuka ulang.
- Paket gagal verifikasi dibuang diam-diam, sama seperti paket hilang; pemulihan tetap lewat SACK/resend.
- Diuji dengan vektor SHA-256, HMAC RFC 4231 (kasus 2 dan 6), ChaCha20 RFC 8439 §2.4.2, plus tamper, kunci salah, refleksi, replay epoch, replay di dalam epoch (jendela geser), isolasi kunci antar-link dan antar-channel TCP/UDP (`test_auth.c`), dan end-to-end di `test_daemon.c`.

## Daemon/CLI `semfsd`

`semfsd.c` merangkai WAL + index + listener 9P `AF_UNIX` + sync `wirebus` dalam satu proses tanpa heap pada jalur pesan.

Contoh argumen:

```sh
./semfsd --wal /path/semfs.wal --socket /tmp/semfs.sock
./semfsd --wal /path/semfs.wal --socket /tmp/semfs.sock \
  --sync-port 31001 --sync-session 101 \
  --sync-peer 10.0.0.2:31002 --sync-peer-session 102 \
  --sync-peer 10.0.0.3:31003 --sync-peer-session 103 --wifi
```

- `--wal` membuka/membuat WAL dengan `repair_tail=true`, lalu index dibangun ulang lewat replay.
- `--socket` membuka listener 9P lokal; koneksi dilayani nonblocking bersama loop sync dalam `SF_DAEMON_CLIENTS` slot tetap (default 4, bisa diubah lewat `CPPFLAGS`) (masing-masing punya buffer request/response dan `SfP9Session` sendiri, tanpa heap). Bila slot penuh, koneksi baru menunggu di backlog listener sampai ada slot kosong.
- Flag sync bersifat opsional; bila dipakai, `--sync-port`, `--sync-session`, dan minimal satu pasangan `--sync-peer` + `--sync-peer-session` wajib (dipasangkan sesuai urutan, maks. `SF_SYNC_PEERS_MAX`; semua id berbeda; satu keluarga alamat). `--sync-peer` menerima `IPv4:PORT`, `[IPv6]:PORT`, atau `hostname:PORT` (di-resolve sekali saat start lewat `getaddrinfo`). `--wifi` mengaktifkan profil Wi-Fi `wirebus`. Dengan `--sync-key`, `semfsd` juga mendengarkan TCP di nomor `--sync-port` untuk catch-up; bila gagal, ia memberi peringatan dan sync hanya lewat UDP.
- Saat idle, pengirim sync mengirim payload heartbeat `SH` setiap 2,5 ms agar urutan DATA `wirebus` tetap kontinu dan tidak dianggap gap oleh penerima; fragmen WAL hanya dikirim pada tick yang sama dan tidak diselingi heartbeat. Heartbeat membawa ujung WAL pengirim dan snapshot origin (format di Fragmen dan kontrol). Penerima yang belum me-merge sampai ujung itu (`tip > agreed + 1`) meminta resend dari `agreed + 1` (maks. sekali per 20 ms). Ini menutup kasus macet ketika record **terakhir** atau permintaan resend itu sendiri hilang: sebelumnya tidak ada record berikutnya yang memicu deteksi gap. Bila peer diam lebih dari 1 detik (proses dijeda, jaringan putus, host kelebihan beban), `wirebus` menutup stream penerima secara permanen; `semfsd` membukanya kembali dan meminta resend dari `agreed + 1`. Tanpa ini sync berhenti selamanya setelah jeda singkat (ditemukan di Pi; diuji dengan SIGSTOP 1,5 detik di `test_daemon.c`). Jalur yang sama memulihkan keadaan saat seq `wirebus` pengirim, yang tidak berputar ulang, habis (setelah sekitar 124 hari pada 400 paket/s): pengirim memulai stream baru, penerima menutup stream lama setelah 1 detik lalu membukanya kembali.
- Cursor sync per link mulai dari WAL seq 1 setiap start; duplikat di peer diabaikan per dot. Penulis konkuren di node mana pun aman (lihat Replikasi N node).
- Admin offline (tanpa `--socket`): `--members` mencetak setiap origin, jumlah tulisannya (`vv`), dan statusnya (`self`/`active`/`retired`); `--retire ORIGIN` menulis record RETIRE lalu keluar (gagal untuk origin tak dikenal, diri sendiri, atau bila node ini sudah di-retire).
- `SIGINT`/`SIGTERM` menghentikan loop, menutup koneksi, `fsync` WAL, menutup/meng-unlink socket, lalu keluar. Restart memulihkan state dari WAL.

## Rencana mount lintas OS

Urutan implementasi yang disarankan:

1. **API lokal** (`index.h`, `fallback.h`): selesai.
2. **Server 9P2000** (`p9.c` + `semfsd`): selesai, diuji end-to-end oleh `test_daemon.c` dan `test_p9_server.c` dengan klien masing-masing. v9fs Linux (`trans=unix`) lulus `test_9p_mount.sh`; plan9port belum diuji; TCP belum diimplementasikan.
3. **Adapter FUSE** (`semfs_fuse`): selesai; uji mount kernel lulus di macOS (macFUSE) dan FreeBSD 15.1 (fusefs), belum dijalankan di Linux.
4. **NFS loopback**: belum diimplementasikan.
5. **Windows/seluler**: tidak ada klien native.

Mount layer hanya menerjemahkan operasi filesystem ke API inti; mount tidak menulis langsung ke format WAL. Penulisan dari mount masuk ke WAL lebih dulu, lalu index diperbarui, lalu sync engine mengirim delta.

## Tata letak file prototipe

- `DESIGN.md`: dokumen ini.
- `wal.h`, `wal.c`: API dan implementasi WAL append-only.
- `index.h`, `index.c`: replay WAL ke index path/tag/edge berarena tetap.
- `p9.h`, `p9.c`: handler pesan 9P2000 di atas WAL + index.
- `p9_server.h`, `p9_server.c`: `sf_p9_listen`, socket listen `AF_UNIX` yang hanya bisa diakses pemilik.
- `fallback.h`, `fallback.c`: adapter netral `SfMount` (`lookup`, `info`, `read`, `list`, `write`) untuk NFS/FUSE.
- `semfs_fuse.c`: adapter FUSE3 high-level di atas `SfMount` (build memakai `pkg-config fuse3`).
- `sync.h`, `sync.c`: fragmen/reassembly record WAL di atas payload `wirebus` v2 + guard duplikat/gap.
- `semfsd.c`: daemon/CLI terpadu WAL + index + 9P AF_UNIX + sync wirebus.
- `auth.c` / `auth.h`: SHA-256, HMAC-SHA256, ChaCha20, dan segel/buka paket sync.
- `test_auth.c`: vektor resmi kripto, tamper, kunci salah, refleksi, replay epoch, jendela replay di dalam epoch, isolasi kunci per link dan per channel, buka in-place.
- `test_wal.c`: uji replay, append ulang, torn tail (termasuk record robek yang diikuti nol), CRC rusak, lock, record v1/v2, window baca setelah truncate dan buka ulang, serta append gagal (batas ukuran file) yang tidak meninggalkan byte.
- `test_index.c`: uji rekonstruksi index, tombstone, directory listing, tag, edge/backlink, seq duplikat, create/remove/rename, dan churn melewati batas slot.
- `test_p9.c`: uji protokol 9P (version, attach, walk, open, create, read, write, stat, wstat, remove, clunk, error) dan adapter fallback.
- `test_p9_server.c`: menjalankan `semfsd` sungguhan dan menguji socket-nya: mode `0600`, penolakan mengganti file yang bukan socket, frame terpecah, disconnect, frame pendek/oversized, create/remove, dan persistensi WAL setelah shutdown.
- `test_mount.c`: uji `SfMount` info/read/list/write dan persistensi WAL setelah reopen.
- `test_sync.c`: uji fragmen record besar, replay idempoten, gap/resend, fragmen out-of-order, magic invalid, dan transfer lintas-node lewat transport `wirebus`.
- `test_daemon.c`: uji end-to-end dua `semfsd`: beberapa sesi 9P konkuren di node A, tulis 9P di node A → sync `wirebus` → baca 9P node B, tulis balik di node B → sync balik → baca 9P node A, graceful shutdown, dan verifikasi persistensi WAL setelah restart. Juga menjalankan `chrono run --wal` di node A, sync record `p/chrono/<detik_mulai>-<pid>` ke node B, membaca event lewat 9P di node B, lalu memverifikasi WAL/index setelah stop. Pasangan ini memakai `--sync-key` (terenkripsi) dan memeriksa isi `WAL.epoch`; kunci dengan mode `0644` ditolak.
- `test_fuzz.c`: fuzz semua parser yang menerima byte dari peer atau klien 9P (frame `wirebus`, SACK, parity, paket tersegel, record dan file WAL, fragmen sync, request 9P) dengan input valid yang dimutasi dan input berformat benar berisi field bermusuhan; cek batas output, pemalsuan dan replay, record tanpa byte sisa, dan replay WAL hasil merge. Deterministik per seed (`./test_fuzz ITERASI SEED`).
- `Makefile`: `make test` tanpa dependensi eksternal; `WB_DIR` menunjuk sumber `wirebus` (default `../wirebus`), `CHRONO_DIR` menunjuk modul `chrono` untuk uji integrasi trace (default `../chrono`).

## Kriteria lanjut ke tahap berikutnya

- Semua uji WAL, index, 9P, listener socket, sync `wirebus`, daemon end-to-end, dan `SfMount`/mount view lulus di Mac, Pi, dan FreeBSD dengan sanitizer.
- `semfs_fuse` lulus uji mount kernel manual di macOS, FreeBSD dan Linux; `semfsd` lulus uji mount v9fs Linux.
- Tahap berikutnya: proyeksi `.graph/` opsional, uji mount di CI, transport TCP untuk klien 9P lain, adapter NFS userspace.
