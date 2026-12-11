# ngx_cache_purge

[README](README.id.md) · [Direktif](DIRECTIVES.id.md)

<a id="execution-model"></a>

## Model eksekusi

**Tugas** adalah satu operasi wildcard atau `purge_all`. **Batch** adalah jumlah tugas per worker sebelum jeda. **Langkah** adalah satu bagian penelusuran inkremental yang dibatasi; satu tugas dapat memerlukan banyak langkah.

Dengan generasi, satu penyapuan fisik per jalur/namespace menggabungkan seluruh invalidasi yang diterima. Halaman REFRESH adalah operasi HTTP terpisah, bukan tugas antrean purge.

Namespace mengelompokkan kunci yang berbagi aturan invalidasi. Epoch, penghitung generasi, dan aturannya hidup di memori bersama. Restart penuh akan mereset setiap kunci ke generasi 1 dan membuat setiap file cache yang ada tidak terjangkau, sehingga modul dapat mempersistenkannya ke direktori status dan memulihkannya saat start berikutnya — tetapi hanya bila status yang dipersisten dapat terbukti tepercaya. Berbagi namespace lintas jalur cache berarti berbagi invalidasi, sedangkan pembersihan hanya menyasar jalur yang dialamati. Lihat [penyetelan kinerja](#performance-tuning) sebelum penerapan.

| Permintaan dan konfigurasi | Penelusuran file | Penyelesaian HTTP |
|---|---|---|
| Kunci tepat lama, dengan/tanpa Vary | Worker permintaan; Vary menambah penelusuran | Setelah operasi |
| Wildcard atau `purge_all`, antrean mati | Worker permintaan, sinkron | Setelah penelusuran |
| Tugas latar, pool terpilih | Satu tugas pool per worker pada satu waktu | `202` setelah penerimaan |
| Tugas latar tanpa pool yang dapat digunakan | Event loop worker, langkah inkremental | `202` setelah masuk antrean |
| Kapasitas/alokasi habis | Permintaan menunggu penerimaan tanpa penelusuran sendiri | `202` setelah diterima |
| PURGE generasi, bentuk kunci apa pun | Penyapuan namespace tertunda; tanpa membuka/menghapus cache dalam permintaan | `200 invalidated` setelah publikasi dan penerimaan |
| Endpoint REFRESH | Pemindaian terbatas dan hingga 32 HEAD berurutan | JSON `200` dengan kolom penyelesaian/lanjutan |

Baris tanpa generasi menjelaskan perilaku lama. Permintaan generasi yang menunggu kapasitas mengembalikan `200`, bukan `202`, setelah diterima.

Langkah berhenti setelah paling banyak 64 iterasi direktori atau mengamati 5 ms berlalu, termasuk entri terlewati dan akhir direktori. Ini tidak membatasi durasi satu syscall.

Untuk memindahkan I/O latar ke thread, build dengan `--with-threads` dan deklarasikan pool inti dalam konteks **main**, di luar `http`:

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` memilih pool yang ada dalam `http`, `server`, atau `location`. Bawaan `default` dibuat NGINX dengan parameter standar bila dirujuk tanpa deklarasi. Nama khusus wajib dideklarasikan lewat `thread_pool`. Pilihan diwariskan; permintaan pertama yang diterima menentukan eksekutor pekerjaan gabungan. Setiap worker memiliki pool sendiri. Pool penuh memicu pengiriman ulang setelah 10 ms dengan mempertahankan jatah penerimaan, tanpa beralih ke penelusuran sinkron. Tanpa thread, pada Windows, mode proses tunggal, atau jika reload menghapus pool tugas lama, kursor inkremental digunakan.

REFRESH memakai pool terpilih untuk satu pemindai tambahan per worker. Subrequest HTTP native berjalan di event loop; thread I/O tidak mengakses statusnya.

Perubahan struktur antrean/indeks memakai mutex slab. Penerimaan dan callback latar memakai trylock serta pengulangan bertimer. Tugas tertunda **dan berjalan** tetap di rbtree string inti per jalur; perbandingan kunci lengkap mengatasi benturan hash. Biaya indeks `O(log Q)` untuk `Q` tugas belum selesai; pencarian jalur linear terhadap jumlah jalur terdaftar. Daftar `ngx_queue_t` melacak tugas tertunda/aktif. Duplikat aktif pertama meminta pengulangan, berikutnya bergabung. Pengulangan masuk ekor antrean setelah putaran kini agar PURGE berikutnya tidak hilang diam-diam. Purge terus-menerus dapat memicu putaran tambahan. Jatah baru dilepas pada penyelesaian final. I/O dan format respons di luar kunci.

Rbtree hanya mendeduplikasi pembersihan fisik. Aturan generasi berada dalam trie byte terbatas di SHM terpisah. Penyapuan namespace ketat mempunyai identitas indeks berbeda dari tugas kunci lama; keputusan REFRESH memakai jalur pembersihan yang sama.

Antrean penuh atau kegagalan alokasi membuat HTTP menunggu dengan timer 10 ms dan penanganan putus koneksi inti. Permintaan/handler pembersihan tetap di worker pemilik; SHM tidak berisi pointer permintaan. Pembacaan seluruh koneksi HTTP/2 dan HTTP/3 tetap aktif. Tekanan antrean tidak menghasilkan 429/503; PURGE pendek yang telah dibaca tidak menjamin TCP Zero Window. Penantian tetap memakan memori/koneksi: gunakan timeout dan kebijakan penerimaan inti sesuai anggaran koneksi.

Tugas diterima mempertahankan kunci, nama pool, dan perlindungan jalur temporer melewati reload biasa. Duplikat baru memperbarui perlindungan tugas tertunda atau putaran berikutnya. Menutup penerimaan baru mempertahankan pekerjaan lama. Worker yang berhenti secara anggun menyelesaikan putaran kini tanpa mengambil tugas baru. Keluar cepat mengembalikan tugas inkremental belum selesai ke antrean tanpa menuntaskan filesystem di hook keluar. Masa hidup tugas thread yang sudah dikirim dikelola penghentian pool inti.

Epoch PID/slot mengidentifikasi penugasan. Setiap detik worker memeriksa paling banyak 64 catatan aktif per putaran pemulihan, lalu mengantrekan ulang tugas yang pemiliknya keluar. Ini memulihkan penugasan terlantar, bukan jurnal transaksional. Crash saat memperbarui daftar/slab dapat merusak status dan memerlukan restart; penghapusan tepat sebelum crash dapat hilang dari metrik. Tugas tertunda/pengulangan butuh worker aktif: kosongkan antrean sebelum berhenti jika penyelesaian penting. Antrean tidak persisten.

Struktur internal antrean bukan ABI peningkatan. Build dengan struktur berbeda memerlukan restart penuh setelah pekerjaan yang wajib selesai dituntaskan. Reload build yang sama memakai ulang zona.

Penghapusan bersifat best effort. `202` mengonfirmasi penerimaan, bukan penghapusan; putaran selesai bukan snapshot atomik. Permintaan bersamaan dapat membuat entri selama/setelah putaran, dan kesalahan file dicatat. Wildcard/purge penuh menghapus tanpa memperbarui setiap node native secara sinkron. Operasi tepat dan Vary menginvalidasi node yang cocok.

Putaran latar gagal diulang setelah 100 ms, 1 s, dan 10 s, maksimal tiga kali. Tugas tertunda tetap memiliki slot penerimaan/deduplikasi sambil membiarkan tugas lain berjalan. PURGE baru mengatur ulang jendela ini. Setelah habis, tugas dihentikan dengan log error; periksa `cleanup.exhausted` dan ulangi setelah memperbaiki penyimpanan. Invalidasi generasi tetap berlaku walau pembersihan fisik gagal. File hilang adalah race yang diharapkan; file rusak dilewati tanpa pengulangan tak berujung.

<a id="the-clean-restart-contract"></a>

### Kontrak restart bersih

Kontraknya: pulihkan hanya yang tepercaya, selain itu mulai dingin, jangan pernah hidup kembali.

- **Mulai dingin.** Start yang tidak menemukan snapshot tepercaya dimulai dengan epoch baru sepuluh digit dari CSPRNG sistem operasi. Setiap file cache namespace yang ada tetap tidak terjangkau sampai diminta lagi, sehingga origin melihat MISS untuk seluruh namespace sampai cache hangat. Entri yang diinvalidasi tidak pernah kembali: file-nya membawa epoch lama atau generasi di bawah baseline yang dipulihkan.
- **Pemulihan hangat.** Master memulihkan `<hex(name)>.state` hanya bila semua ini berlaku: tidak ada penanda dirty `<hex(name)>.running`; lease pemulihan CLEAN di `/var/lib/ngx-cache-purge` yang menyebut persis jalur status, epoch, serial, dan baseline ini; direktori induk dari direktori status yang dimiliki master dan tidak dapat ditulis oleh grup maupun pihak lain; snapshot dan catatan lineage yang merupakan file biasa milik master dengan satu link dan tanpa izin untuk grup/lain; catatan lineage yang digest SHA-1-nya atas seluruh byte snapshot dan bidang headernya cocok; dan snapshot yang lolos validasi format lengkap ke dalam model sementara pribadi sebelum status bersama disentuh. Setiap kegagalan dicatat beserta alasannya dan namespace mulai dingin; tidak ada yang dipulihkan sebagian.
- **Status tidak tepercaya tidak pernah hidup kembali.** Run degraded mencabut pemulihan otomatis sebelum melayani dengan meracuni catatan lineage; run yang tidak dapat menerbitkan lease RUNNING sebelum mutasi pertamanya tidak caching sama sekali. Modul tidak pernah menghapus snapshot maupun catatan lineage.
- **Tidak ada epoch aman, tidak ada caching.** Bila tidak ada epoch aman yang dapat dibentuk — tidak ada keacakan OS, direktori status yang tidak dapat dipakai secara awet, master hidup kedua yang memegang kunci, induk lineage atau direktori kontrol yang tidak tepercaya — cache namespace dimatikan dan setiap permintaan diteruskan ke origin sampai nginx di-restart. Tidak ada fallback ke penghitung yang dapat diprediksi.
- **Persistensi tidak pernah menghentikan nginx.** Setiap kasus di atas dicatat dan ditampilkan di [respons status](DIRECTIVES.id.md#cache_purge_queue_status) sebagai `persistence: degraded` atau `disabled` dengan `degraded_reason`; lihat [tabel penyebab](DIRECTIVES.id.md#namespace-degraded-and-disabled-modes).

<a id="shutdown-early-and-final-snapshots"></a>

### Shutdown: snapshot awal dan akhir

| Penyebaran | Yang terjadi saat SIGTERM/SIGQUIT | Setelah kill paksa |
|---|---|---|
| Master latar depan (`daemon off`, misalnya kontainer yang menjalankan nginx di latar depan) dan mode proses tunggal | Thread watchdog milik master mengamati shutdown dan mengambil snapshot awal yang terbatas dan best effort sementara worker masih keluar; exit master akhir commit sekali lagi | CLEAN awal bertahan bila selesai; selain itu penanda dirty tetap ada dan start berikutnya dingin |
| `daemon on` bawaan | Modul dengan sengaja tidak memulai watchdog di master daemon, sehingga tidak ada snapshot awal yang diambil; hanya exit master akhir yang commit. Saat reload modul hanya menempel selama thread watchdog dari inkarnasi sebelumnya masih berjalan | Start berikutnya dingin |

Snapshot awal dibatasi: paling banyak 50 percobaan dengan jarak sekitar 100 ms (kurang lebih lima detik), tanpa percobaan ulang tanpa batas, dan tanpa I/O file di handler sinyal. Percobaan pertama menandai namespace sebagai draining: setiap invalidasi PURGE atau REFRESH setelahnya ditolak dan dicatat, dan klien tidak mendapat respons sukses, sehingga tidak ada mutasi yang dapat mengikuti snapshot yang menghapus penanda dirty.

Kedua snapshot memakai satu urutan penerbitan: snapshot → catatan lineage tepercaya → lease CLEAN → penghapusan penanda running beserta fsync direktorinya. Setiap jendela — tulis, fsync, close, rename, fsync direktori, penerbitan lineage atau lease, penghapusan penanda — bersifat fail-closed: penanda dirty tetap ada atau dipulihkan, dan penerbitan yang gagal tidak pernah melaporkan status bersih yang sudah di-commit.

| Snapshot awal | Snapshot akhir | Hasil untuk start berikutnya |
|---|---|---|
| ok | ok | restart CLEAN normal |
| ok | gagal | CLEAN awal dipertahankan; penanda dirty tidak dibuat ulang |
| gagal | ok | snapshot akhir menutupinya |
| gagal | gagal | tidak ada CLEAN tepercaya; start berikutnya merotasi epoch |

`<hex(name)>.*.tmp` usang yang ditinggalkan crash disapu saat boot berikutnya di bawah kunci status. SIGKILL arbitrer tidak dicakup janji apa pun: kill saat snapshot paling banyak menyisakan file sementara dan penanda dirty, dan start berikutnya dingin. Hanya titik commit dan waktu kegagalan yang diuji yang fail-closed.

`nginx -t` dan `nginx -T` tidak pernah membuat watchdog, mendaftarkan handler atfork, atau menulis status persisten. Reload mempertahankan status namespace di memori bersama, master mempertahankan deskriptornya, worker dan pembantu cache baru menutup lagi deskriptor warisannya, dan pada run yang memiliki watchdog (master foreground atau mode proses tunggal) siklus terbaru dipublikasikan kepadanya. Demosi saat runtime, misalnya watchdog yang tidak dapat dimulai ulang setelah fork, mencabut pemulihan untuk sisa run: ia menurunkan namespace, atau mematikan cache-nya bila catatan lineage tidak dapat dicabut, dan pada kedua kasus tidak ada lagi snapshot awal maupun akhir yang ditulis untuknya.

Satu pengecualian sempit dari "persistensi tidak pernah menghentikan nginx": master memblokir semua sinyal hanya di sekitar pembuatan thread watchdog dan selalu memulihkan mask sebelumnya. Bila mask tetap tidak dapat dipulihkan setelah satu percobaan ulang terbatas, proses mencatat `[emerg]` dan keluar dengan status 2, karena nginx proses tunggal yang terus berjalan dengan TERM/HUP terblokir tidak akan pernah bisa dihentikan atau di-reload lagi. Ini adalah status kontrol proses yang tidak dapat dipulihkan, bukan kebijakan kegagalan persistensi; watchdog yang biasanya tidak tersedia tetap menurunkan dan tetap melayani.

<a id="mutation-commits-and-snapshots"></a>

### Commit mutasi dan snapshot

Satu invalidasi generasi adalah urutan awet, bukan satu penyimpanan tunggal: dimulai di bawah kunci namespace, menaikkan serial, menerapkan perubahan aturan (aturan exact atau prefiks, atau reset seluruh namespace), menerbitkan generasi yang membuat aturan terlihat oleh pencarian, lalu commit. Status bersama mencatat bukti commit — `committed_serial`, `mutation_in_progress`, `poisoned`, terlihat di [respons status](DIRECTIVES.id.md#cache_purge_queue_status) — dan setiap snapshot memeriksanya sebelum menerbitkan: selama mutasi belum selesai, tidak ada snapshot yang boleh terbit bersih. Percobaan awal hanya menolak; percobaan akhir menolak dan mengunci `poisoned`, karena worker sudah tidak ada dan bukti yang belum selesai berarti pemutasi mati. Worker yang dibunuh di antara langkah awet karena itu meninggalkan bukti yang menahan penanda dirty di tempatnya, dan start berikutnya merotasi epoch alih-alih pernah mencabut entri yang diinvalidasi.

Langkah-langkahnya mengambil kembali kunci namespace di antara mereka, sehingga worker yang dibunuh di tengah mutasi melepas kunci alih-alih membuat namespace macet. Satu keadaan macet sengaja berada di luar cakupan: mutex zona bersama nginx tidak robust, sehingga proses yang dibunuh saat memegang mutex penerimaan atau mutex namespace membiarkan mutex itu terkunci sampai restart penuh. Status itu tidak dipulihkan dan tidak diklaim dipulihkan; penanda dirty tetap membuat boot berikutnya gagal secara fail-closed.

<a id="trust-model"></a>

### Model kepercayaan

- **Hak istimewa nyata, bukan label.** Kepercayaan diputuskan dari UID efektif master dan pengguna worker pada konfigurasi inti. Master bukan root tidak dapat berganti pengguna, sehingga worker-nya selalu berbagi UID-nya; master root dengan `user root` juga. Master dan worker dengan UID sama tidak punya domain kepercayaan terpisah, dan tidak ada opt-in: run seperti itu tidak pernah memulihkan atau menerbitkan snapshot. Run itu berjalan tanpa persistensi (epoch baru di memori, invalidasi tetap di memori, tidak ada status yang dapat dipulihkan yang ditulis) hanya selama catatan lineage dapat dicabut, yaitu selama induk direktori status dimiliki master dan tidak dapat ditulis oleh grup maupun pihak lain. Selain itu cache dimatikan dan permintaan diteruskan, dengan alasan yang tetap ditampilkan sebagai `same-uid` dan `persistence: "disabled"`. Worker biasa yang sepenuhnya terkompromi tidak mendapat kanal ke master root: ia tidak memegang deskriptor ke direktori status setelah `init_process`, tidak dapat membuka kunci yang tidak lagi dipegangnya, dan tidak dapat menjaga kunci tetap hidup setelah master keluar.
- **Jalur terlindungi.** Direktori status, induknya (yang menyimpan catatan lineage), direktori kontrol `/var/lib/ngx-cache-purge` dan induknya, serta setiap leluhur relevan harus tetap tidak dapat ditulis penyerang selama masa hidup cache. Kode menolak jalur yang saat ini tidak tepercaya; kode tidak, dan tidak dapat, mendeteksi rollback lengkap yang dilakukan di luar batas yang diasumsikan. Setelah pelanggaran seperti itu operator harus mereset status atau memakai jalur baru (lihat [panduan migrasi](MIGRATION.id.md#resetting-and-recovering-namespace-state)); memperbaiki izin saja bukan prosedur pemulihan, dan jangkar kepercayaan yang tidak dapat di-rollback berada di luar cakupan.
- **Integritas lineage, bukan autentikasi.** Catatan lineage mengikat snapshot lengkap dengan rantai SHA-1 buffer tunggal. Catatan itu mendeteksi isi yang diganti atau di-rollback dari dalam direktori status; catatan itu bukan autentikasi terhadap penulis satu-UID yang jahat, yang sejak awal tidak pernah mendapat namespace yang dapat dipulihkan.
- **Yang tidak dilindungi batas ini: aturannya sendiri.** Aturan, epoch, dan penghitung generation berada di memori bersama yang bisa ditulis oleh setiap worker. Shutdown bersih mempertahankan aturan itu apa adanya di status persisten, dan master tidak bisa membedakan PURGE yang sah dari perubahan yang dibuat worker yang terkompromi. Reset status setelah worker terkompromi (lihat [panduan migrasi](MIGRATION.id.md#resetting-and-recovering-namespace-state)); jika tidak, restart berikutnya memulihkan aturan yang diubah sebagai status tepercaya.
- **Kunci OFD Linux.** Master mengambil kunci open-file-description eksklusif pada `<state-directory>/.lock` dan memegang deskriptor direktori status dan kunci sepanjang run; worker, manajer cache, dan pemuat cache hanya menutup deskriptor warisan. OFD hanya mencakup penguncian dan masa hidup open-file-description serta tidak memberi jaminan platform yang lebih luas. Tidak ada fallback kunci proses lama dan tidak ada proses kunci terpisah: tanpa backend deskriptor bertambat atau backend OFD, namespace berjalan tanpa persistensi. Master hidup kedua (upgrade biner, kontainer kedua) mematikan cache namespace selama sisa hidup master itu alih-alih mempertaruhkan dua penulis. Tidak ada yang mengaktifkannya kembali saat runtime, bahkan setelah master pertama berhenti dan melepas kunci; hanya master yang start setelah master sebelumnya berhenti yang memulihkan seperti biasa (lihat [panduan migrasi](MIGRATION.id.md#binary-upgrade)).
- **Deskriptor yang tertahan.** Worker yang entah bagaimana menyimpan salinan deskriptor kunci warisan sebelum `init_process` berjalan bisa membuat kunci tetap hidup setelah master berhenti. Kunci tetap dipegang sampai proses itu hilang; master yang start sementara itu mendapatinya dipegang dan berjalan dengan cache dimatikan (`lock-contention`) sepanjang hidupnya, sehingga restart penuh tetap diperlukan. Jendela ini terjadi sebelum permintaan apa pun diproses, dan cgroup kontainer membereskan proses yang tersisa; deployment di host menerima ini sebagai risiko residual.
- **Cakupan platform.** Persistensi diimplementasikan untuk Linux dengan backend relatif deskriptor dan kunci OFD. Di platform POSIX lain namespace berjalan tanpa persistensi. Di Windows pemeriksaan awal kepercayaan, langkah kunci, pemeriksaan lineage dan lease, serta pemulihan tidak dikompilasi, dan Windows berada di luar kontrak persistensi yang didukung. Sebagaimana dibangun, namespace Windows karena itu naik sebagai aktif dan entri statusnya tidak menampilkan bidang `persistence`, tetapi tidak ada yang pernah dipulihkan, sementara snapshot tetap ditulis saat shutdown. Ini menggambarkan hasil build, bukan perilaku yang didukung.
- **Pengecualian.** Status bersama antar versi modul yang berbeda dan sistem file jaringan berada di luar jaminan tepercaya; reload yang bertemu tata letak status bersama lain atau snapshot versi format lain ditolak alih-alih ditafsirkan.

<a id="origin-load"></a>

### Beban origin

- Mulai dingin, karena alasan apa pun (start pertama, shutdown tidak bersih, snapshot gagal atau tidak tepercaya, run degraded), mengubah epoch: setiap file cache namespace yang ada menjadi tidak terjangkau dan setiap permintaan adalah MISS di origin sampai cache hangat kembali. Jadwalkan restart demikian dan perkirakan lalu lintas origin sebanding ukuran namespace.
- Namespace yang dimatikan meneruskan setiap permintaan ke origin sampai nginx di-restart; modul tidak pernah berbalik saat runtime, sehingga lingkungan yang flapping tidak dapat menghidupmatikan cache.
- Pemulihan hangat mempertahankan epoch dan aturan, tetapi pemuat cache asli tetap harus membangun ulang indeks memori bersamanya sendiri dari disk sebelum HIT berlanjut. Modul tidak mengubah atau mengukur proses itu; tidak ada pengukuran HIT/MISS atau amplifikasi origin saat restart untuk implementasi ini.
- Kegagalan persistensi saat shutdown dapat menunda snapshot awal sampai sekitar lima detik sebelum snapshot akhir berjalan. Beri ruang pada timeout penghentian; kill yang datang sebelum ada snapshot yang selesai membuat start berikutnya dingin.

<a id="reading-cache-files"></a>

### Membaca berkas cache dalam mode generasi

Penjelajah cache, pemuat awal, atau laporan penggunaan tidak dapat menyimpulkan validitas generasi hanya dari berkas: berkas usang dapat tetap ada setelah invalidasi, bahkan tanpa pengganti. Baris `KEY:` berkas generasi adalah `p4:<namespace>:<epoch>:<generation>:<logical key>`. [Endpoint status](DIRECTIVES.id.md#cache_purge_queue_status) menyediakan status namespace. Generasi aktif suatu kunci adalah `baseline`, kecuali aturan exact atau prefiks menaikkannya; aturan tersebut tidak disertakan dalam respons.

| Status namespace berkas | Kesimpulan |
|---|---|
| Namespace tidak ada dalam daftar | `unknown` |
| Epoch berkas berbeda dari `epoch` | `stale` |
| Epoch cocok; generasi berkas lebih kecil dari `baseline` | `stale` |
| Epoch cocok; generasi setidaknya `baseline`; `rules` bernilai `false` | `live` |
| Epoch cocok; generasi setidaknya `baseline`; `rules` bernilai `true` | `unknown` |

Di sini, **live** hanya berarti berkas tidak usang menurut generasi namespace; ini tidak membuktikan kesegaran konten, validitas TTL, atau HIT pada cache NGINX. Dengan `namespaces_complete=false`, entri yang dikembalikan tetap dapat digunakan dan namespace yang tidak disertakan dianggap tidak diketahui.

Berkas dengan generasi lebih tinggi, namespace, epoch, dan kunci logis yang sama membuktikan bahwa berkas bergenerasi lebih rendah sudah usang: generasi aktif tidak pernah menurun dalam satu epoch. Selain itu, pertahankan kesimpulan unknown.

Baca status sebelum dan sesudah pemindaian, cocokkan entri berdasarkan nama namespace. Gunakan kesimpulan berdasarkan status untuk suatu namespace hanya jika namespace ada dalam kedua respons dan `epoch`, `baseline`, serta `serial` tidak berubah. Status yang hilang atau berubah membatalkan kesimpulan untuk namespace tersebut. Bandingkan epoch hanya untuk kesamaan. Pengamatan ini tidak mencegah invalidasi berikutnya.

Antrean pembersihan kosong tidak membuktikan validitas. Permintaan yang dimulai sebelum invalidasi dapat menulis berkas generasi lama setelah pembersihan selesai. Berkas tetap ada sampai pembersihan berikutnya atau pengusiran oleh cache bawaan. Pembersihan juga hanya menargetkan jalur cache pada location PURGE, sedangkan satu namespace dapat dipakai oleh beberapa jalur.

---

<a id="performance-tuning"></a>

## Penyetelan kinerja

`queue_size` membatasi pekerjaan belum selesai, `batch_size` mengelompokkan tugas per worker, `throttle_ms` menjeda kelompok. Ukur latensi, perebutan disk dan usia antrean sebelum/sesudah mengubah. Kapasitas lebih besar tidak menaikkan laju pengosongan.

Preset adalah titik awal, bukan klaim kinerja perangkat keras. Nama kolom menghilangkan prefiks umum `cache_purge_`.

| Beban / anggaran penyimpanan | `queue_size` | `batch_size` | `throttle_ms` |
|---|---:|---:|---:|
| Host atau penyimpanan terbatas | 512 | 5 | 25ms |
| Titik awal umum | 2048 | 20 | 10ms |
| Penyimpanan cepat dengan ruang kapasitas terukur | 8192 | 50 | 5ms |
| Lonjakan singkat dengan pengosongan konservatif | 8192 | 5 | 50ms |

Contoh preset umum:

```nginx
cache_purge_background_queue on;
cache_purge_queue_size        2048;
cache_purge_batch_size        20;
cache_purge_throttle_ms       10ms;
```

Antrean besar menyerap lonjakan, tetapi kedatangan berkelanjutan melebihi penyelesaian tetap memenuhinya. Perkirakan ruang tambahan sebagai `max(0, arrival_rate - completion_rate) * burst_seconds` tugas dengan laju tugas/s setelah deduplikasi. Sisakan ruang bagi variasi durasi dan backlog. Menunggu menambah permintaan/koneksi terbuka; hitung memori dan FD saat penyimpanan jenuh.

<a id="memory-sizing"></a>

### Perhitungan memori

Ukuran zona dihitung dari ukuran struktur native:

```text
Q = cache_purge_queue_size; P = native page size
I = sizeof(ngx_http_cache_purge_queue_item_t)
H = sizeof(ngx_http_cache_purge_queue_t)
A = max(ngx_cacheline_size, 64)
R = align(sizeof(ngx_http_cache_purge_stats_t), A)
S = 2 * (I + 2 * (512 + 1))
M = sum over cache paths of
    2 * (sizeof(ngx_http_cache_purge_path_t) + path_length + 1
         + A + R * NGX_MAX_PROCESSES)
zone_bytes = max(8 * P, align(H + Q * S + M, P))
```

| Komponen | Memori dicadangkan/digunakan |
|---|---|
| Cadangan tugas | `Q * S`, termasuk pembulatan slab dan nama kunci/pool inline |
| Metrik satu jalur | `R * NGX_MAX_PROCESSES` dan alignment; 192 KiB dengan stride 192 byte serta 1024 slot |
| Kontrol antrean | `H`, termasuk kepemilikan proses dan array epoch |
| Cadangan jalur | `M`, termasuk nama, akar rbtree, alignment, array metrik |
| Zona minimum | Delapan halaman native |

Untuk layout LP64 terukur (`I=184`, `H=20576`, record jalur 104 byte, statistik 144), cache line 64 byte, halaman 4 KiB, dan satu jalur 20 byte:

| Kapasitas | Byte zona | MiB zona |
|---:|---:|---:|
| 512 | 1654784 | 1.58 |
| 2048 | 5373952 | 5.12 |
| 8192 | 20242432 | 19.30 |

Memori aktual tugas adalah `I + index_bytes + 1 + pool_name_bytes` sebelum pembulatan slab. Indeks tertanam berisi tag tindakan satu byte dan kunci lama atau nama namespace generasi. `purge_all` lama hanya menyimpan tag. Kapasitas membatasi alokasi tertunda/aktif bersama. Ukuran native, cache line, `NGX_MAX_PROCESSES` dan jalur menentukan hasil; Windows/32-bit berbeda. Perlindungan reload memakai SHM tambahan. Alokasi dapat gagal sebelum batas tugas.

Memori proses terpisah. Tiap penelusuran aktif memakai buffer kunci tetap, buffer jalur pakai ulang, frame tetap per direktori terbuka. Frame menyimpan panjang prefiks tanpa menyalin leluhur: `O(depth + longest_path)`, tak bergantung jumlah file. Stream direktori punya buffer platform. Permintaan menunggu menyimpan konteks timer/pembersihan kecil tanpa kursor. Stack thread dan pool inti memiliki biaya tersendiri.

Namespace memakai ukuran SHM tersendiri. Pemindai REFRESH memiliki buffer/konteks LP64 tetap 283864 byte (32 entri), frame dan maksimal 32 subrequest dalam pool HTTP. Halaman selesai membebaskan permintaan; kelanjutan memulai yang baru. Penunggu tambahan tidak mengalokasikan array kandidat.

<a id="throughput-and-latency"></a>

### Throughput dan latensi

Untuk worker yang terus sibuk, perkiraan berguna:

```text
B = tasks completed in a batch
T = throttle delay in milliseconds
D = elapsed batch processing time in milliseconds, including slice waits
rate_per_worker ~= 1000 * B / (D + T) tasks/s
```

Mengabaikan `D` memberi batas penjadwalan `1000 * B / T`: bawaan 1000 tugas/s per worker. Bukan laju penghapusan file atau hasil ukur. Sepuluh tugas berjumlah 200 ms dengan jeda 10 ms menghasilkan sekitar 47,6 tugas/s. Worker berbagi penyimpanan; mengalikan jumlah worker bukan jaminan. Worker menganggur dapat membutuhkan `10 * T` ditambah keterlambatan event loop untuk memeriksa tugas baru.

Kecilkan batch atau perpanjang jeda untuk mengurangi kerja antaristirahat. Gunakan pool opsional untuk latensi worker lebih rendah saat I/O. Keduanya tidak membatasi syscall atau membagi tugas thread menjadi batch.

---

<a id="monitoring-and-debugging"></a>

## Pemantauan dan debugging

[Endpoint status](DIRECTIVES.id.md#cache_purge_queue_status) menunjukkan tugas tertunda/aktif, penunggu, duplikat, penghapusan, HIT/MISS. `202 Accepted` mengonfirmasi penerimaan/penggabungan, bukan penghapusan atau invalidasi logis seketika. Pantau latensi bersama usia antrean dan perebutan penyimpanan.

Konfigurasikan `cache_purge_traffic_class` dalam konteks `http`. Variabel diperbarui pada fase log, sehingga variabel upstream non-cacheable seperti `$upstream_http_*` dibaca setelah header respons diterima. Rincian tersedia di `responses.by_class`; nilai yang tidak cocok hanya dihitung dalam total. Zona SHM mempertahankan tiga slot kelas pada reload. Reload yang memerlukan nama unik keempat ditolak dan batas ini tidak terdeteksi oleh `nginx -t`. Lihat [cache_purge_traffic_class](DIRECTIVES.id.md#cache_purge_traffic_class).

| Level | Kondisi |
|---|---|
| `warn` | Kunci terlalu panjang, pool dihapus, pengaturan dibatasi |
| `error` | Akses ditolak, lookup/profil REFRESH gagal, percobaan habis; pool inti atau baca Windows gagal |
| `crit` | Buka/stat/hapus atau operasi direktori gagal; baca POSIX inti gagal |
| `alert` | Gagal menutup file; master dan worker UID sama (`same-uid`); penanda epoch yang tidak dapat dibuat awet; tidak ada epoch aman (cache dimatikan); snapshot yang tidak muat di zona bersama; watchdog tidak tersedia |
| `emerg` | Konfigurasi salah, SHM tidak kompatibel, perubahan ukuran atau alokasi metadata reload gagal; mask sinyal yang tidak dapat dipulihkan, diikuti `exit(2)`. Persistensi namespace: penanda dirty yang tidak dapat dibuat, disinkronkan, atau diganti, atau penanda epoch yang tidak dapat dibuat; langkah rollback yang gagal saat membatalkan boot yang dibatalkan; dua namespace yang mengarah ke direktori status yang sama atau memakai inode kunci yang sama; reload yang tidak menemukan status bersama yang dapat dipakai atau menemukan identitas namespace yang berubah |
| `debug` | Konteks tambahan permintaan/penelusuran |

Diagnostik persistensi namespace (semuanya dengan prefiks `ngx_cache_purge: `; pesan tingkat namespace juga menyebut nama namespace):

| Tema pesan | Level | Makna |
|---|---|---|
| `master and worker processes run as the same user` | `alert` | Run tidak persisten selama catatan lineage dapat dicabut, `same-uid`; selain itu alert `no safe cache epoch` menyusul dan cache dimatikan dengan alasan yang sama |
| `cannot create state directory`, `cannot open state path`, `must be owned by the user running the nginx master`, `cannot restrict the state directory` | `warn` | Run tidak persisten, `state-directory`; perbaiki pemilik dan mode lalu restart |
| `no fork-safe open-file-description lock backend`, `cannot open namespace lock`, `namespace lock file is not a regular file` | `warn` | Run tidak persisten, `state-lock` |
| `is locked by another live nginx master` | `warn` | Cache dimatikan, `lock-contention`; master kedua tidak didukung |
| `the parent directory of the state path must be owned by the user running the nginx master` | `warn` | Cache dimatikan, `parent-directory` |
| `cannot precommit a running restore lease` | `alert` | Cache dimatikan, `control-directory` |
| `cannot create a running marker`, `cannot sync the running marker`, `cannot replace` | `emerg` | Penanda dirty tidak dapat dibuat atau dibuat awet; cache namespace dimatikan (`state-directory`) dan alert `no safe cache epoch` menyusul |
| `cannot create a new epoch` | `emerg` | Penanda epoch tidak dapat dibuat (galat I/O); run degraded (`state-directory`) atau, bila catatan lineage tidak dapat dicabut, dimatikan |
| `no safe cache epoch can be established` | `alert` | Cache dimatikan: `no-entropy` bila CSPRNG OS tidak tersedia, selain itu status persisten tidak dapat dipakai (penanda yang tidak dapat dibuat awet, induk atau direktori kontrol yang tidak tepercaya, atau hasil degraded yang catatan lineage-nya tidak dapat dicabut); restart setelah memperbaiki penyebabnya |
| `resolve to the same state directory`, `use the same lock inode` | `emerg` | Dua namespace mengarah ke direktori atau inode kunci yang sama; seluruh boot dibatalkan dengan rollback |
| `has no shared state`, `has no initialized shared state`, `has no active master persistence registry`, `changes state path`, `has shared state version`, `cache purge namespace zone identity changed` | `emerg` | Reload tidak menemukan status bersama yang dapat dipakai atau menemukan identitas namespace yang berubah; restart penuh diperlukan |
| `cannot restore state directory mode during rollback`, `cannot remove new state directory` | `emerg` | Langkah rollback gagal saat membatalkan boot yang dibatalkan; periksa direktori status sebelum restart |
| `refusing to restore the persisted state` | `warn` | Cold start dengan epoch baru; pesan menyebut lease, lineage, atau kontrak format yang gagal dan reset oleh operator |
| `was not shut down cleanly; rotating its epoch` | `warn` | Penanda dirty ditemukan; cold start |
| `running non-persistent for this run` | `warn` | Mode degraded dengan alasannya; invalidasi tetap bekerja di memori, tetapi tidak ada lagi snapshot awal maupun akhir yang ditulis untuk namespace dan start berikutnya dingin |
| `is draining for a shutdown snapshot; the invalidation is rejected`, `nginx is shutting down; the purge request is rejected` | `warn` | PURGE/REFRESH terlambat saat shutdown ditolak |
| `refusing to publish a clean snapshot because a generation mutation is unfinished` | `error` | Penanda dirty dipertahankan; start berikutnya merotasi |
| `the early shutdown snapshot attempt budget is exhausted` | `warn` | Snapshot akhir mencoba sekali lagi |
| `cannot restore the master signal mask ... exits now` | `emerg` | Proses keluar dengan status 2; perbaiki lingkungan yang membuat `pthread_sigmask` gagal |
| `runs with its cache disabled; the purge request is refused` | `warn` | PURGE/REFRESH dijawab `500 cache_unavailable` |

Diagnostik memakai fungsi logging NGINX native dan prefiks `ngx_cache_purge: `. NGINX menambahkan level, waktu, ID proses/thread, teks errno dan konteks permintaan/konfigurasi. Pesan file menyebut operasi gagal sebenarnya dan jalur dalam kutipan; namespace/REFRESH menyebut objek serta alasan penolakan. Gunakan parser error log NGINX standar dan filter prefiks.

Debug menggunakan `NGX_LOG_DEBUG_HTTP` serta memerlukan build `--with-debug` dan `error_log /var/log/nginx/error.log debug;`.

Tekanan antrean tampil sebagai metrik tunggu, bukan peringatan per percobaan. File yang telah hilang adalah race wajar tanpa diagnostik modul. Pesan helper inti — parser, allocator, I/O dan pool — mempertahankan format inti; periksa log lengkap untuk diagnosis.

```bash
tail -f /var/log/nginx/error.log | grep 'ngx_cache_purge:'
```

Lihat [pemeriksaan log](../../t/TESTING.md#logging-contracts) untuk diagnostik yang diuji.

---

<a id="troubleshooting"></a>

## Pemecahan masalah

| Gejala | Pemeriksaan/penyesuaian |
|---|---|
| Latensi worker saat penelusuran besar | Aktifkan antrean dan pool opsional untuk I/O. Tepat/Vary serta latar mati tetap sinkron. |
| Penunggu penerimaan bertambah | Periksa laju masuk, usia, pool, disk. Kapasitas ekstra menyerap lonjakan; perubahan ukuran perlu restart. |
| iowait tinggi | Kecilkan `cache_purge_batch_size`, besarkan `cache_purge_throttle_ms`, batasi purge masuk. |
| Antrean lambat habis | Ukur durasi dan perebutan sebelum memperbesar batch/memperpendek jeda. |
| Klien mengharapkan kode lama `412`/`404` | Hapus `cache_purge_legacy_status`; tangani `200` dengan `Cache-Purge-Code: no_match`. |
| Varian Vary tertinggal | Aktifkan `cache_purge_vary_aware`; periksa hasil utama dan batas 511 byte. |
| Pekerjaan diterima tampak belum selesai | Periksa tugas aktif, pemulihan, error file. `202` bukan bukti selesai; dugaan SHM rusak memerlukan restart. |
| Status menampilkan `persistence: "degraded"`, `degraded_reason: "same-uid"` | Master dan worker-nya berbagi satu UID. Jalankan worker sebagai pengguna berbeda (`user ...;` di bawah master root) lalu restart; reload tidak mengevaluasi ulang. Sampai saat itu invalidasi bekerja di memori dan setiap restart dingin. Mode degraded ini hanya ada selama induk direktori status merupakan milik pribadi master; dengan alasan yang sama dan `persistence: "disabled"`, catatan lineage tidak dapat dicabut dan cache justru mati. |
| `degraded_reason: "state-directory"` | Periksa bahwa direktori status ada, merupakan direktori, dimiliki pengguna master, dan tidak dapat ditulis oleh grup maupun pihak lain (`chown`, `chmod 0700`), lalu restart. |
| `degraded_reason: "state-lock"` | Platform tidak punya backend kunci OFD, atau `.lock` bukan file biasa milik master dengan satu link dan mode `0600`. Persistensi membutuhkan Linux. |
| `degraded_reason: "watchdog"` | Watchdog shutdown tidak dapat dibuat atau dimulai ulang, sehingga namespace didemosikan untuk run ini. Tidak ada lagi snapshot awal maupun akhir yang ditulis untuknya: catatan lineage diracuni, start berikutnya dingin, dan invalidasi tetap bekerja di memori. Periksa `alert` sebelumnya untuk galat `pthread_create`, `pthread_atfork`, atau mask sinyal. |
| `persistence: "disabled"`, setiap permintaan MISS di origin | Baca `degraded_reason`: `no-entropy` (keacakan OS), `lock-contention` (master hidup kedua), `parent-directory` (perbaiki induk direktori status), `control-directory` (perbaiki `/var/lib/ngx-cache-purge` dan induknya), `state-directory` (penanda tidak dapat dibuat awet), atau `same-uid` dan `watchdog`: run seharusnya degraded, tetapi catatan lineage tidak dapat dicabut karena induk direktori status bukan milik pribadi master atau catatan tidak dapat ditulis, sehingga cache justru dimatikan. Perbaiki penyebabnya dan induk direktori itu lalu restart; tidak ada yang mengaktifkan kembali caching saat runtime. |
| Semuanya MISS setelah restart | Diharapkan setelah cold start: shutdown tidak bersih, snapshot gagal atau tidak tepercaya, atau run degraded sebelumnya merotasi epoch. Periksa log untuk `was not shut down cleanly` atau `refusing to restore`, dan respons status untuk mode degraded. |
| `committed_serial` tertinggal dari `serial` atau `mutation_in_progress: true` di respons status | Pada namespace aktif (tanpa bidang `persistence`) mutasi sedang berjalan; ketiga bidang itu hilang setelah commit. Bila menetap, worker mati di antara langkah mutasi: setiap snapshot menolak terbit bersih dan start berikutnya merotasi epoch. Entri `degraded` atau `disabled` selalu membawa ketiga bidang itu, bahkan pada nilai sehat ini: keberadaannya semata tidak berarti apa pun di sana; hanya `committed_serial` di bawah `serial` atau `mutation_in_progress: true` yang berarti. |
| Shutdown akhir mencatat `refusing to publish a clean snapshot because a generation mutation is unfinished` | Penanda dirty dipertahankan dan start berikutnya merotasi epoch; tidak perlu tindakan selain beban origin dari cold start. `poisoned` hanya dikunci oleh snapshot akhir itu, saat worker sudah pergi, sehingga respons status normalnya tidak dapat menampilkan `poisoned: true`; jangan mencarinya di sana. |
| PURGE atau REFRESH tidak mendapat respons saat shutdown | Diharapkan: setelah snapshot awal dimulai, invalidasi ditolak dan dicatat. Coba lagi setelah restart. |
| PURGE atau REFRESH mengembalikan `500 cache_unavailable` | Cache namespace dimatikan; lihat baris `persistence: "disabled"`. |

---

<a id="temporary-directories"></a>

## Direktori sementara

Penelusuran melewati direktori temporer terkonfigurasi di bawah akar dengan membandingkan komponen jalur lengkap. Nama seperti `proxy_temp` tidak dicadangkan bila bukan jalur temporer terkonfigurasi. Hanya file biasa bernama tepat 32 karakter hex menjadi kandidat. File temporer penulisan bernama numerik/berakhiran dilewati, termasuk `use_temp_path=off`.

Setiap penelusuran memvalidasi versi header native, offset, penanda `KEY: ` lengkap, CRC32 dan hash nama kunci/varian dengan batas tetap 8192 byte. File salah format, terpotong, versi asing atau tidak cocok dilewati bahkan purge-all. Panjang ETag/Vary tepat maksimum inti diterima. Validasi format tidak mengautentikasi file berbahaya.

Akar boleh berupa symlink atau junction Windows; symlink/reparse point turunan dilewati. POSIX dengan deteksi lengkap fitur relatif-deskriptor memakai `ngx_openat_file`/`ngx_file_at_info` inti dengan no-follow untuk anak, lalu menghapus relatif terhadap induk terbuka. Ini mencegah pengalihan oleh symlink anak yang diganti, bukan sandbox terhadap pemindahan direktori yang sudah terbuka. Windows/Unix lama memakai jalur penuh dan pemeriksaan link sehingga race penggantian tetap ada. Lookup/penghapusan tepat lama juga memakai jalur penuh. Jaga akar privat tanpa penulis tak tepercaya.

Gunakan penulisan jalur kanonis konsisten. Perbandingan tidak menyelesaikan alias symlink, mount, atau Unicode. Tugas menyimpan perlindungan; duplikat baru memperbarui tugas tertunda atau pengulangan berikutnya. Putaran aktif mempertahankan set lama, bukan gabungan seluruh generasi worker hidup. Jangan alihfungsikan jalur saat tugas terkait masih tertunda/aktif.

---

<a id="testing"></a>

## Pengujian

[Peta cakupan](../TEST_COVERAGE.md) (bahasa Inggris) membedakan kasus yang diuji dan kekurangan yang tersisa.

Build dan jalankan seluruh suite dalam Docker:

```sh
make test-all
NGINX_VERSION=1.31.10 make test-all
```

Dari `t/`, layanan Compose yang ada tetap tersedia:

```sh
docker-compose -f docker-compose.test.yml build nginx-test
docker-compose -f docker-compose.test.yml run --rm nginx-test

docker-compose -f docker-compose.test.yml run --rm test-basic
docker-compose -f docker-compose.test.yml run --rm test-queue
docker-compose -f docker-compose.test.yml run --rm test-config
docker-compose -f docker-compose.test.yml run --rm test-memory
docker-compose -f docker-compose.test.yml run --rm test-performance
docker-compose -f docker-compose.test.yml run --rm test-native
docker-compose -f docker-compose.test.yml run --rm test-runtime
```

Dengan plugin Compose, ganti `docker-compose` menjadi `docker compose`; Makefile mendeteksi keduanya. `nginx-test` dan `make test-all` menjalankan ketujuh `t/*.t` melalui `prove` yang sama dengan CI. Image integrasi mencakup pemeriksaan helper/layout native dan runtime pool. Build ketat tanpa thread menguji runtime inkremental. Setiap tes gagal menggagalkan perintah.

Lihat [`t/TESTING.md`](../../t/TESTING.md) untuk build ketat, sanitizer, Valgrind, platform dan laporan. Seluruh job GitHub didefinisikan di `build-test-release.yml`.

<a id="security"></a>

## Keamanan

- Batasi endpoint PURGE dengan direktif `allow` / `deny` atau lapisan autentikasi upstream. Jangan pernah mengeksposnya secara publik.
- Atur `cache_purge_queue_size` sesuai lalu lintas untuk membatasi penggunaan memori bersama saat terjadi lonjakan permintaan.
- Pertimbangkan memasangkan location purge dengan `limit_req` agar permintaan PURGE dibatasi terpisah dari lalu lintas normal.
- Mode generasi: direktori status harus dimiliki pengguna yang menjalankan master nginx dan tidak boleh dapat ditulis oleh grupnya maupun pihak lain, dan persistensi membutuhkan pengguna master dan worker yang berbeda di Linux. Pelanggaran, penyebaran satu UID, master hidup kedua, atau CSPRNG OS yang hilang menurunkan atau mematikan namespace dengan status dan log yang terlihat alih-alih menghentikan nginx; lihat [model kepercayaan](#trust-model) dan [tabel penyebab](DIRECTIVES.id.md#namespace-degraded-and-disabled-modes). Jaga jalur kontrol, jalur status, dan setiap leluhur tidak dapat ditulis penyerang selama masa hidup cache, dan [reset status](MIGRATION.id.md#resetting-and-recovering-namespace-state) setelah pelanggaran apa pun: modul menolak jalur yang saat ini tidak tepercaya tetapi tidak dapat mendeteksi rollback historis.
- Mode generasi: setiap selector PURGE yang berbeda dapat menambahkan aturan, dan panjang selector dapat mencapai 8096 byte. Kehabisan `cache_purge_namespace` akan mereset namespace, menginvalidasi seluruh entrinya, dan mengembalikan `507`. Batasi pihak yang dapat mengirim PURGE dan REFRESH, serta buat alarm bila penghitung `full` pada respons status meningkat.

