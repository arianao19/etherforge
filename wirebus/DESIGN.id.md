# wirebus

[English](DESIGN.md) | Bahasa Indonesia

Prototipe C11 untuk UDP (IPv4 dan IPv6) di LAN tepercaya. Probe mendukung RTT v1 serta pengukuran aliran v2 dengan jitter buffer adaptif, SACK, retransmisi dan paritas XOR. `LOCAL_IP` dan `PEER_IP` harus satu keluarga; IPv6 link-local memakai zona (`fe80::1%en0`). Transport ini sendiri tidak mengenkripsi; `semfsd --sync-key` menambahkan enkripsi + autentikasi di atasnya.

## Menjalankan

Dari folder modul:

```sh
cd wirebus
make test
```

Uji loopback dalam satu terminal.

```sh
./probe serve 127.0.0.1 127.0.0.1 &
pid=$!
sleep 1
./probe ping 127.0.0.1 127.0.0.1
wait "$pid"
```

Untuk uji LAN (contoh: host ini 192.0.2.10, peer 192.0.2.5 yang bisa diakses lewat SSH sebagai `peer`), jalankan di terminal pertama. Perintah menyalin kode sumber ke direktori sementara di peer, mengompilasi, lalu membersihkan salinan saat selesai.

```sh
COPYFILE_DISABLE=1 tar -cf - Makefile frame.h monotime.h probe.c test_frame.c transport.h transport.c test_transport.c |
ssh peer '
  set -e
  dir=$(mktemp -d)
  cd "$dir"
  cleanup() {
    for f in probe test_frame test_transport Makefile frame.h monotime.h probe.c test_frame.c transport.h transport.c test_transport.c; do
      if test -f "$f"; then unlink "$f"; fi
    done
    cd /
    rmdir "$dir"
  }
  trap cleanup EXIT
  tar -xf -
  make test
  ./probe serve 192.0.2.5 192.0.2.10
'
```

Begitu muncul `ready`, jalankan di terminal kedua dalam 15 detik.

```sh
./probe ping 192.0.2.10 192.0.2.5
```

Urutan argumen selalu IP lokal lalu IP peer. Server UDP 39471 hanya menerima dari alamat dan port klien 39472 yang ditentukan. Server berhenti setelah 20 balasan atau 15 detik. Klien menunggu maksimal 300 ms per ACK, lalu jeda 100 ms. Kode keluar 0 berarti 20/20. Jitter adalah rata-rata perubahan absolut RTT antarbalasan valid, diukur dengan jam monotonic klien. Probe berurutan ini tidak menguji throughput atau reordering dalam aliran kontinu.

## Probe v2 dan uji beban

Jalankan dari folder `wirebus`. `make test` membangun probe dan menjalankan tes unit. `make test-probe` menambahkan loopback v1 dan v2 untuk ketiga pola dengan seed 42, loopback IPv6 `::1` bila tersedia, dan penolakan alamat beda keluarga. Tes ini memakai port UDP 39471 dan 39472, jadi jalankan terpisah dari uji LAN.

```sh
make test
make test-probe
```

CLI satu arah memakai `./probe v2 serve|ping LOCAL_IP PEER_IP clean|random|burst SECONDS SEED`. Jalankan penerima dulu, lalu mulai pengirim dalam 15 detik. Kedua sisi harus memakai pola, durasi (1-120 detik) dan seed (1-65535) yang sama. Tiga nilai ini membentuk ID sesi. Hindari sesi berimpit pada pasangan alamat yang sama.

```sh
# Terminal peer, setelah make test
./probe v2 serve 192.0.2.5 192.0.2.10 random 30 42
# Terminal host ini
./probe v2 ping 192.0.2.10 192.0.2.5 random 30 42
```

### Tiga node sekaligus

Host ini harus bisa SSH ke kedua peer (kunci host sudah dikenal). Skrip memakai satu koneksi SSH per peer, menyalin sumber ke direktori sementara, menjalankan `make test`, menunggu ketiga penerima siap, dan membersihkan salinan saat selesai. Alamat diberikan lewat environment ("pi" dan "bsd" hanya nama node):

