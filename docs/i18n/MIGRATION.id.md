# ngx_cache_purge

[README](README.id.md) · [Direktif](DIRECTIVES.id.md)

<a id="migration"></a>

## Migrasi

<a id="queue-and-status-changes"></a>

### Perubahan antrean dan status

Perubahan struktur SHM memerlukan restart penuh. Sintaks metode/ACL dan handler protokol tetap tersedia. v4 memakai JSON secara default, kode hasil yang sama pada header dan isi, serta `200 no_match` untuk entri yang tidak ada. `cache_purge_legacy_status` hanya menghasilkan peringatan. Perbarui klien sesuai [kontrak HTTP](../HTTP_RESPONSES.md). Kapasitas mencakup tugas yang sudah ditetapkan; kelebihan beban menunggu penerimaan. Duplikat aktif dapat menjadwalkan penelusuran ulang.

Status menambah kolom tanpa mengubah nama lama. `requests.overflow` kini menghitung penunggu penerimaan. Metrik bersifat perkiraan dengan counter kumulatif 64-bit. Build berthread mendaftarkan `default` otomatis bila dirujuk; pool bernama mengisolasi I/O. Konfigurasi status saja mengalokasikan SHM.

Generasi/REFRESH diaktifkan eksplisit pada v4.0. Ikat `cache_purge_key` dan gunakan `$cache_purge_key` sebagai seluruh kunci native di setiap location peserta. Nama fisik berubah; file lama menjadi dingin dan menunggu expiry inti atau pembersihan lama eksplisit. Simpan penanda status bersama cache. Location PURGE lama tidak otomatis mendapat REFRESH. Pengguna PR60 eksperimental harus mengatur endpoint/profil baru dan paginasi; respons tak terbatas, tebakan URI/Host dan perluasan metode implisit PR60 bukan janji kompatibilitas.

<a id="enabling-namespace-persistence"></a>

### Mengaktifkan persistensi namespace

