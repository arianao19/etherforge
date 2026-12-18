# Berkontribusi

[English](CONTRIBUTING.md) | Bahasa Indonesia

Patch, laporan bug, dan pertanyaan dipersilakan. Mulailah dari [docs/WALKTHROUGH.id.md](docs/WALKTHROUGH.id.md); dokumen itu menunjukkan letak setiap bagian dan aturan apa yang harus dijaga oleh sebuah perubahan.

## Melaporkan bug

Sertakan platform (`uname -a`), kompiler (`cc --version`), perintah persisnya, dan output lengkapnya. Untuk WAL yang tidak mau terbuka, sebutkan apakah mesin kehilangan daya atau prosesnya di-kill, dan simpan salinan file itu.

Masalah keamanan (misalnya di `semfs/auth.c` atau jalur sync): laporkan secara privat lewat "Report a vulnerability" di tab Security, jangan di issue publik. Lihat [SECURITY.md](SECURITY.md).

## Aturan untuk kode

- C11 dengan fallback C99, hanya POSIX.1-2008 (FUSE satu-satunya pengecualian opsional). Tanpa ekstensi kompiler, tanpa dependensi baru.
- Tanpa heap di jalur panas. State baru masuk ke array tetap yang ukurannya diatur macro yang bisa diubah lewat `CPPFLAGS`.
- Fail closed: kembalikan `bool` atau enum, tolak input buruk sebelum mengubah state apa pun, dan jangan pernah menulis record WAL yang akan ditolak replay.
- Integer di wire dan di disk memakai big-endian (9P memakai little-endian, sesuai spesifikasinya), ditulis byte demi byte. Jangan pernah `memcpy` sebuah struct ke wire.
- Nolkan struct dengan `memset`, bukan `= {0}`: gcc sebelum 4.7 memberi peringatan untuk itu di bawah `-Wextra`, dan compiler lama didukung.
- Ikuti gaya kode di sekitarnya: indentasi 4 spasi, `snake_case`, prefix modul (`sf_`, `wb_`, `chrono_`), baris sampai sekitar 80 kolom.
- Komentar menjelaskan mengapa, bukan apa. Batas yang diketahui ditulis sebagai `shortcut: <limit>, <when to replace>`.
- Buat perubahan tetap kecil dan hanya tentang satu hal.

## Tes

Setiap perbaikan bug disertai tes yang gagal tanpa perbaikan itu. File tes memakai `#undef NDEBUG` agar `assert` di dalamnya selalu berjalan.

Sebelum mengirim patch, jalankan dari root repositori:

```sh
make test WERROR=-Werror
make clean && make test STD=-std=c99 WERROR=-Werror
make clean && make test CC="cc -fsanitize=address,undefined -fno-sanitize-recover=all -g"
make clean
```

Bila Anda menyentuh kode merge, sync, atau GC, jalankan juga `make -C semfs stress`. Bila Anda menyentuh kode portabilitas, jalankan suite di minimal satu sistem Linux dan satu sistem BSD atau macOS, dan sebutkan sistem mana saja di deskripsi patch. CI menjalankan Linux dan macOS (C11, C99, sanitizer) serta FreeBSD.

## Dokumentasi

Bahasa Inggris adalah bahasa utama; setiap dokumen punya terjemahan bahasa Indonesia di sebelahnya (`*.id.md`). Perbarui file bahasa Inggris sesuai perubahan Anda. Memperbarui terjemahannya juga sangat membantu; bila tidak bisa, sebutkan di patch dan maintainer akan mengerjakannya.

Format dan protokol dispesifikasikan di dokumen modul (`semfs/DESIGN.md`, `wirebus/DESIGN.md`). Perubahan format harus memperbarui spesifikasinya di patch yang sama dan harus menjaga file WAL lama tetap bisa dibaca.

## Lisensi

Dengan berkontribusi, Anda setuju bahwa kontribusi Anda dirilis di bawah [lisensi 0BSD](LICENSE).