```sh
MAC_IP=192.0.2.10 PI_IP=192.0.2.5 BSD_IP=192.0.2.3 sh mesh.sh 30 42
# tujuan SSH lain dari IP: PI_SSH=user@host BSD_SSH=user@host
```

Setiap pola menjalankan tiga aliran serentak selama 30 detik: host → pi, pi → bsd, dan bsd → host. Tiap node mengirim dan menerima. Pengirim menargetkan 400 DATA/detik × 1024 byte = 3,2768 Mbit/s per aliran sebelum injeksi. XOR4, retry, profil Wi-Fi dan anggaran 150 ms aktif pada semua jalur. Beban berasal dari aliran yang saling bersaing. Uji ini tidak mengukur kapasitas maksimum link.

- `clean` mengirim semua DATA asli.
- `random` memakai hash 32-bit atas seed dan seq. Nilai modulo 100 di bawah 3 dilewatkan.
- `burst` melewatkan tiga DATA berurutan dari setiap 100. Posisi pertama dalam blok bernomor dari satu adalah `2 + seed % 97`.

Pengirim menahan DATA asli setelah encoding sehingga XOR dan retry masih tersedia. Seq 1 selalu dikirim. Seed yang sama menghasilkan pola sama di semua node. Perubahan waktu dan kondisi jaringan dapat mengubah hasil pemulihan.

### Membaca hasil

Baris `tx` milik pengirim dan `played` milik penerima di node yang dicetak. Untuk Mac → Pi, gabungkan `mac/tx` dan `pi/played`. Waktu diukur dengan jam monotonic masing-masing node.

- `offered_mbps` menghitung bit payload yang dibuat sebelum injeksi per durasi kirim. `goodput_mbps` menghitung payload yang benar dan tepat waktu dari penerimaan DATA pertama hingga playout terakhir, termasuk pengisian buffer. Header, paritas dan retry tidak menambah goodput.
- `loss_pct` adalah persentase DATA yang tidak keluar tepat waktu dengan isi benar dari seluruh DATA terjadwal. `recovery_pct` adalah persentase DATA yang sengaja dilewatkan tetapi berhasil diputar. Tanpa injeksi, persentase ini tidak berlaku. `fec` menghitung rekonstruksi XOR, termasuk pemulihan paket yang tidak sengaja dilewatkan. `late` juga dapat mencakup salinan terlambat. `gaps` menghitung slot playout kosong; `dup`, `resyncs`, `outside`, dan `invalid` memisahkan duplikat, pergeseran jadwal, paket di luar jendela, dan paket rusak. `bad` menghitung payload gagal verifikasi.
- `ack_avg_ms`, `ack_max_ms` dan `jitter_ms` mengukur RTT sampai SACK pertama yang menyebut seq sebagai nomor tertinggi. Hanya slot aktif tanpa retry dan tanpa injeksi yang dihitung. Jitter adalah rerata selisih absolut RTT berurutan. Angka mencakup waktu tunggu SACK. Jangan membandingkannya langsung dengan PING/PONG v1. `paced` menghitung jeda spacing yang diterapkan pengirim sebelum mengirim paritas atau retry.
- Kehilangan parsial adalah hasil pengukuran. Kode keluar nonnol menandai argumen salah, gangguan I/O, sesi tidak lengkap, payload rusak, tidak ada sampel ACK atau tidak ada DATA yang berhasil diputar.

### Hasil pengukuran (Desember 2026)

Tiga node: Mac (Wi-Fi 802.11n 2,4 GHz), Raspberry Pi dan PC FreeBSD (keduanya Ethernet 1 GbE), `sh mesh.sh 30 42`, 12.000 DATA per jalur per pola. Satu pengukuran per versi; kondisi Wi-Fi bervariasi antarpengulangan, jadi selisih kecil bukan bukti.