Kunci generasi merupakan opt-in (lihat di atas). Mempertahankan epoch dan aturan sebuah namespace lintas restart yang rapi merupakan opt-in lanjutan dengan prasyarat. Kontraknya ada di [operasi kunci generasi](OPERATIONS.id.md#the-clean-restart-contract); referensinya di [direktif](DIRECTIVES.id.md#cache_purge_namespace).

1. Jalankan master dan worker-nya sebagai pengguna yang berbeda. Master root dengan `user nobody;` (atau pengguna worker lain apa pun) memenuhi syarat. Master bukan root, `user root`, dan nginx rootless tidak memenuhi syarat: run seperti itu tidak pernah memulihkan atau menerbitkan snapshot, dan tidak ada opt-in. Run itu berjalan tanpa persistensi (`degraded_reason: same-uid`) hanya selama catatan lineage dapat dicabut, yaitu selama induk direktori status dimiliki master dan tidak dapat ditulis oleh grup maupun pihak lain; selain itu cache-nya dimatikan dan permintaan diteruskan dengan alasan yang sama. Hanya Linux yang menyediakan backend kunci dan deskriptor yang dibutuhkan.
2. Siapkan induk direktori status. Induk itu harus dimiliki pengguna master dan tidak dapat ditulis oleh grup maupun pihak lain, karena catatan lineage ditulis di samping direktori. Untuk master root dan direktori status `/var/lib/nginx/cache-purge`:
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   Master sendiri membuat direktori status dengan mode `0700` saat belum ada. Jika rilis lama membiarkannya dimiliki pengguna worker, kembalikan sekali: `chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`. Volume terpasang harus memperlihatkan kepemilikan yang sama kepada master.
3. Siapkan lokasi direktori kontrol. Modul membuat `/var/lib/ngx-cache-purge` dengan mode `0700` saat pertama dipakai; induknya (`/var/lib`) harus dimiliki pengguna master dan tidak dapat ditulis oleh grup maupun pihak lain, dan lokasinya harus dapat ditulis master. Di dalam kontainer, pastikan itu bukan mount hanya-baca atau milik worker. Jika lease tidak dapat diterbitkan di sana, cache namespace dimatikan (`control-directory`).
4. Jaga direktori tetap lokal. Sistem berkas jaringan, serta direktori status yang dipakai bersama antar-host atau antar-versi modul yang berbeda, berada di luar jaminan kepercayaan.
5. Deklarasikan namespace, ikat dengan `cache_purge_key`, pakai `$cache_purge_key` sebagai kunci cache asli, lalu jalankan nginx. Periksa log dan respons status: namespace yang sehat tidak menampilkan bidang `persistence`. Start pertama adalah cold start menurut definisinya, karena belum ada snapshot.
6. Hentikan nginx secara rapi agar snapshot pertama di-commit, lalu jalankan lagi: respons status mempertahankan `epoch` yang sama dan entri yang tidak tersentuh kembali HIT. Shutdown tidak bersih, kill sebelum snapshot selesai, atau run degraded merotasi epoch pada start berikutnya, dan setiap entri kembali MISS.

Reload tidak pernah mengevaluasi ulang lingkungan: mengganti pengguna worker atau memperbaiki direktori baru berlaku setelah restart penuh. Mengubah ukuran, jalur, atau nama namespace memang memerlukan restart penuh.

Perilaku yang menyertai build persistensi: PURGE dan REFRESH menjawab `500 cache_unavailable` selama cache namespace dimatikan; invalidasi yang tiba setelah snapshot shutdown dimulai ditolak, klien tidak mendapat respons sukses, dan log menyebut penolakannya; dan `namespaces[].epoch` pada respons status dipertahankan lintas restart yang rapi dan tepercaya alih-alih berubah pada setiap restart penuh. Lihat [respons HTTP](../HTTP_RESPONSES.md).

<a id="resetting-and-recovering-namespace-state"></a>

### Mereset dan memulihkan status namespace

Modul tidak pernah menghapus snapshot atau catatan lineage, dan tidak dapat mendeteksi rollback lengkap yang dilakukan di luar batas yang diasumsikan. Reset karena itu merupakan tindakan operator dengan batas yang jelas:

| Tindakan | Efek |
|---|---|
| Menghapus hanya file status (`<hex(name)>.state`, penanda, file epoch) atau hanya catatan lease | Snapshot lama tidak pernah dipulihkan: start berikutnya cold start, menulis snapshot dan lease baru, dan restart hangat berlanjut setelah commit bersihnya sendiri |
| Menghapus file status dan catatan lease, atau mengonfigurasi jalur status yang benar-benar baru | Semuanya langsung direset: start berikutnya cold start senyap |
| Hanya memperbaiki izin | Bukan pemulihan. Pemulihan otomatis kembali mempercayai jalur yang diperbaiki; setelah pelanggaran apa pun gunakan salah satu baris di atas |

Gunakan reset ketika direktori status, induknya, direktori kontrol, atau leluhurnya pernah dapat ditulis oleh penyerang atau pengguna worker; ketika worker terkompromi, meskipun tidak ada penyerang yang pernah menulis direktori status, karena aturan berada di memori bersama dan shutdown bersih berikutnya mempertahankan apa pun yang diubah worker jahat di sana di status persisten; ketika snapshot atau catatan lineage diganti di luar modul; setelah run degraded bila tidak boleh ada status lama yang tersisa; sebelum upgrade kembali ke versi dengan persistensi setelah versi tanpa persistensi pernah dijalankan (lihat [Rollback](#rolling-back)); atau ketika log menyebut pemulihan yang ditolak dan status bersih lebih dipilih daripada menunggu commit bersih berikutnya.

Start yang ditolak atau degraded tidak pernah menjadi alasan mengosongkan direktori cache NGINX: file cache memakai epoch dalam kuncinya, sehingga epoch yang dirotasi membuatnya tidak dapat diakses dengan sendirinya, dan file itu kedaluwarsa melalui manajer cache yang biasa.

<a id="binary-upgrade"></a>

### Upgrade biner

Master yang start ketika master sebelumnya masih hidup mendapati kunci status dipegang dan mematikan cache setiap namespace persisten selama sisa hidupnya, dengan alasan `lock-contention`: permintaan diteruskan ke origin, dan PURGE serta REFRESH menjawab `500 cache_unavailable`. Tidak ada yang mengaktifkan cache kembali saat runtime; reload maupun berhentinya master lama tidak mengubahnya. Setelah upgrade biner (`USR2`), restart nginx sepenuhnya agar cache kembali. Master yang baru start setelah master sebelumnya berhenti memulihkan seperti biasa; itulah yang dilakukan stop lalu start yang berurutan.

<a id="rolling-back"></a>

### Rollback

Versi tanpa persistensi namespace tidak menyentuh direktori status. Jika versi seperti itu dijalankan di atas cache yang dipersistensi oleh versi dengan persistensi dan Anda kemudian upgrade kembali, snapshot bersih terakhir dipulihkan apa adanya. Epoch-nya membuat setiap file cache dari sebelum rollback dapat diakses kembali, termasuk objek yang di-PURGE selama versi lain itu berjalan, karena versi itu tidak dapat mencatat PURGE tersebut. Reset status sebelum upgrade kembali: hapus file status dan catatan lease, atau konfigurasikan jalur status yang benar-benar baru. Start berikutnya menjadi cold start dengan epoch baru.

<a id="from-the-original-frickle-module"></a>

### Dari modul FRiCKLE asli

Bentuk metode/daftar akses dan zona/kunci tetap tersedia. Entri yang tidak ada menghasilkan `200 no_match`; hapus `cache_purge_legacy_status` dan perbarui klien. Untuk mengaktifkan pemrosesan latar belakang, tambahkan:

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### Dari nginx-selective-cache-purge-module

Ganti modul; antrean sudah bawaan. Petakan parameter ke `cache_purge_queue_size`, `cache_purge_batch_size` dan `cache_purge_throttle_ms`.
