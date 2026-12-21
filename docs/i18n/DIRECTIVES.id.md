[ngx_cache_purge](README.id.md)

<a id="directives"></a>

# Direktif

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**Bentuk inline** (`from …`) menangkap metode HTTP pada location proxy dan menghapus entri. `on` adalah singkatan `PURGE`, `off` menonaktifkan. Batasi dengan CIDR atau izinkan semua lewat `from all`. `purge_all` sebelum `from` mengosongkan zona tanpa bergantung URI.

**Location terpisah** (zona dan kunci) hanya boleh pada location purge, biasanya regex penangkap kunci. Mencari zona berdasarkan nama dan menghapus menurut ekspresi terkompilasi. Tidak kompatibel dengan `proxy_cache` dan `proxy_pass` di location yang sama.

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Setara `proxy_cache_purge` untuk zona `fastcgi_cache` / `fastcgi_cache_path`.

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Setara `proxy_cache_purge` untuk zona `scgi_cache` / `scgi_cache_path`.

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

Setara `proxy_cache_purge` untuk zona `uwsgi_cache` / `uwsgi_cache_path`.

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

Memilih format isi respons PURGE yang berhasil; default-nya JSON. `Cache-Purge-Code` sesuai dengan kode hasil dalam isi respons. Respons modul menyertakan `Cache-Control: no-store`; kesalahan memakai `application/problem+json` sesuai RFC 9457. Kunci teks di-escape sesuai format, sedangkan kunci biner memakai Base64 dengan penanda pengodean.

`none` meniadakan isi PURGE: keberhasilan yang selesai menghasilkan `204`, pekerjaan latar belakang yang diterima tetap `202`, dan kesalahan tetap 4xx/5xx. Endpoint status dan REFRESH tetap memakai JSON terstruktur. Kode, kolom, dan batasannya dijelaskan dalam [kontrak HTTP](../HTTP_RESPONSES.md).

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

Mengaktifkan pemrosesan tertunda wildcard dan `purge_all`. Mengembalikan `202 Accepted` setelah masuk antrean atau bergabung dengan tugas identik tertunda/aktif. Kunci tepat tidak berubah.

Mengontrol perilaku wildcard/seluruh cache lama. Ikatan `cache_purge_key` selalu memakai penghapusan fisik tertunda dan respons logis `200`, meskipun opsi ini mati.

Kapasitas atau alokasi gagal membuat permintaan tetap terbuka sampai diterima, tanpa penelusuran selama menunggu. Duplikat tugas yang ada dapat diterima saat penuh. Gagal mengalokasikan status tunggu kecil menghasilkan `500`. Pembersihan koneksi membatalkan timer dan melepas indikator tunggu.