Tabel ini adalah pengukuran setelah perubahan transport P1/P2, tanpa pacing; poin di bawahnya juga mengutip pengukuran berikutnya.

| Pola | Jalur | Diputar | Gagal % | Pemulihan |
|---|---|---:|---:|---:|
| clean | Mac → Pi | 11605 | 3.292 | n/a |
| clean | Pi → FreeBSD | 12000 | 0.000 | n/a |
| clean | FreeBSD → Mac | 11928 | 0.600 | n/a |
| random | Mac → Pi | 11928 | 0.600 | 338/349 (96.848%) |
| random | Pi → FreeBSD | 12000 | 0.000 | 349/349 (100.000%) |
| random | FreeBSD → Mac | 11979 | 0.175 | 336/349 (96.275%) |
| burst | Mac → Pi | 11984 | 0.133 | 346/360 (96.111%) |
| burst | Pi → FreeBSD | 12000 | 0.000 | 360/360 (100.000%) |
| burst | FreeBSD → Mac | 11986 | 0.117 | 346/360 (96.111%) |

- Jalur kabel Pi → FreeBSD memutar 12.000/12.000 di semua pola. Semua penerima melaporkan `bad=0`.
- Cadangan retry khusus burst dinaikkan dari 30 ke 75 ms setelah percobaan pertama: pemulihan burst FreeBSD → Mac naik dari 160/360 (44,4%) ke 346/360 (96,1%).
- Penghitung `gaps`, `late` dan `outside` menunjukkan bahwa loss pada pola clean di jalur Wi-Fi sebagian besar berasal dari keterlambatan dan jitter, bukan paket yang hilang fisik (`late` dan `outside` melebihi `gaps`).
- Pada pengukuran berikutnya, pacing paritas/retry di probe (jeda 150-900 µs mengikuti jitter; DATA tidak ditunda) menurunkan loss clean Mac → Pi dari 2,275% ke 0,592% dan FreeBSD → Mac dari 0,983% ke 0,758%, dengan burst 360/360 di semua jalur.
- FEC interleaving K = 4 kedalaman 3 dicoba: burst pulih 360/360, tetapi retry naik dan pemulihan random turun (97,994% → 91,117%), jadi tidak diaktifkan.

## Format datagram v1

Satu frame per datagram. Bilangan multibyte big-endian. Panjang payload didapat dari panjang datagram dikurangi 12. Penerima harus mendeteksi datagram terpotong sebelum decoding.

| Offset | Byte | Field | Aturan |
|---|---:|---|---|
| 0 | 2 | magic | ASCII WB |
| 2 | 1 | version | 1 |
| 3 | 1 | type | DATA 1, PING 2, PONG 3 |
| 4 | 4 | seq | Per pengirim per pasangan endpoint, 1…4294967295 lalu 1 |
| 8 | 4 | ack | Satu nomor urut spesifik dari peer. Nol berarti tanpa ACK |
| 12 | variabel | payload | Hanya DATA. PING dan PONG tepat 12 byte |

PING memakai ack 0. PONG memakai seq sendiri dan ack sama dengan seq PING. ACK tidak kumulatif. Batasi jendela aktif jauh di bawah 2³¹ dan gunakan selisih modulo saat wrap. Satu sesi aktif per pasangan endpoint. Hindari pemakaian ulang cepat karena v1 belum punya ID sesi.

`wb_encode` menulis header langsung ke buffer milik pemanggil. `wb_decode` meminjam payload sampai buffer dipakai ulang. Tidak ada alokasi heap atau salinan payload di codec. Socket biasa tetap dapat menyalin data di kernel.

MTU IPv4 1500 tanpa opsi memberi 1472 byte UDP dan 1460 byte data setelah header. Mulai dengan 1200 byte UDP atau 1188 byte data. Naikkan hanya setelah validasi jalur. Kurangi ruang data bila menambah metadata FEC.

