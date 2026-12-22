

<a id="contents"></a>

## 目录

- [功能](#features)
- [兼容性](#compatibility)
- [发行版软件包](#distribution-packages)
- [安装](#installation)
- [使用方法](#usage)
  - [部分键清理](#partial-key-purge)
  - [按 generation 失效](#generation-invalidation)
  - **[REFRESH](#conditional-refresh)** — 向源站检查缓存内容
- [配置示例](#localized-examples)
- [安全](#security)
- [迁移](#migration)
- [文档](#documentation)
- [另请参阅](#see-also)
- [赞助方](#sponsors)
- [许可证](#license)

<a id="features"></a>

## 功能

- **同一 location 内清理** — 使用专用 HTTP 方法（`PURGE`）和 IP 访问控制
- **独立清理 location** — 通过 `proxy_cache_purge zone key` 指定正则捕获的键，无需 `proxy_pass`
- **通配符／部分匹配** — 末尾的 `*` 触发缓存目录遍历并删除匹配条目
- **`purge_all`** — 用一次请求删除缓存区内的全部条目
- **后台队列** — 通过有界的事件循环分片或可选的 NGINX 线程池延后遍历；批量大小和暂停时间可配置
- **Vary 感知清理** — 精确键清理后，删除共享同一键的 gzip、Vary 等文件变体
- **响应格式** — `json`（默认）、`html`、`xml`、`text`、`none`
- **命名线程池** — 可继承的线程池选择；不支持线程的构建及 Windows 使用增量回退路径
- **运行中任务去重** — 遍历期间收到重复请求时，索引中只保留一个任务，并最多安排一次重放
- **状态监控** — 按缓存提供队列、删除和 HIT/MISS 指标，读取时不获取共享队列互斥锁
- **generation 键** — 对精确键、前缀和命名空间执行失效，无需在 PURGE 请求中进行磁盘 I/O；迟到的旧写入仍不可访问。在 Linux 上，存在真实权限边界时，命名空间状态可以选择跨优雅重启保留。参见[按 generation 失效](#generation-invalidation)。
- **[REFRESH](#conditional-refresh)** — 向源站检查缓存内容

<a id="compatibility"></a>

## 兼容性

生产环境请使用仍受维护的 NGINX 版本。构建本模块需要 NGINX 1.11.2 或更新版本，或者带 OpenSSL 构建的更早版本：1.11.2 之前的 NGINX 没有内置的 SHA-1。主要面向 POSIX/UNIX；Windows 支持为实验性。线程可选。命名空间持久化需要 Linux open-file-description 锁和描述符相对的文件系统后端；在其他平台上命名空间仍会在内存中服务和失效，但不会恢复任何快照。在 Windows 上，命名空间显示为 active，尽管信任检查、锁和恢复都没有编译进去，而关闭时仍会写出快照。参见[已测试的版本与平台](../../t/TESTING.md#compatibility-matrix)。

<a id="distribution-packages"></a>

## 发行版软件包

部分发行版和 ports 项目提供此分支的安装包，但不一定是 v4。安装前请核对软件包版本及 NGINX ABI 兼容性。详情参见[软件包及其来源](DISTRIBUTIONS.zh-CN.md)。

<a id="installation"></a>

## 安装

```bash
cd /path/to/nginx-source
./configure --add-module=/path/to/ngx_cache_purge
make
make install
```

动态模块：

```bash
./configure --with-compat --add-dynamic-module=/path/to/ngx_cache_purge
make modules
```

请使用与服务器上安装的 NGINX 版本完全一致的源代码。`--with-compat` 并不保证任意 NGINX 版本或 C 库之间的兼容性。详见[动态模块与发布归档](BINARY_MODULES.zh-CN.md)。

<a id="usage"></a>

## 使用方法

[→ 配置示例](#localized-examples)

<a id="partial-key-purge"></a>

### 部分键清理

在**求值后的缓存键**末尾加 `*` 可按前缀匹配；前缀比较不区分大小写。精确键和 Vary 匹配仍区分大小写。物理清理前缀最多 511 字节，不含末尾的 `*`。超长前缀只记录一次日志，并返回 `400 invalid_selector`，不遍历文件。

启用 `cache_purge_key` 时匹配逻辑表达式，长度上限为 8096 字节（含末尾 `*`）。

若键表达式以 `$uri` 结尾，以下请求可选择 URI 前缀：

```http
PURGE /images/header*
```

星号必须是求值后整个键的最后一个字节，而不仅仅是 URI 路径的末字节。请考虑 `proxy_cache_key` 的查询参数或变量后缀。键只有 `*` 时会遍历所有符合条件的条目。

<a id="generation-invalidation"></a>

### 按 generation 失效

generation 键阻止新请求触达已失效的条目，包括旧的在途请求稍后才写入的过期文件。完整契约见[generation 键失效](OPERATIONS.zh-CN.md#generation-invalidation)。

命名空间的 epoch 和失效规则可以跨优雅重启保留。master 在关闭时把它们提交到状态目录，并在下次启动时恢复，但只有在持久化状态可证明可信时才这么做。契约是：

- **只恢复可信的状态，否则冷启动，绝不复活。** 找不到可信快照的启动以新的随机 epoch 开始。既有缓存文件在被再次请求之前保持不可达，因此在缓存变暖之前源站会看到 miss；已失效条目绝不会回来。
- **干净关闭会持久化；强杀不承诺任何事。** 在前台 master（`daemon off`）和单进程模式下，SIGTERM 或 SIGQUIT 会在 worker 仍在退出时启动有界、尽力的提前快照（最多 50 次尝试，间隔合计约 5 秒）；最终关闭会再次提交。默认的 `daemon on` 下只运行最终关闭快照。被中断或失败的快照会留下脏标记，下次启动为冷启动。不承诺从任意 SIGKILL 恢复。
- **持久化绝不会让 nginx 停止。** 状态目录不可用或不可信、锁缺失、第二个存活 master 或操作系统 CSPRNG 不可用，都会记录日志并暴露在状态 JSON 中。多数情况会让命名空间降级：失效继续在内存中生效，不写入任何可恢复的状态，下次启动为冷启动。无法建立安全 epoch 时，命名空间缓存被禁用，每个请求都直通源站，直到 nginx 重启。唯一的例外并非持久化问题：为看门狗阻塞信号之后若无法恢复 master 信号掩码，进程以状态 2 退出（参见[运维指南](OPERATIONS.zh-CN.md#shutdown-early-and-final-snapshots)）。
- **信任由实际权限决定，仅限 Linux。** 持久化要求 master 与 worker 以不同用户运行、状态目录归 master 所有且其父目录不可被他人写入，以及 Linux open-file-description 锁。与 worker 共享 UID 的 master（rootless nginx、`user root` 或任何非 root master）从不恢复也不发布快照；没有可以选择加入的开关。只有在 lineage 记录能够被撤销时——即状态目录的父目录为 master 私有时——它才以非持久方式运行；否则缓存被禁用、请求直通，两种情况下原因都是 `same-uid`。锁和状态目录不扩大平台保证；网络文件系统和不同模块版本之间共享的状态不在覆盖范围内。
- `nginx -t` 和 `nginx -T` 不会触碰这些状态。

运维必须在缓存的整个生命周期内保持状态目录、其父目录和模块控制目录（`/var/lib/ngx-cache-purge`）不可被攻击者写入，并在任何违规之后重置状态。目录要求和降级原因见[指令参考](DIRECTIVES.zh-CN.md#cache_purge_namespace)，安装和重置步骤见[迁移](MIGRATION.zh-CN.md#enabling-namespace-persistence)。

<a id="conditional-refresh"></a>

### 向源站检查缓存内容（REFRESH）

REFRESH 使用缓存的 ETag 和 Last-Modified，向同一源站发送条件式 HEAD 请求。已知商品页面过期时，直接使用 PURGE。REFRESH 不下载新内容，不预热空缓存，也不延长 TTL。详见 [HTTP / REFRESH 说明](REFRESH.zh-CN.md)。

| 源站返回 | 操作／结果 |
|---|---|
| `304` | 保留；`kept` |
| `200`、`404`、`410` | 递增 generation 并延迟清理；`invalidated` |
| 其他状态 | 保留；`upstream_status` |
| 无 origin 状态／传输故障 | 保留；`transport_error` |
| Vary 元数据 | 不发送 HEAD；`skipped_vary` |
| 无效的映射或探测配置 | 保留；`skipped_profile` |
| generation 已被替换 | 不再次失效；`raced_replaced` |
| 内部失效／分配失败 | 保留；`invalidation_error` |
| 本页停止前仍未分派或未完成的工作 | `undispatched`；游标不会越过该项 |

<a id="localized-examples"></a>

## 配置示例

完整示例包含使用 REFRESH 的商品目录以及常规 PURGE 配置，见[配置示例](EXAMPLES.zh-CN.md)。


<a id="choosing-a-mode"></a>

### 根据需求选择处理方式

| 目标 | 配置 | 响应含义 |
|---|---|---|
| 删除已知过期的条目，并等待删除操作结束 | PURGE，关闭后台队列 | `200 purged` 或 `200 no_match`；错误返回 4xx/5xx |
| 安排按前缀或全缓存清理 | PURGE，设置 `cache_purge_background_queue on` | `202 accepted`；等待清理期间仍可能返回旧条目 |
| 防止新请求使用旧内容，包括延迟写入的文件 | `cache_purge_namespace` + `cache_purge_key` + PURGE | `200 invalidated`；新请求使用递增后 generation 的键，文件随后清理 |
| 检查源站内容是否变化 | generation 键 + `proxy_cache_refresh` + 内部探测 location | `200`，附带逐条结果和续页信息；不会预热缓存 |

这些机制可以组合使用：递增 generation 也会安排文件清理。仅开启后台队列无法防止延迟写入带来的旧内容。参见 [v4 示例](#localized-examples)、[普通 PURGE 示例](#localized-examples) 以及 [HTTP 响应说明](HTTP_RESPONSES.zh-CN.md)。

<details>
<summary>配置示例 — 7 个示例</summary>

<a id="generation-and-refresh-example"></a>

### 示例：商品目录

此完整示例在本机 8080 端口接收请求，并转发给 8081 端口的应用。应用应在 Host 为 `shop.example.com` 时提供 `/products/42`。请替换应用地址、域名及可写的缓存和状态目录。

`shop.example.com` 是 HTTP Host 域名，不是目录。`/products/42` 是商品 URI。`catalog:` 是固定的缓存键前缀，不是主机名。前缀加上包含查询参数的完整 URI 构成逻辑键，例如 `catalog:/products/42`。REFRESH 配置会剥离 `catalog:` 前缀，向同一应用探测 `/products/42`。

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

先 GET 一个存在且可缓存的商品，重复至 `X-Cache-Status: HIT`，再发送 REFRESH：

```sh
curl -i 'http://127.0.0.1:8080/products/42'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/42' \
  'http://127.0.0.1:8080/admin/refresh'
```

商品已变更时，发送 PURGE。这里 `200 invalidated` 表示新请求不能命中旧 generation；下次 GET 会访问应用。

```sh
curl -i -X PURGE 'http://127.0.0.1:8080/products/42'
```

检查所有商品时使用 `catalog:/products/*`。若 `complete: false`，保持选择条件不变，把返回的 `next_cursor` 原样用于下一次请求。先解决 HTTP 错误，再重试。

```sh
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  'http://127.0.0.1:8080/admin/refresh'
curl -i -X REFRESH -H 'X-Cache-Key: catalog:/products/*' \
  -H 'X-Cache-Purge-Cursor: <next_cursor>' \
  'http://127.0.0.1:8080/admin/refresh'
```

<a id="sample-configurations"></a>

### 配置示例

前五个代码块分别是完整的 `nginx.conf` 配置示例，请选择其中一个。最后一个代码块用于在现有 `http` 配置中启用 Vary 处理。NGINX 在本机的 8080 端口接收请求；`catalog_backend` 是 upstream 组名，应用地址为 `127.0.0.1:8081`。`shop.example.com` 是发送给应用的 HTTP Host。部署时请替换这些地址，并使用 NGINX 可写的缓存目录。

<a id="basic--inline-purge-method"></a>

#### 基础 — 同一 location 的 PURGE 方法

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
# 200 — 条目已清理
# 200 + Cache-Purge-Code: no_match — 没有匹配的缓存条目
# 403 — 客户端 IP 不在允许列表中
```

<a id="basic--separate-purge-location"></a>

#### 基础 — 独立清理 location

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

        # 从 URI 中取出缓存键，以「缓存区 + 键」的形式传入。
        # 此 location 无需 proxy_pass 或 proxy_cache。
        location ~ ^/purge(/.*) {
            allow             127.0.0.1;
            deny              all;
            proxy_cache_purge main "$host$1$is_args$args";
        }
    }
}
```

<a id="background-queue-enabled"></a>

#### 启用后台队列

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

#### 清理全部条目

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
# 200 — 扫描完成；如有文件错误请查看 error_log
```

<a id="json-responses-with-per-location-override"></a>

#### JSON 响应及 location 级覆盖

```nginx
events {}
http {
    upstream catalog_backend { server 127.0.0.1:8081; }
    proxy_cache_path /var/cache/nginx keys_zone=main:10m;

    cache_purge_background_queue on;

    server {
        listen 127.0.0.1:8080;
        server_name shop.example.com;

        # 此服务器中所有 location 的默认值。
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
            # 为脚本改用纯文本响应
            cache_purge_response_type text;
            proxy_cache_purge         main "$arg_key";
        }
    }
}
```

<a id="vary-aware-purge"></a>

#### Vary 感知清理

```nginx
http {
    cache_purge_vary_aware on;
    gzip_vary              on;
}
```

清理一个键后，存储在其他文件路径的 gzip 和 Vary 变体也会自动删除。

</details>

<a id="security"></a>

## 安全

- 通过 `allow` / `deny` 或前置认证限制 PURGE 端点，切勿公开暴露。
- 根据流量配置 `cache_purge_queue_size`，限制请求洪峰中的共享内存消耗。
- 可为清理 location 配合 `limit_req`，独立于普通流量限制清理请求速率。

<a id="migration"></a>

## 迁移

共享内存布局变更需要完整重启。方法／ACL 语法和各协议处理器保持可用。v4 默认使用 JSON，响应头和正文提供一致的结果代码，缺失条目返回 `200 no_match`，`cache_purge_legacy_status` 仅产生警告。请依据 [HTTP 响应契约](../HTTP_RESPONSES.md) 更新客户端。队列容量包含已分配的任务；过载时请求会等待准入。运行中的重复任务可以安排一次重放。generation 键需显式启用并改变缓存文件名。命名空间持久化是另一项显式选择，需要 Linux、分开的 master 与 worker 用户，以及归 master 所有的状态目录。参见[迁移说明](MIGRATION.zh-CN.md)。

<a id="documentation"></a>

## 文档

- [指令参考](DIRECTIVES.zh-CN.md)
- [更多配置示例](#localized-examples)
- [运行与故障排查](OPERATIONS.zh-CN.md)
- [HTTP 与 REFRESH 限制](REFRESH.zh-CN.md)
- [迁移到 v4](MIGRATION.zh-CN.md)
- [实现架构](ARCHITECTURE.zh-CN.md)
- [开发与测试（英文）](../../t/TESTING.md)

<a id="see-also"></a>

## 另请参阅

- [ngx_slowfs_cache](https://github.com/FRiCKLE/ngx_slowfs_cache)
- [nginx-selective-cache-purge-module](https://github.com/wandenberg/nginx-selective-cache-purge-module)
- [nginx documentation](https://nginx.org/en/docs/)

<a id="sponsors"></a>

## 赞助方

感谢以下组织免费提供工具和服务，支持 `ngx_cache_purge` 这一开源项目的开发与维护：
- [PVS-Studio](https://pvs-studio.com/en/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source) - 静态代码分析工具，适用于企业级软件（C、C++、C#、Go 和 Java）及 Web（JS 和 TS）开发。

<a id="license"></a>

## 许可证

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
