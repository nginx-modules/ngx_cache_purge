

<a id="contents"></a>

## Mục lục

- [Tính năng](#features)
- [Tương thích](#compatibility)
- [Gói của các bản phân phối](#distribution-packages)
- [Cài đặt](#installation)
- [Sử dụng](#usage)
  - [Xóa theo một phần khóa](#partial-key-purge)
  - [Vô hiệu hóa theo thế hệ](#generation-invalidation)
  - **REFRESH** — [Kiểm tra bộ nhớ đệm với máy chủ gốc (REFRESH)](#conditional-refresh)
- [Ví dụ cấu hình](#localized-examples)
- [Bảo mật](#security)
- [Chuyển đổi](#migration)
- [Tài liệu](#documentation)
- [Xem thêm](#see-also)
- [Nhà tài trợ](#sponsors)
- [Giấy phép](#license)

<a id="features"></a>

## Tính năng

- **Xóa tại location phục vụ** — phương thức HTTP riêng (`PURGE`) với kiểm soát IP
- **Location xóa riêng** — cú pháp vùng/khóa `proxy_cache_purge zone key`, dùng khóa bắt bởi biểu thức chính quy mà không cần `proxy_pass`
- **Ký tự đại diện / xóa một phần** — `*` cuối khóa duyệt thư mục và xóa mục khớp
- **`purge_all`** — xóa toàn bộ vùng trong một yêu cầu
- **Hàng đợi nền** — duyệt trì hoãn theo lát vòng lặp sự kiện giới hạn hoặc pool luồng NGINX tùy chọn; cấu hình được lô và khoảng nghỉ
- **Nhận biết Vary** — sau xóa khóa chính xác, xóa các biến thể tệp gzip/Vary cùng khóa
- **Định dạng phản hồi** — `json` (mặc định), `html`, `xml`, `text`, `none`
- **Pool có tên** — lựa chọn được kế thừa, chuyển sang xử lý từng bước khi không có luồng hoặc trên Windows
- **Khử trùng lặp tác vụ đang chạy** — một thao tác có chỉ mục và tối đa một lượt chạy lại chờ cho yêu cầu đến trong lúc duyệt
- **Trạng thái** — số liệu hàng đợi, xóa và HIT/MISS theo cache, đọc không khóa mutex dùng chung
- **Khóa thế hệ** — vô hiệu hóa chính xác, theo tiền tố hoặc không gian tên mà không thực hiện I/O đĩa trong đường xử lý yêu cầu; bản ghi cũ hoàn tất muộn vẫn không truy cập được
- **[Kiểm tra bộ nhớ đệm với máy chủ gốc (REFRESH)](#conditional-refresh)**

<a id="compatibility"></a>

## Tương thích

Trong môi trường sản xuất, hãy dùng bản NGINX còn được bảo trì. POSIX/UNIX là nền tảng chính; hỗ trợ Windows còn thử nghiệm. Luồng là tùy chọn. [NGINX / CI](../../t/TESTING.md#compatibility-matrix).

<a id="distribution-packages"></a>

## Gói của các bản phân phối

Một số bản phân phối và dự án ports đóng gói bản fork này, nhưng không nhất thiết là v4. Hãy kiểm tra phiên bản gói và ABI của NGINX trước khi cài đặt. Xem [danh sách gói và nguồn đóng gói](../DISTRIBUTIONS.md).

<a id="installation"></a>

## Cài đặt

```bash
cd /path/to/nginx-source
./configure --add-module=/path/to/ngx_cache_purge
make
make install
```

Mô-đun động:

```bash
./configure --with-compat --add-dynamic-module=/path/to/ngx_cache_purge
make modules
```

Dùng mã nguồn đúng phiên bản NGINX đang cài trên máy chủ. `--with-compat` không bảo đảm khả năng tương thích giữa mọi phiên bản NGINX hoặc thư viện C. Xem [mô-đun động và gói phát hành](../BINARY_MODULES.md) (tiếng Anh).

<a id="usage"></a>

## Sử dụng

[→ Ví dụ cấu hình](#localized-examples)

<a id="partial-key-purge"></a>

### Xóa theo một phần khóa

Thêm `*` vào **khóa cache đã được tính giá trị** để khớp tiền tố không phân biệt hoa/thường. Khóa chính xác và Vary vẫn phân biệt hoa/thường. Tiền tố dọn dẹp vật lý tối đa 511 byte, không tính `*` cuối. Tiền tố dài hơn được ghi log một lần và trả `400 invalid_selector` mà không duyệt tệp.

Với `cache_purge_key`, so biểu thức logic, tối đa 8096 byte tính cả `*` cuối.

Với biểu thức kết thúc bằng `$uri`, yêu cầu này chọn tiền tố URI:

```http
PURGE /images/header*
```

Dấu sao phải là byte cuối khóa đã tính, không chỉ cuối đường dẫn URI. Xét cả query string hoặc hậu tố biến trong `proxy_cache_key`. Khóa chỉ có `*` duyệt mọi mục hợp lệ.

<a id="generation-invalidation"></a>

### Vô hiệu hóa theo thế hệ

Thế hệ khóa ngăn yêu cầu mới dùng nội dung cũ sau PURGE, kể cả phản hồi cũ được ghi muộn. Tệp được xóa riêng. Không gian tên dùng chung quy tắc vô hiệu hóa; giữ thư mục trạng thái qua các lần khởi động lại.

Trạng thái namespace chỉ được khôi phục ở lần khởi động sau khi trạng thái đã lưu là đáng tin cậy; nếu không, namespace khởi động lạnh với epoch mới. Hợp đồng đầy đủ: [bản tiếng Anh](../OPERATIONS.md#generation-invalidation). Nếu một lần chạy không tới được hook tắt máy, một dấu đánh dấu sẽ còn lại và lần khởi động sau đổi epoch để các mục đã vô hiệu hóa vẫn không thể truy cập.

<a id="conditional-refresh"></a>

### Kiểm tra bộ nhớ đệm với máy chủ gốc (REFRESH)

REFRESH gửi HEAD cho cùng dạng biểu diễn tại nguồn, dùng ETag và Last-Modified đã lưu. Nếu biết trang sản phẩm đã cũ, hãy dùng PURGE. REFRESH không tải nội dung mới, không điền bộ nhớ đệm trống và không kéo dài TTL. [HTTP / REFRESH](../REFRESH.md).

| Kết quả nguồn nguyên gốc | Hành động / kết quả |
|---|---|
| `304` | Giữ; `kept` |
| `200`, `404`, `410` | Vô hiệu hóa thế hệ có điều kiện, dọn trì hoãn; `invalidated` |
| Trạng thái khác | Giữ; `upstream_status` |
| Không có trạng thái / lỗi truyền tải | Giữ; `transport_error` |
| Siêu dữ liệu Vary | Không HEAD; `skipped_vary` |
| Ánh xạ/hồ sơ sai | Giữ; `skipped_profile` |
| Thế hệ đã đổi trong lúc đó | Không vô hiệu hóa mới; `raced_replaced` |
| Lỗi nội bộ vô hiệu hóa/cấp phát | Giữ; `invalidation_error` |
| Chưa gửi/xong khi trang dừng | `undispatched`; con trỏ không vượt qua |

<a id="localized-examples"></a>

## Ví dụ cấu hình

Các ví dụ đầy đủ gồm danh mục sản phẩm với REFRESH và cấu hình PURGE thông thường. [Ví dụ cấu hình bằng tiếng Anh](../EXAMPLES.md).


<a id="choosing-a-mode"></a>

### Chọn cách xử lý phù hợp

| Mục tiêu | Cấu hình | Ý nghĩa phản hồi |
|---|---|---|
| Xóa mục đã lỗi thời và chờ thao tác xóa | PURGE khi tắt hàng đợi nền | `200 purged` hoặc `200 no_match`; lỗi trả về 4xx/5xx |
| Lên lịch dọn theo tiền tố hoặc toàn bộ bộ nhớ đệm | PURGE với `cache_purge_background_queue on` | `202 accepted`; mục cũ vẫn có thể được phục vụ trong lúc chờ |
| Không cho yêu cầu mới dùng nội dung cũ, kể cả tệp được ghi muộn | `cache_purge_namespace` + `cache_purge_key` + PURGE | `200 invalidated`; dùng thế hệ khóa mới, xóa tệp sau |
| Kiểm tra thay đổi tại máy chủ gốc | Thế hệ khóa + `proxy_cache_refresh` + hồ sơ nội bộ | `200` kèm kết quả từng mục và thông tin tiếp tục; không nạp sẵn nội dung |

Có thể kết hợp các cơ chế: đổi thế hệ cũng lên lịch dọn tệp. Chỉ bật hàng đợi không ngăn được tác động của việc ghi muộn. Xem [ví dụ v4](#localized-examples), [ví dụ PURGE](#localized-examples) và [phản hồi HTTP](../HTTP_RESPONSES.md) (tiếng Anh).

<details>
<summary>Ví dụ cấu hình — 7 ví dụ</summary>

<a id="generation-and-refresh-example"></a>

### Ví dụ: danh mục sản phẩm

Ví dụ đầy đủ này lắng nghe cổng cục bộ 8080 và chuyển yêu cầu tới ứng dụng ở cổng 8081. Ứng dụng phải phục vụ `/products/42` với Host `shop.example.com`. Thay địa chỉ, tên miền và các thư mục bộ nhớ đệm/trạng thái có quyền ghi.

`shop.example.com` là tên miền trong tiêu đề HTTP Host, không phải thư mục. `/products/42` là URI sản phẩm. `catalog:` là tiền tố khóa cố định, không phải tên máy chủ. Tiền tố cộng URI đầy đủ, gồm chuỗi truy vấn, tạo khóa logic như `catalog:/products/42`. Hồ sơ REFRESH bỏ `catalog:` rồi kiểm tra `/products/42` tại cùng ứng dụng.

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx/catalog levels=1:2
                     keys_zone=catalog:10m;
    cache_purge_namespace catalog 1m /var/lib/nginx/cache-purge;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location /products/ {
            cache_purge_key catalog "catalog:$request_uri";
            proxy_cache catalog;
            proxy_cache_key $cache_purge_key;
            proxy_cache_lock on;
            proxy_cache_valid 200 10m;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_set_header Host shop.example.com;
            proxy_pass http://catalog_backend;
            proxy_cache_purge PURGE from 127.0.0.1;
        }

        location = /admin/refresh {
            allow 127.0.0.1;
            deny all;
            cache_purge_key catalog $http_x_cache_key;
            proxy_cache_refresh catalog $cache_purge_key;
            cache_purge_refresh_profile /internal/cache-probe catalog:;
            cache_purge_refresh_timeout 10s;
        }

        location = /internal/cache-probe {
            internal;
            proxy_cache off;
            proxy_intercept_errors off;
            proxy_pass_request_headers off;
            proxy_pass_request_body off;
            proxy_connect_timeout 1s;
            proxy_send_timeout 2s;
            proxy_read_timeout 2s;
            proxy_method HEAD;
            proxy_set_header Host shop.example.com;
            proxy_set_header Authorization "";
            proxy_set_header Cookie "";
            proxy_set_header If-None-Match $cache_purge_refresh_etag;
            proxy_set_header If-Modified-Since
                             $cache_purge_refresh_last_modified;
            proxy_pass http://catalog_backend$cache_purge_refresh_uri;
        }
    }
}
```

GET một sản phẩm tồn tại và có thể lưu vào bộ nhớ đệm cho đến `X-Cache-Status: HIT`, sau đó gửi REFRESH:

```sh
curl -i 'http://127.0.0.1:8080/products/42'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/42' \
  'http://127.0.0.1:8080/admin/refresh'
```

Nếu sản phẩm đã thay đổi, gửi PURGE. Ở đây `200 invalidated` chặn yêu cầu mới dùng thế hệ cũ; GET tiếp theo truy cập ứng dụng.

```sh
curl -i -X PURGE 'http://127.0.0.1:8080/products/42'
```

Để kiểm tra mọi sản phẩm, dùng `catalog:/products/*`. Khi `complete: false`, giữ nguyên bộ chọn và thay `<next_cursor>` bằng giá trị trả về. Xử lý lỗi HTTP trước khi tiếp tục.

```sh
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  'http://127.0.0.1:8080/admin/refresh'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  -H 'X-Cache-Purge-Cursor: <next_cursor>' \
  'http://127.0.0.1:8080/admin/refresh'
```

<a id="sample-configurations"></a>

### Cấu hình mẫu

Năm khối đầu là các ví dụ `nginx.conf` hoàn chỉnh và độc lập. Khối cuối bổ sung xử lý Vary vào phần `http` hiện có. NGINX nhận kết nối cục bộ trên cổng 8080; `catalog_backend` là tên nhóm upstream của ứng dụng tại `127.0.0.1:8081`. `shop.example.com` là giá trị HTTP Host gửi đến ứng dụng. Hãy thay các địa chỉ và chọn thư mục bộ nhớ đệm mà NGINX có quyền ghi.

<a id="basic--inline-purge-method"></a>

#### Cơ bản — phương thức xóa trong location phục vụ

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }
    }
}
```

```bash
curl -i -X PURGE -H 'Host: shop.example.com' \
  'http://127.0.0.1:8080/images/logo.png'
# 200 — đã xóa mục
# 200 + Cache-Purge-Code: no_match — không có mục bộ nhớ đệm phù hợp
# 403 — IP máy khách không được phép
```

<a id="basic--separate-purge-location"></a>

#### Cơ bản — location xóa riêng

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass      http://catalog_backend;
            proxy_cache     main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key "$host$uri$is_args$args";
        }

        # Lấy khóa bộ nhớ đệm từ URI rồi truyền theo dạng vùng/khóa.
        # Không cần proxy_pass hoặc proxy_cache trong location này.
        location ~ ^/purge(/.*) {
            allow             127.0.0.1;
            deny              all;
            proxy_cache_purge main "$host$1$is_args$args";
        }
    }
}
```

<a id="background-queue-enabled"></a>

#### Bật hàng đợi nền

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    cache_purge_background_queue on;
    cache_purge_queue_size        2048;
    cache_purge_batch_size        20;
    cache_purge_throttle_ms       10ms;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }
    }
}
```

<a id="purge-all-entries"></a>

#### Xóa mọi mục

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        location /content {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE purge_all from 127.0.0.1;
        }
    }
}
```

```bash
curl -i -X PURGE -H 'Host: shop.example.com' \
  'http://127.0.0.1:8080/content/anything'
# 200 — quét xong; kiểm tra lỗi tệp trong error_log
```

<a id="json-responses-with-per-location-override"></a>

#### Phản hồi JSON với ghi đè theo location

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    cache_purge_background_queue on;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        # Giá trị mặc định cho mọi location trên máy chủ này.
        cache_purge_response_type json;
        location / {
            proxy_pass        http://catalog_backend;
            proxy_cache       main;
            proxy_cache_valid 200 10m;
            proxy_set_header Host shop.example.com;
            add_header X-Cache-Status $upstream_cache_status always;
            proxy_cache_key   "$host$uri$is_args$args";
            proxy_cache_purge PURGE from 127.0.0.1;
        }

        location /admin/purge {
            allow 127.0.0.1;
            deny  all;
            # Chuyển sang văn bản thuần cho tập lệnh
            cache_purge_response_type text;
            proxy_cache_purge         main "$arg_key";
        }
    }
}
```

<a id="vary-aware-purge"></a>

#### Xóa nhận biết Vary

```nginx
http {
    cache_purge_vary_aware on;
    gzip_vary              on;
}
```

Sau xóa khóa, mọi biến thể gzip/Vary ở đường dẫn khác cũng tự động bị xóa.

</details>

<a id="security"></a>

## Bảo mật

- Giới hạn endpoint xóa bằng `allow` / `deny` hoặc lớp xác thực phía trước; không công khai.
- Chọn `cache_purge_queue_size` theo lưu lượng để giới hạn SHM khi ngập yêu cầu.
- Cân nhắc `limit_req` để giới hạn PURGE độc lập lưu lượng thường.

<a id="migration"></a>

## Chuyển đổi

Thay đổi cấu trúc SHM cần khởi động lại hoàn toàn. Cú pháp phương thức/ACL và bộ xử lý giao thức được giữ lại. v4 mặc định dùng JSON, mã kết quả thống nhất ở header và nội dung, cùng `200 no_match` khi không có mục. `cache_purge_legacy_status` chỉ phát cảnh báo. Cập nhật ứng dụng khách theo [quy ước HTTP](../HTTP_RESPONSES.md). Sức chứa bao gồm tác vụ đã giao; yêu cầu quá tải chờ được nhận. Tác vụ trùng đang chạy có thể lên lịch duyệt lại.

<a id="documentation"></a>

## Tài liệu

- [Tham chiếu chỉ thị](DIRECTIVES.vi.md)
- [Ví dụ cấu hình khác](#localized-examples)
- [Vận hành và xử lý sự cố](OPERATIONS.vi.md)
- [HTTP và giới hạn REFRESH (tiếng Anh)](../REFRESH.md)
- [Chuyển sang v4](MIGRATION.vi.md)
- [Kiến trúc triển khai (tiếng Anh)](../ARCHITECTURE.md)
- [Kiểm thử](OPERATIONS.vi.md#testing)
- [Phát triển và kiểm thử (tiếng Anh)](../../t/TESTING.md)

<a id="see-also"></a>

## Xem thêm

- [ngx_slowfs_cache](https://github.com/FRiCKLE/ngx_slowfs_cache)
- [nginx-selective-cache-purge-module](https://github.com/wandenberg/nginx-selective-cache-purge-module)
- [Tài liệu nginx](https://nginx.org/en/docs/)

<a id="sponsors"></a>

## Nhà tài trợ

Chúng tôi cảm ơn các tổ chức sau đã cung cấp miễn phí công cụ và dịch vụ để hỗ trợ phát triển và bảo trì `ngx_cache_purge` như một dự án mã nguồn mở:
- [PVS-Studio](https://pvs-studio.com/en/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source) - công cụ phân tích mã tĩnh dành cho phát triển phần mềm doanh nghiệp (C, C++, C#, Go và Java) và web (JS và TS).

<a id="license"></a>

## Giấy phép

```
Copyright (c) 2009-2014, FRiCKLE <info@frickle.com>
Copyright (c) 2009-2014, Piotr Sikora <piotr.sikora@frickle.com>
Copyright (C) 2016-2026, Denys Denysov

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in
   the documentation and/or other materials provided with the
   distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
OF THE POSSIBILITY OF SUCH DAMAGE.
```