## Tahap 2 • transport v2

Implementasi tersedia di [transport.h](transport.h) dan [transport.c](transport.c). Gunakan subperintah `v2` untuk mengukur transport ini. Pengujian transport v2 ada di [test_transport.c](test_transport.c). Gunakan v2 hanya jika kedua peer menyepakati versi, ID sesi, interval tetap T, tenggat aplikasi dan mode pemulihan sebelum mulai. Satu aliran per sesi dan arah. C11, satu pemilik state per arah, tanpa dependensi atau alokasi pada jalur paket.

### Profil awal

Audit awal tiga node mengukur jitter UDP Mac ke Pi 2,534 ms pada baseline dan 7,216 ms pada pengulangan. Setelah perbaikan PF, Mac ke FreeBSD mencatat p95 72,987 ms, puncak UDP 121,212 ms dan jitter 25,265 ms. ICMP balik mencapai 126,512 ms. FreeBSD ke Pi mencatat jitter UDP 0,329 ms dan p95 1,088 ms. Ini RTT sampel pendek. Pakai sebagai skenario uji dan nilai awal, tanpa mengasumsikan simetri atau membagi RTT dua.

| Jalur | Min / awal / maks buffer | RTT awal untuk retry | Alasan |
|---|---|---|---|
| Ethernet Pi-FreeBSD | 2 / 4 / 10 ms | 2 ms | UDP maksimum 2,472 ms |
| Wi-Fi, termasuk overlay | 10 / 30 / 130 ms | 75 ms | p95 sebelumnya 30,255 ms, ekor baru di atas 120 ms |

Nilai awal dipilih lewat `WbConfig.wifi` dan dibatasi anggaran aplikasi. Aplikasi menetapkan batas yang lebih kecil bila perlu. Dengan anggaran audio 20 ms, batasi buffer ke 20 ms dan hitung frame terlambat. Jangan menunggu 130 ms untuk audio itu. Tolak profil jika anggaran kurang dari minimum. Gunakan jam monotonic lokal untuk semua selisih. Selisih jam dinding antarnode teramati sampai sekitar 220 detik.

### Paket dan memori

Pertahankan offset 0-11, ubah byte versi menjadi 2. Tambah `session_id:u32` nonnol di offset 12. Semua integer big-endian. ID baru untuk setiap sesi. Seq DATA tidak wrap: pengirim yang mencapai UINT32_MAX harus memulai stream baru (ID baru, atau ID yang sama setelah penerima menutup stream lama karena 1 detik sepi, seperti yang dilakukan `semfsd`). DATA mulai dari 1. Jangan terima ID lain tanpa pembukaan sesi baru. PING/PONG tetap pada probe v1 terpisah.

| Tipe v2 | seq / ack | Isi setelah offset 15 |
|---|---|---|
| DATA 1 | nomor DATA / 0 | 1-1184 byte, atau 1-1182 dengan FEC |
| SACK 4 | 0 / nomor DATA tertinggi diterima | mask u64 tepat 8 byte. Bit i mengakui ack − 1 − i. Bit untuk nomor ≤ 0 harus nol |
| XOR 5 | nomor DATA pertama grup / 0 | XOR K panjang u16 lalu XOR payload yang dipanjangkan dengan nol hingga panjang terbesar |

Batas 1200 byte UDP termasuk header. SACK sepanjang 24 byte. XOR maksimal 16 + 2 + 1182 = 1200. SACK dan paritas tidak memakan nomor DATA. Header (versi, tipe, ukuran, sesi) divalidasi sebelum state disentuh. Pemeriksaan isi yang lebih dalam (panjang hasil rekonstruksi XOR, jendela) bisa terjadi setelah slot disiapkan; bila gagal, perubahan dibatalkan dan hanya penghitung (`invalid`, `late`, `duplicates`) yang bertambah. ID sesi tidak mengautentikasi peer.

### Integrasi C11