Untuk opsi ini dan `cache_purge_vary_aware`, nilai deklarasi terakhir berlaku. Nilai tidak valid ditolak. `cache_purge_legacy_status` sudah usang dan diabaikan. Thread dan siklus hidup: [model eksekusi](../ARCHITECTURE.md#execution-model).

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

Maksimum tugas belum selesai seluruh jalur. Tertunda dan ditugaskan sama-sama memakai kapasitas. Duplikat memakai satu alokasi; pengulangan mempertahankan alokasi dan jatah. Tugas berbeda menunggu slot kosong.

Zona bersama dibuat saat latar atau endpoint status dikonfigurasi. Perubahan kapasitas memerlukan restart meski ukuran pembulatan sama. Reload menolak perubahan demi mempertahankan tugas. Menambah akar cache dapat memerlukan memori dan restart; tuntaskan dahulu tugas tertunda/aktif yang wajib selesai.

Deklarasi namespace juga membuat antrean tugas.

Ukuran zona mencakup tugas, metadata jalur dan metrik worker yang selaras. Bergantung build/jumlah jalur; lihat [perhitungan memori](../OPERATIONS.md#memory-sizing).

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

Memilih eksekutor tugas latar yang diterima dengan pewarisan biasa. Contoh:

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX memvalidasi pool dan mengirim penyelesaian melalui event tugas native, tanpa menyalin struktur privat atau antrean penyelesaian. Dengan thread, pool khusus wajib ada. Tanpa thread/di Windows, direktif diterima dengan langkah event loop terbatas. Pool penuh menunda, tidak memindahkan I/O kembali ke event loop. Pool khusus menambah stack thread dan pergantian konteks.

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

Jumlah tugas maksimal per worker antara jeda. Kemajuan dipertahankan antara langkah dan penyelesaian thread. Antrean kosong mengakhiri batch. Nilai di atas 64 dibatasi dengan peringatan; nol ditolak.

Mengatur tugas, bukan file atau durasi callback. Nilai kecil menambah jeda antartugas tanpa memutus penelusuran thread aktif. Setel bersama `cache_purge_throttle_ms` untuk beban disk.

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

Jeda antarbatch. Menerima `10ms`, `500ms`, `1s`, dan gabungan bertanda kutip seperti `"2s 500ms"`. Bilangan tanpa unit berarti milidetik: `10` sama dengan `10ms`. Tanpa unit menghasilkan peringatan; unit eksplisit menghindarinya.

Worker menganggur memeriksa setelah sepuluh kali interval. Langkah belum selesai dan mutex sibuk memakai timer 1 ms. Ini interval penjadwalan minimum, bukan tenggat. Nol dan nilai di luar rentang aman platform ditolak.

Penerimaan, tekanan pool dan percobaan pembersihan tertunda memakai polling 10 ms.

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

Menyediakan snapshot JSON GET/HEAD dengan `Cache-Control: no-store`. Jalur harus menunjuk akar cache terkonfigurasi; jalur tak dikenal menggagalkan pemuatan konfigurasi walau latar mati. Batasi akses:

```nginx
location = /cache_purge_queue_status {
    allow 127.0.0.1;
    deny  all;
    cache_purge_queue_status /var/cache/nginx;
}
```

```json
{
  "code": "status",
  "queue": { "size": 0, "running": 0, "max_size": 1024, "wait_time": 0, "full": false },
  "cache": {
    "pending": { "total": 0, "full": 0 },
    "active": 0,
    "requests": { "overflow": 0, "deduplicated": 0, "waiting": 0 },
    "files": { "deleted": 0, "errors": 0, "bytes": 0 },
    "logical": { "invalidations": 0 },
    "cleanup": { "scan_errors": 0, "retries": 0, "exhausted": 0 },
    "responses": { "hit": 0, "miss": 0, "hit_ratio": 0.000000 }
  }
}
```

`queue` menjelaskan antrean bersama semua jalur:

| Kolom | Tipe / unit | Arti |
|---|---|---|
| `size` | Integer / tugas | Menunggu worker |
| `running` | Integer / tugas | Ditugaskan, termasuk menunggu pool |
| `max_size` | Integer / tugas | Kapasitas gabungan tertunda dan ditugaskan |
| `wait_time` | Integer / milidetik | Usia tunggu tertua; nol jika kosong |
| `full` | Boolean | Sampel jumlah tertunda dan ditugaskan mencapai kapasitas |

`cache` menjelaskan akar yang dipilih location:

| Kolom | Tipe / unit | Arti |
|---|---|---|
| `pending.total` | Integer / tugas | Tugas tertunda cache ini |
| `pending.full` | Integer / tugas | `purge_all` tertunda, termasuk dalam `pending.total` |
| `active` | Integer / tugas | Ditugaskan hingga pencatatan penyelesaian selesai |
| `requests.overflow` | Integer / permintaan | Masuk penantian penerimaan, termasuk tekanan lock/alokasi |
| `requests.deduplicated` | Integer / permintaan | Digabung dengan pekerjaan tertunda/aktif |
| `requests.waiting` | Integer / permintaan | Penunggu penerimaan saat ini untuk cache ini |
| `files.deleted` | Integer / file | Penghapusan latar berhasil yang dilaporkan setelah putaran |
| `files.errors` | Integer / kesalahan | Penghapusan gagal selain file yang sudah hilang |
| `files.bytes` | Integer / byte | Perkiraan ukuran logis file terhapus |
| `responses.hit`, `responses.miss` | Integer / permintaan utama | Keputusan HIT/MISS inti yang diamati pada fase log |
| `responses.hit_ratio` | Angka / 0..1 | HIT / (HIT + MISS), atau nol tanpa pengamatan |
| `responses.by_class.<name>.hit`, `.miss` | Integer / permintaan utama | Keputusan HIT/MISS untuk permintaan kelas `<name>`; bagian dari total |
| `responses.by_class.<name>.hit_ratio` | Angka / 0..1 | HIT / (HIT + MISS) kelas tersebut, atau nol tanpa pengamatan |
| `logical.invalidations` | Integer / keputusan | Invalidasi generasi terpublikasi, termasuk duplikat dan REFRESH |
| `cleanup.scan_errors` | Integer / kesalahan | Kesalahan metadata/buka/baca/tutup/alokasi latar |
| `cleanup.retries` | Integer / putaran | Putaran tambahan karena pembersihan gagal |
| `cleanup.exhausted` | Integer / tugas | Tugas dihentikan setelah tiga percobaan ulang gagal |

`namespaces` menampilkan entri `cache_purge_namespace` yang dikonfigurasi, terlepas dari cache yang dipilih location ini: semua jalur cache yang memakai namespace berbagi status generasinya. Setiap entri disalin dengan kunci namespace tersebut dipegang. Entri diambil secara terpisah; daftar ini bukan snapshot global.

| Kolom | Tipe / satuan | Makna |
|---|---|---|
| `name` | String | Nama namespace dalam prefiks kunci cache `p4:<name>:` |
| `epoch` | String / 10 digit | Epoch status namespace yang berjalan; dipertahankan setelah restart bersih dan tepercaya, dirotasi jika tidak |
| `baseline` | String / 16 digit heksadesimal huruf kecil | Generasi kunci yang tidak dinaikkan oleh aturan; invalidasi seluruh namespace menetapkannya ke `serial` |
| `serial` | String / 16 digit heksadesimal huruf kecil | Nomor urut mulai dari 1, bertambah pada setiap invalidasi yang dipublikasikan dalam epoch ini |
| `committed_serial` | String / 16 digit heksadesimal huruf kecil | Pada namespace aktif hanya muncul selama bukti "berisik", pada entri degraded atau disabled selalu muncul (lihat bawah): nomor urut invalidasi terakhir yang di-commit penuh; snapshot menolak terbit bersih selama nilai ini tertinggal dari `serial` atau ada mutasi yang sedang berjalan, sehingga mutasi yang terputus tidak pernah berada di balik lease bersih |
| `mutation_in_progress` | Boolean | Pada namespace aktif hanya muncul selama bukti "berisik", pada entri degraded atau disabled selalu muncul (lihat bawah): `true` selama satu invalidasi berada di antara langkah-langkah mutasi awetnya; namespace tetap melayani, tetapi tidak ada snapshot yang boleh terbit bersih sampai mutasi di-commit |
| `poisoned` | Boolean | Pada namespace aktif hanya muncul selama bukti "berisik", pada entri degraded atau disabled selalu muncul (lihat bawah): `true` begitu snapshot shutdown akhir mengamati mutasi yang belum selesai (pemutasi yang mati): setiap snapshot pada run ini menolak terbit bersih dan start berikutnya merotasi alih-alih memulihkan |
| `full` | Bilangan bulat / kejadian | Kegagalan alokasi aturan yang mereset namespace ini; bukan nol berarti `cache_purge_namespace` habis |
| `rules` | Boolean | `true` selama ada invalidasi exact atau prefiks yang aktif, sampai invalidasi seluruh namespace berikutnya (tekanan memori bersama juga dapat memperluas invalidasi ke seluruh namespace) |
| `persistence` | String | Hanya muncul bila run tidak sepenuhnya persisten: `degraded` berjalan tanpa persistensi (epoch di memori), `disabled` berjalan dengan cache dimatikan dan meneruskan setiap permintaan ke origin |
| `degraded_reason` | String | Muncul bersama `persistence`: `same-uid` (master dan worker berbagi satu UID; tidak persisten hanya selama catatan lineage dapat dicabut, selain itu cache dimatikan), `state-directory` (direktori status, penanda dirty atau penanda epoch tidak dapat dibuat, diverifikasi, atau dibuktikan awet), `state-lock` (tidak ada backend kunci OFD, atau file kunci bukan file biasa tepercaya), `lock-contention` (master hidup lain memegang kunci; cache dimatikan), `snapshot-io` (alokasi memori gagal saat snapshot yang telah lolos pemeriksaan lease dan lineage diurai ke memori), `no-entropy` (CSPRNG sistem operasi tidak tersedia; cache dimatikan), `watchdog` (watchdog shutdown tidak dapat dibuat atau dimulai ulang; tidak ada snapshot yang ditulis pada run ini), `parent-directory` (direktori induk catatan lineage bukan milik pribadi master; cache dimatikan), `control-directory` (lease pemulihan yang berjalan tidak dapat diterbitkan di direktori kontrol; cache dimatikan). Lihat [mode degraded dan disabled](#namespace-degraded-and-disabled-modes) |

Tiga bidang bukti mutasi hanya dihilangkan oleh namespace aktif selama hanya akan mengulang nilai baku yang sehat (namespace yang di-commit penuh); bidang ini muncul begitu salah satunya `true`, ada mutasi yang sedang berjalan, atau `committed_serial` tertinggal dari `serial`. Setiap entri `degraded` atau `disabled` membawa ketiganya, bersama `persistence` dan `degraded_reason`, bahkan pada nilai sehatnya; keberadaan semata itu tidak berarti apa pun pada entri demikian. `baseline` dan `serial` memiliki lebar tetap yang sama dengan generasi pada kunci cache dan dapat dibandingkan sebagai string. `namespaces_complete` bernilai `false` jika daftar dipotong agar muat dalam respons. Entri yang dikembalikan tetap dapat digunakan; namespace yang tidak ada dianggap tidak diketahui. Lihat [membaca berkas cache dalam mode generasi](OPERATIONS.id.md#reading-cache-files).

`pending.full` menghitung operasi seluruh cache; wildcard dengan kunci `*` adalah jenis berbeda. `active` mencakup penunggu pool, di luar `queue.size` dan `pending.total` tetapi tetap menggunakan kapasitas.

Untuk penyapuan namespace gabungan, `pending.full` mengikuti klasifikasi tugas pertama. Pemindaian/probe REFRESH tidak masuk kedalaman antrean atau error penghapusan. Memutar tugas percobaan tertunda dapat membuat `wait_time` menjadi usia kepala yang disampel, bukan usia tunggu maksimum.

Satu penulis event loop per slot proses memperbarui counter dengan awal/jarak selaras cache line. Thread mengembalikan hasil lewat event penyelesaian. Pembaca status tidak memakai mutex maupun atomic fetch-add, termasuk kenaikan nol. Build 64-bit memakai baca/tulis volatile selaras biasa; 32-bit memakai pemeriksaan urutan terbatas untuk melindungi baca 64-bit, sehingga shard sibuk dapat dilewati dalam satu sampel. Kolom bersifat perkiraan, bukan transaksi lintas worker. Penerimaan memakai status kontrol terkunci, bukan metrik.

Counter kumulatif jenuh pada maksimum unsigned 64-bit, bertahan saat reload dan reset saat restart. Indikator tunggu mengikuti pembersihan permintaan. Operasi sinkron dan penghapusan cache manager tidak termasuk total latar. Byte memperkirakan panjang file, bukan blok atau bukti ruang kembali; pembaca terbuka dan penulisan bersamaan memengaruhi hasil. Hasil parsial dihitung; hasil worker crash dapat hilang. Bukan log audit.

HIT/MISS hanya menghitung permintaan utama dengan keputusan cache native. Upstream hilang, status nol, BYPASS, EXPIRED, STALE, UPDATING dan REVALIDATED tidak masuk rasio. Permintaan biasa tanpa cache tidak menjadi MISS. Pemantauan saja dapat membuat SHM meski purge latar mati. Pada 32-bit, usia antrean mencakup kurang dari sekitar 24,9 hari; selisih waktu bertanda negatif dilaporkan nol.

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

Membagi penghitung `responses.hit` dan `responses.miss` menurut kelas trafik. Variabel diperbarui dan dibaca pada fase log untuk setiap permintaan utama yang dihitung; variabel non-cacheable seperti `$upstream_http_*` dengan demikian dievaluasi setelah header upstream diterima. Klasifikasi dapat menggunakan `map`, `geo`, header, atau alamat klien.

Nilai yang tidak cocok hanya masuk ke total. Karena itu, penghitung per kelas merupakan subset dari `responses.hit` dan `responses.miss`. Pencocokan harus persis dan peka huruf besar/kecil; hanya permintaan utama dengan keputusan cache native HIT atau MISS yang dihitung.

Parameter pertama harus berupa satu variabel (`$variable` atau `${variable}`). Nama harus 1–32 karakter, unik, dan hanya memakai huruf, angka, `_`, dan `-`. Direktif hanya boleh muncul sekali dan menerima paling banyak tiga nama. Peringatan dicatat bila tidak ada location `cache_purge_queue_status`.

Zona shared memory mempertahankan tiga slot kelas selama reload. Mengurutkan ulang atau menghapus nama tidak memindahkan penghitungnya. Reload yang memerlukan nama unik keempat ditolak; `nginx -t` tidak memeriksa batas ini. Restart penuh NGINX mengosongkan slot.
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

Direktif usang yang diterima hanya untuk migrasi konfigurasi. Kedua nilai menghasilkan peringatan dan diabaikan; hapus direktif ini. Nilai tidak valid tetap ditolak. Operasi sinkron tanpa kecocokan menghasilkan `200 no_match`, pembersihan fisik yang diterima `202 accepted`, dan invalidasi generasi yang dipublikasikan `200 invalidated`. Pemilihan `412`/`404` telah dihapus. Lihat [kontrak HTTP](../HTTP_RESPONSES.md).

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

Dengan `on`, purge tepat yang berhasil menghapus file utama lalu menelusuri cache untuk menghapus sisa file dengan string `KEY:` identik. Mencakup `Vary` dan `gzip_vary` pada jalur berbeda tetapi satu kunci logis. Byte setelah kunci wajib `\n`, mencegah kecocokan palsu karena prefiks sama.

Nonaktif secara default karena setiap purge tepat menambahkan penelusuran seluruh direktori. Aktifkan untuk beberapa representasi `Vary`/`gzip_vary`. Penelusuran tetap dilakukan jika entri utama sudah tidak ada. Wildcard dan `purge_all` sudah mencakup varian. Kunci Vary tepat peka huruf besar/kecil dan dibatasi 511 byte; kunci yang lebih panjang menghasilkan `400 invalid_selector` sebelum penghapusan apa pun.

Invalidasi generasi mencakup seluruh representasi kunci tanpa opsi ini.

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

Mengelompokkan kunci logis yang berbagi aturan invalidasi. Deklarasikan namespace sebelum memakainya di `cache_purge_key`. Namanya harus berisi 1–32 huruf ASCII, digit, `_` atau `-`. Ukuran memori bersama minimal delapan halaman memori sistem; alokasi ini terpisah dari antrean pembersihan, dan mendeklarasikan namespace juga membuat antrean tugas. Setiap namespace harus memakai direktori status yang berbeda: ejaan duplikat ditolak saat konfigurasi, dan dua namespace yang terurai ke direktori yang sama (lewat tautan simbolik atau bind mount) membatalkan boot dengan rollback. Mengubah ukuran, jalur atau nama, maupun menambah atau menghapus namespace, memerlukan restart penuh; reload yang mencobanya ditolak dan konfigurasi lama tetap melayani.

Direktori status menyimpan epoch dan aturan namespace lintas restart. Dipakai hanya selama master dapat mempercayainya; lihat [persyaratan kepercayaan](#namespace-trust-requirements) dan [mode degraded dan disabled](#namespace-degraded-and-disabled-modes). Kontrak restart itu sendiri dijelaskan dalam [operasi](OPERATIONS.id.md#the-clean-restart-contract).

<a id="namespace-state-directory-layout"></a>

### Tata letak direktori status

Jalur dinormalisasi saat konfigurasi: pemisah berulang digabung, pemisah akhir dibuang, dan komponen `.` atau `..` ditolak, sehingga catatan lineage selalu menjadi saudara sejati direktori. Di POSIX master membuat direktori dengan mode `0700` bila belum ada dan tidak pernah mendaftarkannya ke jalur yang diserahkan NGINX kepada pengguna worker. Di Windows dibuat melalui jalur NGINX.

| File | Pemilik dan mode | Tujuan |
|---|---|---|
| `<state-directory>/` | master, `0700` | Direktori; setiap file di dalamnya diakses relatif terhadap deskriptor yang diverifikasi master saat boot |
| `<state-directory>/<hex(name)>.state` | master, `0600` | Snapshot epoch, penghitung dan aturan; nama adalah nama namespace yang disandikan heksadesimal |
| `<state-directory>/<hex(name)>.running` | master, `0600` | Penanda dirty: ada selama run aktif atau tidak dimatikan dengan bersih |
| `<state-directory>/<10 digit desimal>` | master, `0600` | Penanda epoch; dibuat dengan `O_EXCL` dan di-fsync sebelum epoch baru dipakai |
| `<state-directory>/.lock` | master, `0600` | Kunci tulis Linux open-file-description yang dipegang master hidup |
| `<state-directory>.p4-lineage` | master, `0600` | Catatan lineage di sisi tepercaya di direktori induk |
| `/var/lib/ngx-cache-purge/<sha1-heksa jalur status>.lease` | master, `0600` | Lease pemulihan yang di-pra-commit di direktori kontrol modul |

Dua file di luar direktori status tidak diakses melalui deskriptor itu. Catatan lineage dibuka melalui jalur absolutnya, tetapi hanya setelah direktori induk dari direktori status lolos pemeriksaan milik-pribadi-master, dengan `O_NOFOLLOW`, dan diperiksa dengan `fstat` (file biasa milik master, satu link, tanpa izin grup maupun pihak lain, dengan panjang catatan yang persis). Lease dilindungi dengan cara yang sama setelah direktori kontrol lolos pemeriksaan kepercayaannya.

Direktori kontrol `/var/lib/ngx-cache-purge` dibuat dengan mode `0700` saat pertama dipakai, terpisah dari direktori status, dan harus berada di host lokal master. Jaga direktori status di luar direktori cache dan sementara serta simpan selama cache mungkin masih ada. Simpan khususnya file penanda epoch: merekalah yang mencegah cold start berikutnya menarik epoch yang masih dibawa file cache lama.

<a id="namespace-trust-requirements"></a>

### Persyaratan kepercayaan

Kepercayaan diputuskan dari hak istimewa nyata saat boot, bukan dari label seperti "rootless":

- **Pengguna berbeda.** Master dan worker-nya harus berjalan sebagai pengguna berbeda. Master bukan root tidak dapat berganti pengguna, sehingga worker-nya selalu berbagi UID-nya; master root dengan `user root` juga demikian. Pada penyebaran satu UID worker dapat memalsukan snapshot, penanda epoch dan checksum-nya, sehingga namespace tidak pernah memulihkan atau menerbitkan snapshot. Namespace berjalan tanpa persistensi (epoch acak baru di memori, invalidasi tetap di memori, tidak ada status yang dapat dipulihkan yang ditulis) hanya selama catatan lineage tepercaya dapat dicabut, yaitu selama direktori induk dari direktori status merupakan milik pribadi master; selain itu cache dimatikan dan permintaan diteruskan. Penyebabnya `same-uid` pada kedua kasus, dengan `persistence: "degraded"` atau `"disabled"`. Tidak ada opt-in.
- **Direktori status.** Dimiliki pengguna yang menjalankan master dan tidak dapat ditulis oleh grup maupun pihak lain. Master membukanya tanpa mengikuti tautan simbolik, mencatat device dan inode, dan menambatkan setiap operasi berikutnya pada file-file-nya ke deskriptor itu; bit izin lainnya diperketat ke `0700`. Pelanggaran menurunkan namespace (`state-directory`); perbaiki pemilik dan mode lalu restart. Kembalikan sekali kepada pengguna master direktori yang ditinggalkan rilis lama sebagai milik pengguna worker, misalnya `chown <master-user> <state-directory> && chmod 0700 <state-directory>`. Volume terpasang yang memetakan ulang pemilik memerlukan kepemilikan yang sama seperti yang dilihat master.
- **Direktori induk.** Direktori induk dari direktori status menyimpan catatan lineage dan harus dimiliki master serta tidak dapat ditulis oleh grup maupun pihak lain. Jika tidak, pemulihan otomatis tidak pernah dapat dicabut, dan cache namespace dimatikan (`parent-directory`) alih-alih menyajikan status yang tidak dapat dipercaya.
- **Direktori kontrol.** `/var/lib/ngx-cache-purge` dan direktori induknya harus dimiliki master dan tidak dapat ditulis oleh grup maupun pihak lain. Run harus menerbitkan lease RUNNING di sana sebelum menerima mutasi pertamanya; jika tidak bisa, cache dimatikan (`control-directory`).
- **File kunci.** `.lock` harus berupa file biasa milik master tanpa hard link dan tanpa izin untuk grup maupun pihak lain; selain itu namespace menurun ke mode degraded (`state-lock`).
- **Leluhur.** Jalur kontrol, jalur status, induknya, dan setiap leluhur relevan harus tetap tidak dapat ditulis penyerang selama masa hidup cache. Worker biasa yang sepenuhnya terkompromi tidak boleh mendapatkan jalur apa pun untuk menulisnya.
- **Aturan di memori bersama.** Epoch, penghitung generation, dan trie aturan berada di memori bersama yang bisa ditulis oleh setiap worker. Master menuliskannya ke snapshot apa adanya saat dimatikan, dan tidak bisa membedakan PURGE yang sah dari perubahan yang dibuat worker yang terkompromi, sehingga persyaratan di atas melindungi file persisten, bukan isinya. Reset status setelah worker terkompromi (lihat [panduan migrasi](MIGRATION.id.md#resetting-and-recovering-namespace-state)); jika tidak, shutdown bersih berikutnya mempersisten apa pun yang diubah worker di sana, dan start berikutnya memulihkannya sebagai status tepercaya.

Kode menolak jalur yang saat ini tidak tepercaya dan tetap melayani secara degraded atau disabled. Kode tidak mendeteksi rollback historis: pasangan snapshot-catatan yang ditulis ulang oleh penyerang setara master, atau status lengkap yang di-rollback di luar batas yang diasumsikan, tidak terdeteksi, dan pemulihan otomatis kembali mempercayai jalur begitu izinnya terlihat benar. Memperbaiki izin karena itu bukan prosedur pemulihan; setelah pelanggaran seperti itu, reset status atau konfigurasikan jalur status yang benar-benar baru (lihat [panduan migrasi](MIGRATION.id.md#resetting-and-recovering-namespace-state)). Jangkar kepercayaan yang tidak dapat di-rollback berada di luar cakupan modul ini.

<a id="namespace-degraded-and-disabled-modes"></a>

### Mode degraded dan disabled

Masalah persistensi tidak pernah menghentikan NGINX, dengan satu pengecualian sempit yang bukan masalah persistensi: bila masker sinyal master tidak dapat dipulihkan setelah sinyal diblokir untuk watchdog, proses mencatat `[emerg]` dan keluar dengan status 2 (lihat [operasi](OPERATIONS.id.md#shutdown-early-and-final-snapshots)). Setiap namespace melaporkan modenya di [respons status](#cache_purge_queue_status): namespace yang sehat tidak menampilkan keduanya; jika tidak, `persistence` bernilai `degraded` atau `disabled` dan `degraded_reason` menyebut penyebabnya.

| `degraded_reason` | Pemicu | Efek |
|---|---|---|
| `same-uid` | Master dan worker berbagi satu UID | Tidak pernah memulihkan atau menerbitkan snapshot; tidak persisten dengan epoch baru di memori selama catatan lineage dapat dicabut, selain itu cache dimatikan dengan alasan yang tetap |
| `state-directory` | Direktori status tidak dapat dibuat atau dibuka, bukan direktori, atau pemilik/modenya salah; atau penanda dirty/epoch tidak dapat dibuat atau dibuktikan awet | Tidak persisten; cache dimatikan bila penanda tidak dapat dibuktikan awet |
| `state-lock` | Tidak ada backend kunci OFD di platform ini, atau file kunci bukan file biasa tepercaya milik master dengan satu link | Tidak persisten. Build Windows tidak pernah melaporkan alasan ini: pemeriksaan awal dan langkah kuncinya dikompilasi keluar, dan namespace dilaporkan aktif tanpa pernah memulihkan apa pun (lihat [cakupan platform](OPERATIONS.id.md#trust-model)) |
| `lock-contention` | Master hidup lain memegang kunci status (upgrade biner, kontainer kedua) | Cache dimatikan selama sisa hidup master itu; permintaan diteruskan; hanya restart penuh yang mengaktifkannya kembali (lihat [panduan migrasi](MIGRATION.id.md#binary-upgrade)) |
| `no-entropy` | CSPRNG sistem operasi tidak memberikan keacakan | Cache dimatikan; permintaan diteruskan |
| `parent-directory` | Direktori induk dari direktori status bukan milik pribadi master | Cache dimatikan; permintaan diteruskan; penanda dirty ditinggalkan agar perbaikan izin belakangan tidak memulihkan snapshot lama |
| `control-directory` | Lease RUNNING tidak dapat diterbitkan di direktori kontrol | Cache dimatikan; permintaan diteruskan |
| `snapshot-io` | Alokasi memori gagal saat snapshot yang telah lolos pemeriksaan lease dan lineage diurai ke memori | Tidak persisten. Snapshot yang gagal pada pemeriksaan link, pemilik, mode, panjang, format, atau checksum justru ditolak dengan `[warn]` dan cold start, dan tidak pernah menghasilkan alasan ini; tidak ada pengujian yang mencakupnya |
| `watchdog` | Watchdog shutdown tidak dapat dibuat atau dimulai ulang | Tidak persisten: tidak ada snapshot awal maupun akhir yang ditulis dan start berikutnya cold start; selain itu cache dimatikan bila catatan lineage tidak dapat dicabut |

Setiap hasil `degraded`, saat boot maupun dari penurunan saat runtime, melewati langkah pencabutan yang sama sebelum namespace melayani: run meracuni catatan lineage; bila tidak dapat — direktori induk dari direktori status bukan milik pribadi master, atau catatan tidak dapat ditulis — cache justru dimatikan dan alasannya tetap. `same-uid`, `watchdog` dan setiap alasan degraded lain karena itu juga dapat muncul dengan `persistence: "disabled"`. Pada mode `degraded` namespace melayani dan menginvalidasi dari memori: PURGE dan REFRESH tetap bekerja, tidak ada snapshot yang ditulis, dan start berikutnya cold start. Pada mode `disabled` cache namespace dimatikan: modul menambahkan `$cache_purge_namespace_bypass` ke `proxy_cache_bypass` dan `proxy_cache_no_cache` (serta padanan FastCGI, SCGI dan uWSGI) setiap location yang mengikat namespace dengan cache; nilainya `1` hanya selama namespace disabled, dan setiap permintaan kemudian diteruskan ke origin tanpa membaca atau menulis entri cache. PURGE dan REFRESH menjawab `500 cache_unavailable`. Origin melihat setiap permintaan sampai nginx di-restart. Mode yang diputuskan saat boot bertahan sepanjang run, termasuk lintas reload: reload tidak pernah mengevaluasi ulang lingkungan, sehingga namespace satu-UID, dengan direktori tidak tepercaya atau tanpa entropi mempertahankan mode, alasan dan epoch memorinya, dan tidak melanjutkan penulisan snapshot atau caching sampai restart penuh memutuskan lagi.

<a id="namespace-restore-rotation-and-reset"></a>

### Pemulihan, rotasi dan reset

Saat boot master memulihkan `<hex(name)>.state` hanya jika semua ini berlaku: tidak ada penanda dirty; lease CLEAN di direktori kontrol menyebut persis jalur status, epoch, serial dan baseline ini; direktori induk bersifat pribadi master; snapshot dan catatan lineage adalah file biasa milik master dengan satu link tanpa izin grup/lain; digest SHA-1 catatan atas seluruh snapshot dan bidang headernya cocok; dan snapshot lolos validasi format lengkap ke dalam model sementara pribadi sebelum status bersama disentuh. Setiap pelanggaran — bahkan dengan CRC32 yang dihitung ulang — ditolak dengan suara keras beserta kontrak yang disebut namanya, memulai secara dingin dengan epoch baru dan tidak pernah dipulihkan sebagian. Jika tidak, namespace cold start, tetap melayani, dan mencatat `[warn]` yang menyebut pemulihan oleh operator. Penanda dirty berarti run sebelumnya tidak di-commit: epoch dirotasi sehingga setiap entri cache yang ada menjadi tidak terjangkau, dan entri yang diinvalidasi tetap tidak terjangkau. Bila kedua kandidat epoch eksklusif bertabrakan dengan penanda yang sudah ada, cache dimatikan alih-alih caching di bawah epoch yang bertentangan.

Snapshot mendeteksi kerusakan dengan CRC32 tetapi tidak mendeteksi pemalsuan; SHA-1 catatan lineage mengikat snapshot lengkap sehingga isi yang diganti tidak dapat lolos selama catatan tetap tepercaya. Keduanya bukan autentikasi terhadap penulis satu-UID: penyebaran itu tidak pernah persisten, dan penyerang setara master berada di luar batas. Run degraded mencabut pemulihan otomatis sebelum melayani dengan meracuni catatan lineage (catatan yang tidak pernah mengotorisasi pemulihan); bila tidak bisa, cache dimatikan. Modul tidak pernah menghapus snapshot atau catatan lineage.

Batas reset seragam: menghapus hanya file status atau hanya lease tidak pernah memulihkan snapshot lama (run yang ditolak cold start dan restart hangat berlanjut setelah commit bersihnya sendiri); menghapus file status dan catatan lease, atau mengonfigurasi jalur status yang benar-benar baru, mengatur ulang segalanya segera. Prosedurnya ada di [panduan migrasi](MIGRATION.id.md#resetting-and-recovering-namespace-state).

### Shutdown

Kontrak restart didokumentasikan dalam [operasi](OPERATIONS.id.md#the-clean-restart-contract): snapshot awal yang terbatas dan best effort pada master latar depan atau mode proses tunggal, snapshot akhir saat master keluar, dan tanpa janji untuk SIGKILL arbitrer. `nginx -t` dan `nginx -T` hanya memvalidasi konfigurasi: tidak mengunci, memulihkan, merotasi, membuat atau menghapus status apa pun dan tidak memulai watchdog.

Snapshot yang aturannya tidak muat di zona bersama terkonfigurasi membuat namespace tetap persisten, merotasi epoch sehingga setiap entri cache yang ada diinvalidasi, dan mencatat `[alert]`; perbesar `cache_purge_namespace` dan restart nginx. Kegagalan alokasi aturan saat runtime mereset namespace dan mengembalikan `507 namespace_full` (`refresh_namespace_full` untuk REFRESH).

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

Mengikat location ke namespace yang ada dan menyediakan `$cache_purge_key`. Gunakan variabel ini sebagai seluruh `proxy_cache_key`, `fastcgi_cache_key`, `scgi_cache_key`, atau `uwsgi_cache_key`, termasuk location PURGE terpisah terkait. Bila kunci native hasil ekspansi berbeda dari kunci generasi, PURGE gagal dengan `500` alih-alih mengklaim invalidasi ketat. Jangan merujuk `$cache_purge_key` dalam ekspresinya sendiri. Batas kunci logis 8096 byte. PURGE yang ekspresinya menghasilkan string kosong (misalnya `"$arg_v"` tanpa argumen) ditolak dengan `400 empty_selector`; hanya `*` dan `purge_all` yang memilih seluruh namespace. Semua permintaan dengan ekspresi kosong juga berbagi satu entri cache, jadi sertakan bagian yang tidak kosong, seperti URI, dalam ekspresi. Ikat hanya location peserta bila lainnya perlu perilaku lama; tidak ada `off` untuk membatalkan ikatan warisan.

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

Membuat endpoint REFRESH eksplisit khusus permintaan utama; metode lain mendapat `405`. Memerlukan ikatan `cache_purge_key`, ekspresi native `$cache_purge_key` dan profil refresh. Kunci logis memilih kunci tepat, prefiks berakhiran `*`, atau `*` untuk namespace pada jalur ini. Lindungi dengan akses/autentikasi inti. REFRESH hanya untuk proxy; PURGE tetap untuk keempat protokol.

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

Memetakan representasi yang diketahui ke location proxy internal literal. Menghapus prefiks tepat yang peka huruf harus menyisakan URI origin berawalan `/`; query string dan escape dipertahankan. Modul tidak menebak host atau mencari `://` dalam kunci. Target wajib `internal`, cache mati, penerusan header/body mati, metode HEAD, Host literal tidak kosong dan header representasi literal. Header bersyarat harus persis `$cache_purge_refresh_etag` dan `$cache_purge_refresh_last_modified`; `$cache_purge_refresh_uri` memasok URI untuk `proxy_pass`. Ketiga variabel murni ini hanya bermakna dalam probe. Target diperiksa di preaccess, termasuk pengalihan internal. Administrator wajib memastikan representasi origin sama dengan kunci; Vary dilewati karena metadata native tidak menyimpan header permintaan asli.

Tetapkan `proxy_intercept_errors off` di location probe. Intersepsi warisan ditolak agar error origin tidak ditulis ulang menjadi sukses yang menginvalidasi.

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

Membatasi pengiriman scan/probe baru dalam halaman REFRESH, termasuk menunggu pemindai worker. Kedaluwarsa menghentikan pekerjaan baru dan menandai respons tidak lengkap. HEAD yang aktif selesai menurut `proxy_connect_timeout`, `proxy_send_timeout`, dan `proxy_read_timeout`; atur eksplisit. Bukan tenggat respons keras, dan tidak memutus syscall. Putus koneksi/penghentian anggun menghentikan pengiriman sambil mempertahankan memori thread aktif sampai penyelesaian native.

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

Mengatur berapa banyak entri yang cocok yang dikumpulkan satu halaman REFRESH sebelum membalas. Halaman selalu memulai pemindaian dari akar cache, sehingga pemilih yang mencakup banyak entri dibagi ke beberapa halaman dan direktori yang tersisa ditelusuri ulang di setiap halaman. Batch lebih besar mengurangi jumlah halaman dan penelusuran berulang, tetapi menambah memori per permintaan.