```c
#include "transport.h"

static WbTx tx;
static WbRx rx;

bool start_stream(void)
{
    WbConfig cfg = {
        .session = 42, .period_us = 2500, .budget_us = 150000,
        .group = 4, .wifi = true, .retry = true
    };
    return wb_init(&tx, &rx, cfg);
}
```

Ganti ID contoh setiap membuka sesi. Kompilasi aplikasi bersama `transport.c`. Pemanggil mengurus socket dan waktu. Berikan timestamp monotonic dalam mikrodetik yang tidak mundur per arah. Semua pointer state dan keluaran wajib valid. Buffer keluaran harus terpisah dari state dan input.

1. **Pengirim.** Panggil `wb_send(&tx, now, payload, len, &data, &parity)` dengan dua `WbPacket`. Jika berhasil, kirim `data.bytes` sepanjang `data.len`, disusul paritas bila `parity.len > 0`. Bila FEC mati, argumen terakhir boleh NULL. Kegagalan bisa berarti ukuran salah, slot masih aktif atau nomor sesi habis. Jangan kirim buffer keluaran saat fungsi mengembalikan false.
2. **Penerima.** Tolak datagram terpotong. Masukkan DATA dan XOR ke `wb_receive(&rx, now, bytes, len)`. Panggil `wb_sack(&rx, now, &ack)` setelah penerimaan, termasuk duplikat, dan saat timer jatuh tempo. Kirim hanya bila true. Teruskan SACK ke `wb_ack(&tx, now, bytes, len)` pada pengirim.
3. **Timer.** Periksa `wb_retry(&tx, now, &packet)` setelah SACK dan secara berkala. Kirim ulang saat true. Jalankan timer setidaknya setiap 1 ms agar ACK tertunda dan playout tidak tergantung paket berikutnya.
4. **Playout.** Panggil `wb_play(&rx, now, &out)` berulang sampai `WB_WAIT` atau `WB_CLOSED`. `WB_PLAY` mengisi `WbData` milik pemanggil. `WB_GAP` melaporkan nomor hilang dengan panjang nol. Setelah `WB_CLOSED`, inisialisasi sesi baru.

Semua memori tetap. TX dan RX masing-masing memiliki ring 64 slot dengan tag seq lengkap. RX menyimpan 33 akumulator untuk menampung grup terkecil yang melintasi batas ring. V2 menyalin data ke slot agar umur buffer socket tidak membatasi pemulihan. Tidak ada alokasi heap. T dibatasi 2,5-50 ms. Pada T minimum, `ceil(130/2,5) + 2 = 54` slot muat. TX menolak penggunaan ulang slot aktif.

### RX dan jitter

1. **EMPTY → FILL** pada DATA valid pertama. Tanpa FEC, tenggat awal adalah waktu kedatangan DATA pertama ditambah target. Dengan FEC, mulai dari basis grup pertama dan sisakan ruang untuk memulihkan anggota awal. Tenggat basis dimajukan sebesar offset DATA × T, paling awal pada waktu kedatangan. Terima hanya jarak maju 0-63 dari `rx.next`. Abaikan duplikat, ACK ulang jika masih dalam riwayat. Pisahkan hitungan duplikat, terlambat, rusak dan di luar jendela.
2. **FILL → PLAY** saat jam lokal mencapai `rx.due`. Jadwal berikutnya bertambah T per nomor. Untuk dua DATA asli baru berurutan naik, hitung `abs(Δarrival − Δseq × T)` dengan selisih bertanda. Abaikan paket pulih lewat XOR dan nomor yang tidak maju. Lonjakan paket terlambat yang nomornya masih maju tetap dihitung. Retransmisi DATA menggunakan byte identik sehingga penerima tidak dapat membedakannya dari kiriman asli. Simpan 128 sampel. Setelah 16 sampel, setiap 16 paket hitung `clamp(min + p95(variation), min, min(max, budget))`. Gunakan nearest rank pada salinan array. Naikkan target segera dan turunkan maksimal 1 ms per 128 sampel. Penyesuaian p95 berlaku saat menjadwalkan nomor berikutnya setelah playout.
3. **PLAY → GAP → PLAY** bila ada lubang. Coba XOR sebelum meminta ulang. Saat due, keluarkan data siap tepat sekali atau laporkan kehilangan dan lanjutkan `rx.next`. Paket sesudah due tidak mengubah output. Setelah 1 detik tanpa DATA valid, tutup sesi dan tunggu inisialisasi baru. Paket terlambat tidak membatalkan gap yang sudah dilaporkan.

**P1 • Sinkronisasi ulang.** Tiga DATA terlambat dengan nomor baru berurutan dan jarak kedatangan 0,5T-2T memicu pergeseran jadwal bila nomor tersebut sudah mencapai atau melewati tenggat kepala antrean. Kedatangan tepat waktu dengan nomor baru memutus hitungan. Duplikat dan hasil XOR tidak dihitung. Paket yang tiba sekaligus tidak membentuk rentetan. Jeda minimum antarsinkronisasi 250 ms.

Penerima mempertahankan nomor berikutnya dan menentukan ulang tenggatnya dari waktu kedatangan terbaru, selisih nomor × T dan target buffer. Jika kepala antrean belum sempat dilaporkan, keluarkan gap sekali dahulu. Penghitung `rx.resyncs` mencatat pergeseran. Ring 64 slot dan riwayat 128 sampel tetap berukuran tetap.

**P2 • Ruang untuk pemulihan.** Bila retry aktif dan DATA maju melompati nomor yang belum diputar, RX menaikkan target setidaknya ke buffer awal (Wi-Fi 30 ms, Ethernet 4 ms). Untuk dua nomor berurutan atau lebih yang terlewat pada profil Wi-Fi, cadangan mencapai 75 ms. Keduanya dibatasi anggaran aplikasi. Tambahkan hanya selisih yang diperlukan. Jika kepala antrean sudah jatuh tempo, terapkan target pada jadwal berikutnya. Ini dapat menaikkan latensi playout sementara, termasuk saat paket hanya tertukar urutan. Tenggat yang sudah lewat tetap lewat.

### SACK dan retransmisi selektif

- Kirim SACK segera saat ada gap atau pemulihan, selain itu setiap dua DATA atau setelah 2 ms, mana yang lebih dulu. Saat highest_rx maju d, geser mask ke kiri d lalu tandai highest lama di bit d−1. Untuk d ≥ 64 kosongkan tanpa shift 64, tandai bit 63 hanya jika d = 64. SACK tidak memicu SACK.
- TX **FREE → SENT → ACKED / EXPIRED → FREE**. Hanya bebaskan nomor yang diakui eksplisit dan masih cocok dengan tag. Abaikan ACK di atas nomor terkirim. Tidak boleh menganggap semua nomor di bawah ack sudah diterima. Hitung p95 RTT dari 128 sampel terakhir dari ACK pertama untuk tiap paket yang tidak diulang, perbarui secara bergulir setelah 16 sampel. RTT mencakup penundaan ACK.
- **SENT → RETRIED** maksimal sekali, seq dan isi identik. Kandidat bila dua nomor lebih tinggi sudah diakui atau setelah `max(2T, 1,5 × RTT95)` tanpa ACK. Gunakan RTT awal hingga estimator siap. Hanya ulang jika `umur_paket + RTT95 + 1 ms < estimasi_batas_playout`. Tepat pada batas, retry dilewatkan tanpa menghabiskan kredit. Batas kiri dan kanan memakai jam pengirim. Jika tidak cukup waktu, jangan ulang. Empat DATA baru memberi satu kredit retry dengan kapasitas satu. Sebelum empat DATA pertama, retry belum tersedia. Mode audio dapat mematikan retry.

Pengirim mengestimasi sisa waktu dari umur sejak kirim pertama. SACK v2 tetap 24 byte, tanpa timestamp penerima. Sebelum 16 sampel RTT, gunakan anggaran aplikasi. Setelah itu, bila ACK nomor lebih tinggi membuktikan lubang, gunakan cadangan RX yang dibatasi anggaran. Dua nomor hilang berdampingan pada mask menandai burst. Tanpa ACK lebih tinggi, gunakan anggaran sampai ada 128 sampel RTT. Setelah riwayat penuh, kurangi estimasi buffer awal 1 ms per 128 DATA sejak nomor lubang terakhir hingga batas bawah profil. Estimasi tidak mengetahui pergeseran jadwal RX secara persis. Paket yang ditunda masih bisa diakui sampai anggaran asli habis.

### FEC dan validasi

`group = 0` mematikan XOR. Pilih K = 2-8 dengan `(K−1)T + 1 ms < budget`. Kedua peer harus menyepakati K di luar protokol. K tidak dikirim di header. Satu paritas per K DATA menambah sekitar 25% pada K = 4 untuk payload sama panjang. Pastikan target playout cukup panjang untuk kedatangan paritas. Grup terakhir yang tidak lengkap tidak menghasilkan paritas. Jangan aktifkan akibat blokir firewall. Jika dua paket hilang, satu paritas tidak cukup.

Grup dimulai pada `1 + K × indeks`, indeks mulai nol. **COLLECT → RECOVER → RELEASE**. XOR tiap payload dan panjang satu kali sesuai bitmap seen. Simpan paritas sekali. Bila tepat satu DATA hilang dan paritas ada, XOR menghasilkan panjang dan isi. Tolak panjang nol, melebihi lebar paritas atau batas payload. Masukkan hasil lewat validasi jendela RX, ACK nomor pulih, abaikan duplikat berikutnya. Akumulator dipakai ulang saat basis grup baru menempati slot tersebut. Jangan menunggu grup parsial saat sesi berakhir.

### Regresi deterministik P1 dan P2

Jalankan `make test`. [test_transport.c](test_transport.c) menggunakan API publik, waktu simulasi dengan langkah 500 µs dan antrean paket statis. Tiap skenario memproses 12.000 DATA berisi nomor urut 4 byte pada interval 2,5 ms. Konfigurasi Wi-Fi, anggaran 150 ms, XOR4 dan retry sama dengan probe. Tes memeriksa nomor, isi dan urutan keluaran.

**P1.** Pada RTT dasar 9 ms, tambahkan waktu tunda satu arah secara permanen setelah frame 6.000. Target RX harus sudah turun ke 10 ms. Kolom menunjukkan frame yang diputar dari 12.000.

| Pergeseran | Sebelum | Sesudah | Resync | Nomor terakhir sesudah |
|---|---:|---:|---:|---:|
| +9 ms | 12.000 | 12.000 | 0 | 12.000 |
| +10 ms | 12.000 | 12.000 | 0 | 12.000 |
| +10,5 ms | 6.000 | 11.997 | 1 | 12.000 |
| +15 ms | 6.000 | 11.996 | 1 | 12.000 |

Sebelum perbaikan, dua skenario terakhir menutup sesi setelah nomor 6.395 termasuk gap. Sesudah perbaikan, tes mengizinkan maksimal delapan gap saat target terlampaui dan menuntut sesi tetap aktif sampai akhir. Tes terpisah memeriksa saat callback penerimaan tiba sebelum playout yang sudah jatuh tempo.

**P2.** Lewatkan DATA 44-46 setiap 100 nomor sesuai seed 42. RTT di sini adalah waktu bolak-balik simulasi di luar waktu tunggu SACK.

| RTT | Pulih sebelum | Pulih sesudah | Retry sebelum → sesudah |
|---|---:|---:|---:|
| 1 ms | 360/360 | 360/360 | 120 → 120 |
| 5 ms | 172/360 | 360/360 | 214 → 120 |
| 9 ms | 156/360 | 360/360 | 240 → 240 |

Pada RTT 22 ms, uji tambahan menghasilkan 120/360 tanpa retry pada iterasi P2 pertama (cadangan 30 ms). Versi akhir mencapai 360/360 dengan 240 retry. Pada RTT 9 ms, iterasi pertama sudah mencapai 360/360 dengan 120 retry. Cadangan lebih panjang memberi kesempatan tambahan untuk mengulang paket yang kadang dapat dipulihkan oleh XOR.

Dengan RTT p95 4 ms dan batas 30 ms, tes tenggat menerima retry saat umur paket 24.999 µs dan menolaknya pada 25.000 µs. Pengujian sebelum perbaikan gagal pada kasus penolakan ini. Format wire, urutan grup XOR dan batas satu retry per DATA tidak berubah. P3 belum dimulai.

### Vektor tes deterministik

- Urutan 1, 3, 4 menghasilkan ack 4, mask 0x5. Setelah 2 pulih, mask 0x7. Pastikan ACK lama tidak membebaskan slot baru.
- Empat payload heksadesimal `01 02`, `03`, `04 05`, `06` menghasilkan panjang XOR 0 dan byte paritas `00 07`. Hapus masing-masing satu per satu lalu dua sekaligus. Hanya kehilangan tunggal boleh pulih.
- Simulasikan duplikasi, urutan terbalik, ACK hilang, selisih 64, batas sesi, lonjakan 121 ms dan tenggat 20 ms. Pastikan tidak ada pengiriman ganda, penantian tak terbatas atau penimpaan slot. Jalankan tes v1 tanpa perubahan.

### Verifikasi 15 Desember 2026

`make test` membangun probe dan menjalankan tes framing v1 serta tes transport v2. Ketiga node memakai sumber yang sama, diverifikasi dengan `cksum`. Di Mac, Clang Static Analyzer, AddressSanitizer dan UndefinedBehaviorSanitizer juga lulus.

| Node | Kompiler | Framing v1 | Transport v2 |
|---|---|---|---|
| Mac mini M6 arm64 | Apple Clang 21.0.0 | Lulus | Lulus |
| Raspberry Pi 4 aarch64 | GCC 12.2.0 | Lulus | Lulus |
| M720q FreeBSD 15.1-RELEASE-p1 amd64 | FreeBSD Clang 19.1.7 | Lulus | Lulus |

Uji unit mencakup grup K = 2-8, tiap posisi paket hilang, paritas sebelum dan sesudah DATA, dua kehilangan, validasi paket rusak, SACK duplikat, RTO, batas sesi, slot penuh dan pemakaian ulang. Simulasi lonjakan 121,212 ms menaikkan target Wi-Fi ke 130 ms dengan anggaran 150 ms. Target tetap dibatasi 20 ms pada anggaran audio 20 ms. Penurunan diuji sebesar 1 ms per 128 sampel stabil.

| UDP dari Mac | Probe v1 | Rerata / maks / jitter RTT v1 (ms) | v2 SACK + retry | v2 XOR4 |
|---|---:|---:|---:|---:|
| FreeBSD | 20/20 | 6,916 / 33,396 / 7,461 | 4/4 | 4/4 |
| Pi | 20/20 | 5,495 / 18,379 / 3,463 | 4/4 | 4/4 |

Uji UDP v2 memakai program sementara dengan pengirim Mac dan penerima pada tiap peer. Pengirim membuat empat DATA satu byte dan sengaja melewatkan nomor 2. Pada sesi tanpa XOR, SACK 0x5 memicu pengiriman ulang nomor 2. Pada sesi XOR4, paritas memulihkan nomor 2 tanpa retry. Kedua penerima mengeluarkan urutan 1-4 tanpa gap dan semua DATA diakui. Uji ini memeriksa interoperabilitas pada dua jalur pendek. Pengukuran berkelanjutan dengan CLI permanen ada di bagian hasil uji beban. Program sementara sudah dibersihkan. Tes deterministik tetap tersedia lewat `make test`.
