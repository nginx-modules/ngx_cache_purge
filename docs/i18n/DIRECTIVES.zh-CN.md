[ngx_cache_purge](README.zh-CN.md)

<a id="directives"></a>

# 指令

<a id="proxy_cache_purge"></a>

## `proxy_cache_purge`

```
Syntax:  proxy_cache_purge on | off;
         proxy_cache_purge <method> [purge_all] from all | <cidr> ...;
         proxy_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

**同一 location 形式**（`from …`）在 proxy location 拦截指定 HTTP 方法，并清理匹配的缓存项。`on` 是方法 `PURGE` 的简写，`off` 禁用清理。可用 CIDR 列表限制来源，或用 `from all` 允许任意地址。在 `from` 前加上 `purge_all` 会忽略请求 URI，清空整个缓存区。

**独立 location 形式**（缓存区和键参数）只允许出现在清理 location 中，通常通过正则 location 捕获缓存键。它按名称找到缓存区，并按编译后的键表达式执行清理。该形式不能与 `proxy_cache` 或 `proxy_pass` 放在同一 location。

<a id="fastcgi_cache_purge"></a>

## `fastcgi_cache_purge`

```
Syntax:  fastcgi_cache_purge on | off;
         fastcgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         fastcgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

与 `proxy_cache_purge` 等效，但用于 `fastcgi_cache` / `fastcgi_cache_path` 配置的 FastCGI 缓存区。

<a id="scgi_cache_purge"></a>

## `scgi_cache_purge`

```
Syntax:  scgi_cache_purge on | off;
         scgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         scgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

与 `proxy_cache_purge` 等效，但用于 `scgi_cache` / `scgi_cache_path` 配置的 SCGI 缓存区。

<a id="uwsgi_cache_purge"></a>

## `uwsgi_cache_purge`

```
Syntax:  uwsgi_cache_purge on | off;
         uwsgi_cache_purge <method> [purge_all] from all | <cidr> ...;
         uwsgi_cache_purge <zone> "<key_expression>";
Default: off
Context: http, server, location
```

与 `proxy_cache_purge` 等效，但用于 `uwsgi_cache` / `uwsgi_cache_path` 配置的 uWSGI 缓存区。

<a id="cache_purge_response_type"></a>

## `cache_purge_response_type`

```
Syntax:  cache_purge_response_type json | html | xml | text | none;
Default: json
Context: http, server, location
```

设置成功 PURGE 响应的正文格式，默认为 JSON。`Cache-Purge-Code` 与正文中的结果代码一致。模块响应包含 `Cache-Control: no-store`；错误使用 RFC 9457 定义的 `application/problem+json`。文本键按格式转义；二进制键以 Base64 无损表示，并标明编码方式。

`none` 禁用 PURGE 正文：已完成的成功操作返回 `204`，已接受的后台任务仍返回 `202`，错误保留 4xx/5xx。状态和 REFRESH 端点仍返回结构化 JSON。完整代码、字段和限制见 [HTTP 响应契约](../HTTP_RESPONSES.md)。

<a id="cache_purge_background_queue"></a>

## `cache_purge_background_queue`

```
Syntax:  cache_purge_background_queue on | off;
Default: off
Context: http
```

启用通配符与 `purge_all` 的延后处理。入队或合并到相同的等待／运行中任务后，返回 `202 Accepted`。不影响精确键清理。

此开关控制传统通配符／全量清理。绑定 `cache_purge_key` 后始终使用延迟物理清理并返回表示逻辑完成的 `200`，即使此开关为 off。

队列满或任务分配失败时，请求保持打开直到接纳成功，等待期间不进行目录遍历。重复的等待／运行中任务即使满容量也可接纳。如果无法分配请求所需的小型等待状态，则返回 `500`。断连 cleanup 会取消定时器并减少等待计数。

此开关和 `cache_purge_vary_aware` 使用最后一次声明的值，无效值会被拒绝。`cache_purge_legacy_status` 已废弃且被忽略。线程与生命周期见[执行模型](../ARCHITECTURE.md#execution-model)。

<a id="cache_purge_queue_size"></a>

## `cache_purge_queue_size`

```
Syntax:  cache_purge_queue_size <number>;
Default: 1024
Minimum: 1
Context: http
```

所有缓存路径合计的未完成任务上限。等待中与已分配任务均占容量。重复请求共用一次分配，重跑保留同一内存与配额；不同任务等待空闲配额。

配置后台处理或状态端点后便会创建共享区。即使取整后的共享区大小相同，容量变更仍需重启。reload 拒绝调整大小，以保留已接纳工作。增加缓存根目录也可能需要更多共享区内存并要求重启。若工作必须完成，应先排空等待中和活动任务。

声明命名空间也会创建任务队列。

共享区大小包含任务存储、路径元数据及按缓存行对齐的 worker 指标，取决于构建和缓存路径数，见[内存计算](../OPERATIONS.md#memory-sizing)。

<a id="cache_purge_thread_pool"></a>

## `cache_purge_thread_pool`

```
Syntax:  cache_purge_thread_pool <name>;
Default: default
Context: http, server, location
```

按普通继承规则为已接纳的后台任务选择执行池。例如：

```nginx
thread_pool purge_io threads=2 max_queue=128;
http {
    cache_purge_background_queue on;
    cache_purge_thread_pool purge_io;
}
```

NGINX 验证命名池，并通过原生任务事件交付完成通知。模块不复制私有线程池布局，也不另建完成队列。支持线程时，自定义名称的池必须存在。不支持线程或运行于 Windows 时也接受此指令，但采用有预算限制的事件循环分片。所选池满只延迟执行，不会将 I/O 移回事件循环。独立池会增加线程栈和上下文切换开销。

<a id="cache_purge_batch_size"></a>

## `cache_purge_batch_size`

```
Syntax:  cache_purge_batch_size <number>;
Default: 10
Minimum: 1
Maximum: 64
Context: http
```

每个 worker 在限速暂停之间处理的最大任务数。进度跨遍历分片和线程完成回调保留。空队列结束当前批次。大于 64 的值会警告并限制为 64，0 会被拒绝。

此项控制任务数，而非文件数或回调时长。较小值增加任务之间的暂停，不会中断正在执行的线程遍历。调整磁盘负载时与 `cache_purge_throttle_ms` 配合使用。

<a id="cache_purge_throttle_ms"></a>

## `cache_purge_throttle_ms`

```
Syntax:  cache_purge_throttle_ms <time>;
Default: 10ms
Minimum: 1ms
Context: http
```

后台任务批次间的延迟。接受 `10ms`、`500ms`、`1s`，以及带引号的组合值，如 `"2s 500ms"`。无单位整数表示毫秒，因此 `10` 等同于 `10ms`。无单位会产生配置警告；显式单位可避免该警告。

空闲 worker 在该间隔的十倍之后再次检查。未完成分片及互斥锁重试使用 1 ms 定时器。延迟是最小调度间隔，不是完成期限。0 及超过平台安全定时范围的值会被拒绝。

准入、线程池压力和延迟重试使用 10 ms 轮询。

<a id="cache_purge_queue_status"></a>

## `cache_purge_queue_status`

```
Syntax:  cache_purge_queue_status <cache_path>;
Default: not configured
Context: location
```

为 GET/HEAD 提供带 `Cache-Control: no-store` 的 JSON 快照。路径必须指向已配置的缓存根；未知路径会导致配置加载失败，即使后台处理关闭也一样。请限制端点访问：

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

`queue` 描述所有缓存路径共用的队列：

| 字段 | 类型／单位 | 含义 |
|---|---|---|
| `size` | 整数／任务 | 等待 worker 领取的任务 |
| `running` | 整数／任务 | 已分配任务，包括等待线程池的任务 |
| `max_size` | 整数／任务 | 等待与已分配任务的总容量 |
| `wait_time` | 整数／毫秒 | 最老待处理任务的年龄，空队列为 0 |
| `full` | 布尔值 | 采样到的等待与已分配任务之和是否达到容量 |

`cache` 描述此 location 选中的缓存根：

| 字段 | 类型／单位 | 含义 |
|---|---|---|
| `pending.total` | 整数／任务 | 此缓存的待处理任务 |
| `pending.full` | 整数／任务 | 等待中的 `purge_all`，包含在 `pending.total` 内 |
| `active` | 整数／任务 | 已分配且尚未完成结果记账的任务 |
| `requests.overflow` | 整数／请求 | 进入接纳等待的请求，包括锁竞争和分配压力 |
| `requests.deduplicated` | 整数／请求 | 合并到等待或运行中工作的请求 |
| `requests.waiting` | 整数／请求 | 此缓存当前等待接纳的请求 |
| `files.deleted` | 整数／文件 | 每轮结束时上报的成功后台 unlink |
| `files.errors` | 整数／错误 | 除文件已不存在外的后台 unlink 失败 |
| `files.bytes` | 整数／字节 | 成功 unlink 文件的估算逻辑大小 |
| `responses.hit`, `responses.miss` | 整数／主请求 | 在 log phase 观察到的核心 HIT 与 MISS 判定 |
| `responses.hit_ratio` | 数值／0..1 | HIT / (HIT + MISS)，两者均未观察到时为 0 |
| `responses.by_class.<name>.hit`, `.miss` | 整数／主请求 | 被分类为 `<name>` 的请求的 HIT/MISS 判定；属于总计数的子集 |
| `responses.by_class.<name>.hit_ratio` | 数值／0..1 | 该类别的 HIT / (HIT + MISS)，无观测时为 0 |
| `logical.invalidations` | 整数／决定数 | 已发布的 generation 失效，包括重复请求和 REFRESH 决定 |
| `cleanup.scan_errors` | 整数／错误数 | 后台元数据、打开、读取、关闭或分配错误 |
| `cleanup.retries` | 整数／扫描次数 | 因清理失败而安排的额外扫描 |
| `cleanup.exhausted` | 整数／任务数 | 三次重试失败后终止的清理任务 |

`namespaces` 返回已配置的 `cache_purge_namespace`，不受当前 location 所选缓存的限制：使用同一命名空间的所有缓存路径共享 generation 状态。每个条目都在持有对应命名空间锁时复制。各条目分别采样，因此整个列表不是同一时刻的全局快照。

| 字段 | 类型／单位 | 含义 |
|---|---|---|
| `name` | 字符串 | 缓存键前缀 `p4:<name>:` 中的命名空间名称 |
| `epoch` | 字符串／10 位数字 | 运行中命名空间状态的 epoch；干净且可信的重启后保持不变，否则轮换 |
| `baseline` | 字符串／16 位小写十六进制数 | 未被规则提升的键的 generation；整个命名空间失效时将其设为 `serial` |
| `serial` | 字符串／16 位小写十六进制数 | 从 1 开始的序列号，在本 epoch 内每次发布失效时递增 |
| `committed_serial` | 字符串／16 位小写十六进制数 | 在 active 命名空间中仅在证据"响亮"时出现，在 `degraded` 或 `disabled` 条目中始终出现（见下文）：最后一次完全提交的失效的序列号；该值落后于 `serial` 或有变更在进行时，快照拒绝发布干净状态，因此被中断的变更绝不会藏在一个干净租约之后 |
| `mutation_in_progress` | 布尔值 | 在 active 命名空间中仅在证据"响亮"时出现，在 `degraded` 或 `disabled` 条目中始终出现（见下文）：某次失效处于其持久变更步骤之间时为 `true`；命名空间继续服务，但在变更提交之前任何快照都不能发布干净状态 |
| `poisoned` | 布尔值 | 在 active 命名空间中仅在证据"响亮"时出现，在 `degraded` 或 `disabled` 条目中始终出现（见下文）：最终关闭快照发现未完成的变更（变更者已死）后为 `true`：本次运行的所有快照都拒绝发布干净状态，下次启动改为轮换 |
| `full` | 整数／事件 | 导致命名空间重置的规则分配失败次数；非零表示 `cache_purge_namespace` 已耗尽 |
| `rules` | 布尔值 | 存在精确匹配或前缀规则时为 `true`；整个命名空间失效会清除这些规则，包括共享内存不足导致失效范围扩大时 |
| `persistence` | 字符串 | 仅在运行并非完全持久化时出现：`degraded` 表示非持久运行（内存 epoch），`disabled` 表示关闭缓存并把每个请求直通源站 |
| `degraded_reason` | 字符串 | 与 `persistence` 一起出现：`same-uid`（master 与 worker 同一 UID；仅在 lineage 记录可撤销时为非持久，否则缓存被禁用）、`state-directory`（状态目录、脏标记或 epoch 标记无法创建、验证或证明已持久化）、`state-lock`（没有 OFD 锁后端，或锁文件不是可信的普通文件）、`lock-contention`（另一个存活的 master 持有状态锁；缓存被禁用）、`snapshot-io`（已通过租约和 lineage 检查的快照在解析进内存时发生内存分配失败）、`no-entropy`（操作系统 CSPRNG 不可用；缓存被禁用）、`watchdog`（无法创建或重启关闭看门狗；本次运行不进行任何快照）、`parent-directory`（lineage 父目录不是 master 私有；缓存被禁用）、`control-directory`（无法在控制目录发布运行中的恢复租约；缓存被禁用）。参见[降级和禁用模式](#namespace-degraded-and-disabled-modes) |

`baseline` 和 `serial` 与缓存键中的 generation 采用相同的固定宽度，可按字符串比较。三个变更证据字段只在 active 命名空间中、且只会重复健康默认值（完全提交的命名空间）时才省略；只要有一个为 `true`、有变更在进行，或 `committed_serial` 落后于 `serial`，它们就会出现。每个 `degraded` 或 `disabled` 条目都始终带这三个字段，连同 `persistence` 和 `degraded_reason`，即使取的是健康值，因此在这样的条目里它们单纯出现并不说明什么。列表因响应容量而截断时，`namespaces_complete` 为 `false`。已返回的条目仍可使用，缺失的命名空间应视为未知。参见[在 generation 模式下读取缓存文件](OPERATIONS.zh-CN.md#reading-cache-files)。

`pending.full` 统计全缓存操作；键为 `*` 的通配符仍是独立操作类型。`active` 包括线程池等待者。活动任务不计入 `queue.size` 和 `pending.total`，但占用接纳容量。

合并命名空间扫描时，`pending.full` 沿用首个任务的分类。REFRESH 扫描／探测不计入 PURGE 队列深度或删除错误计数。延迟重试轮转后，`wait_time` 可能只是采样到的队头等待时间，而非最长等待时间。

每个进程槽位只有一个事件循环写者，起始地址与步长均按缓存行对齐。线程通过完成事件返回结果。状态读取者不获取队列锁，也不执行原子 fetch-add，包括加 0 的操作。64 位构建使用对齐的普通 volatile 读写访问计数器。32 位构建通过有重试上限的序列检查保护 64 位读取；此时，正在写入的分片可能从某次采样中略过。字段是近似值，并非跨 worker 事务。接纳决策始终使用锁内控制状态，不使用监控数值。

累积计数器达到无符号 64 位最大值后饱和，普通 reload 后保留，重启时重置。等待量随请求 cleanup 更新。同步操作和核心缓存管理器的删除不计入后台 删除总数。字节数是文件长度估计，不代表文件系统块数或已释放磁盘空间；仍打开的读取者及并发写入都可能影响结果。已完成的部分遍历会计入，但崩溃 worker 的结果可能缺失。这些指标不是审计日志。

HIT/MISS 只统计有原生缓存判定的主请求。没有 upstream、缓存状态 0，以及 BYPASS、EXPIRED、STALE、UPDATING、REVALIDATED 都不进入该比率。普通非缓存请求不算 MISS。即使后台清理关闭，仅监控也能创建 SHM 区。32 位系统上的队列年龄适用于约 24.9 天以内的间隔；带符号时间差为负时报告 0。

## `cache_purge_traffic_class`

```
Syntax:  cache_purge_traffic_class $variable name [name [name]];
Default: not configured
Context: http
```

按流量类别拆分 `responses.hit` 和 `responses.miss` 计数。每个参与统计的主请求都会在 log phase 刷新并读取变量，因此 `$upstream_http_*` 等不可缓存变量会使用收到 upstream 响应头之后的值。分类可由 `map`、`geo`、请求头或客户端地址等变量完成。

不匹配任何名称的值只计入总数。因此，各类别计数始终是 `responses.hit` 和 `responses.miss` 的子集。匹配要求完全相同且区分大小写；只有具有原生 HIT 或 MISS 缓存判定的主请求才会计数。

第一个参数必须是单个变量（`$variable` 或 `${variable}`）。名称长度为 1–32 个字符，必须唯一，且只能包含字母、数字、`_` 和 `-`。该指令只能配置一次，最多接受三个名称。若没有 `cache_purge_queue_status` location，则记录警告。

共享内存区在 reload 之间保留三个类别槽位。调整名称顺序或删除名称不会将计数转移给其他名称。需要第四个不同名称的 reload 会被拒绝；`nginx -t` 不会检查此限制。完整重启 NGINX 才会释放槽位。
<a id="cache_purge_legacy_status"></a>

## `cache_purge_legacy_status`

```
Syntax:  cache_purge_legacy_status on | off;
Default: — (obsolete; ignored)
Context: http
```

此指令已废弃，仅为配置迁移而保留。`on` 和 `off` 都会产生警告且被忽略，请删除该指令；无效值仍会被拒绝。同步操作没有匹配项时返回 `200 no_match`，接受物理清理时返回 `202 accepted`，发布代际失效时返回 `200 invalidated`。不再支持切换 `412`/`404`。参见 [HTTP 响应契约](../HTTP_RESPONSES.md)。

<a id="cache_purge_vary_aware"></a>

## `cache_purge_vary_aware`

```
Syntax:  cache_purge_vary_aware on | off;
Default: off
Context: http
```

开启后，成功的精确键清理在删除主文件之后遍历缓存目录，删除剩余的、含相同 `KEY:` 字符串的文件。这样可覆盖保存在不同文件路径、但共享同一逻辑键的 `Vary` 和 `gzip_vary` 变体。会检查键后紧接的字节必须为 `\n`，避免误匹配只有共同前缀的其他键。

默认关闭，因为每次精确清理都会增加一次完整目录遍历。存在多个 `Vary`/`gzip_vary` 表示时可启用。即使主条目已不存在，也会遍历并清理变体。通配符和 `purge_all` 已覆盖变体。精确 Vary 键区分大小写，最多 511 字节；超长键在删除任何文件前返回 `400 invalid_selector`。

generation 失效无需此选项即可覆盖逻辑键的全部表示。

<a id="cache_purge_namespace"></a>

## `cache_purge_namespace`

```text
Syntax:  cache_purge_namespace <name> <size> <state-directory>;
Default: none
Context: http
```

将共享失效规则的逻辑键分组。必须先声明命名空间，再在 `cache_purge_key` 中使用。名称为 1–32 个 ASCII 字母、数字、`_` 或 `-`；共享内存大小至少为八个系统内存页，这块内存与清理队列分开分配，声明命名空间的同时也会创建任务队列。每个命名空间必须使用独立的状态目录：配置阶段拒绝重复的路径拼写；两个命名空间若解析到同一目录（例如通过符号链接或 bind mount），启动会回滚并中止。修改大小、路径或名称，或增删命名空间，都需要完全重启；尝试此类变更的 reload 会被拒绝，旧配置继续服务。

状态目录用于跨重启保留命名空间的 epoch 和规则，但只有在 master 能够信任它时才会使用；参见[信任要求](#namespace-trust-requirements)与[降级和禁用模式](#namespace-degraded-and-disabled-modes)。重启契约本身见[generation 键失效](OPERATIONS.zh-CN.md#generation-invalidation)。

<a id="namespace-state-directory-layout"></a>

### 状态目录布局

路径在配置阶段规范化：重复的分隔符合并，末尾分隔符去除，含 `.` 或 `..` 的路径被拒绝，因此 lineage 记录始终是状态目录的真正同级文件。POSIX 上，目录缺失时由 master 以 `0700` 模式创建，并且不会登记到 NGINX 交给 worker 用户创建的路径列表中；Windows 上则通过 NGINX 路径创建。

| 文件 | 属主与权限 | 用途 |
|---|---|---|
| `<state-directory>/` | master，`0700` | 目录；其中的每个文件都相对 master 启动时验证过的描述符访问 |
| `<state-directory>/<hex(name)>.state` | master，`0600` | epoch、计数器和规则的快照；文件名是命名空间名称的十六进制编码 |
| `<state-directory>/<hex(name)>.running` | master，`0600` | 脏标记：运行期间存在，或上次未干净关闭时残留 |
| `<state-directory>/<10 位十进制数字>` | master，`0600` | epoch 标记；新 epoch 使用前以 `O_EXCL` 创建并 fsync |
| `<state-directory>/.lock` | master，`0600` | 由存活 master 持有的 Linux open-file-description 写锁 |
| `<state-directory>.p4-lineage` | master，`0600` | 位于父目录中的可信侧 lineage 记录 |
| `/var/lib/ngx-cache-purge/<状态路径的 sha1 十六进制>.lease` | master，`0600` | 模块控制目录中预提交的恢复租约 |

状态目录之外的这两个文件不经过该描述符访问。lineage 记录按绝对路径打开，但只在状态目录的父目录通过 master 私有检查之后，带 `O_NOFOLLOW`，并用 `fstat` 校验（归 master 所有的单链接普通文件，组和其他用户无任何权限，记录长度精确一致）。租约在控制目录通过信任检查之后以同样的方式保护。

控制目录 `/var/lib/ngx-cache-purge` 在首次使用时以 `0700` 模式创建，独立于状态目录，必须位于 master 的本机。状态目录应放在缓存和临时目录之外，并在缓存可能存在期间保留。尤其要保留 epoch 标记文件：正是它们阻止之后的冷启动再次抽到旧缓存文件仍携带的 epoch。

<a id="namespace-trust-requirements"></a>

### 信任要求

信任由启动时的实际权限决定，从不依据 "rootless" 之类的标签：

- **不同的用户。** master 与 worker 必须以不同用户运行。非 root 的 master 无法切换用户，因此其 worker 总是与它同 UID；使用 `user root` 的 root master 同样如此。同 UID 部署下，worker 可以伪造快照、epoch 标记及其校验和，因此命名空间从不恢复也不发布快照。只有在可信 lineage 记录能够被撤销时——即状态目录的父目录为 master 私有时——它才以非持久方式运行（内存中的新随机 epoch，失效仍在内存中生效，不写入任何可恢复的状态）；否则缓存被禁用、请求直通。两种情况下原因都是 `same-uid`，`persistence` 为 `"degraded"` 或 `"disabled"`。没有可以选择加入的开关。
- **状态目录。** 归运行 master 的用户所有，组和其他用户不可写。master 打开目录时不跟随符号链接，记录设备号和 inode，并把之后对其文件的所有操作都锚定到该描述符；其他权限位会被收紧为 `0700`。违反时命名空间降级（`state-directory`）；修正属主和权限后重启。旧版本遗留为 worker 用户所有的目录必须一次性归还给 master 用户，例如 `chown <master-user> <state-directory> && chmod 0700 <state-directory>`。会重新映射属主的挂载卷必须向 master 显示与 master 用户一致的属主。
- **父目录。** 状态目录的父目录存放 lineage 记录，其自身必须归 master 所有，且组和其他用户不可写。否则自动恢复永远无法撤销，命名空间缓存将被禁用（`parent-directory`），而不是继续提供无法信任的状态。
- **控制目录。** `/var/lib/ngx-cache-purge` 及其父目录必须归 master 所有，且组和其他用户不可写。运行实例在接受第一次变更之前必须先在那里发布 RUNNING 租约；做不到时缓存被禁用（`control-directory`）。
- **锁文件。** `.lock` 必须是归 master 所有的普通文件，没有硬链接，组和其他用户无任何权限；否则命名空间降级（`state-lock`）。
- **祖先目录。** 控制路径、状态路径、它们的父目录以及所有相关祖先，在缓存的整个生命周期内都必须保持不可被攻击者写入。被完全控制的普通 worker 不得有任何写入它们的途径。
- **共享内存中的规则。** epoch、generation 计数器和规则 trie 位于每个 worker 都可写的共享内存中。master 在关闭时原样把它们写入快照，无法区分合法的 PURGE 与被攻陷的 worker 所做的修改，因此上述要求保护的是持久化文件，而不是其内容。worker 被攻陷后必须重置状态（参见[迁移](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)）；否则下一次干净关闭会把 worker 的修改持久化，下一次启动会把它当作可信状态恢复。

代码会拒绝当前不可信的路径，并以降级或禁用方式继续服务。它不检测历史回滚：由 master 等价攻击者重写的快照与记录对，或在假设边界之外被整体回滚的状态，都不会被发现，权限看起来正常后自动恢复会重新信任该路径。因此修复权限不是恢复程序；发生此类违规后必须重置状态或配置一个全新的状态路径（参见[迁移](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)）。不可回滚的信任锚点不在本模块范围内。

<a id="namespace-degraded-and-disabled-modes"></a>

### 降级和禁用模式

持久化问题绝不会让 NGINX 停止，只有一个狭窄的例外，而它并非持久化问题：为看门狗阻塞信号之后若无法恢复 master 信号掩码，进程会记录 `[emerg]` 并以状态 2 退出（参见[运维指南](OPERATIONS.zh-CN.md#shutdown-early-and-final-snapshots)）。每个命名空间在[状态响应](#cache_purge_queue_status)中报告自己的模式：健康的命名空间两个字段都不显示；否则 `persistence` 为 `degraded` 或 `disabled`，`degraded_reason` 指出原因。

| `degraded_reason` | 触发条件 | 效果 |
|---|---|---|
| `same-uid` | master 与 worker 同一 UID | 从不恢复也不发布快照；lineage 记录可撤销时以内存中的新 epoch 非持久运行，否则缓存被禁用且原因不变 |
| `state-directory` | 状态目录无法创建或打开、不是目录、属主或权限错误；或脏标记、epoch 标记无法创建或无法证明已持久化 | 非持久；标记无法证明已持久化时缓存被禁用 |
| `state-lock` | 平台没有 OFD 锁后端，或锁文件不是可信的、归 master 所有的单链接普通文件 | 非持久。Windows 构建从不报告此原因：其预检和锁步骤被编译掉，命名空间显示为 active 却从不恢复（参见[平台范围](OPERATIONS.zh-CN.md#trust-model)） |
| `lock-contention` | 另一个存活的 master 持有状态锁（二进制升级、第二个容器） | 缓存在该 master 的整个生命周期内被禁用；请求直通；只有完整重启才会重新启用（参见[迁移](MIGRATION.zh-CN.md#binary-upgrade)） |
| `no-entropy` | 操作系统 CSPRNG 没有给出随机数 | 缓存被禁用；请求直通 |
| `parent-directory` | 状态目录的父目录不是 master 私有 | 缓存被禁用；请求直通；会尽力留下脏标记，使之后仅修复权限也无法恢复旧快照 |
| `control-directory` | 无法在控制目录发布 RUNNING 租约 | 缓存被禁用；请求直通 |
| `snapshot-io` | 已通过租约和 lineage 检查的快照在解析进内存时发生内存分配失败 | 非持久。未通过链接、属主、权限、长度、格式或校验和检查的快照会改为以 `[warn]` 拒绝并冷启动，不产生此原因；该原因没有测试覆盖 |
| `watchdog` | 无法创建或重启关闭看门狗 | 非持久：提前和最终快照都不再进行，下次启动为冷启动；无法撤销 lineage 记录时改为缓存被禁用 |

启动时或运行时降级得到的每个 `degraded` 结果，在命名空间开始服务之前都要经过同一个撤销步骤：运行实例污染 lineage 记录；做不到时——状态目录的父目录不是 master 私有，或记录无法写入——改为禁用缓存，原因保持不变。因此 `same-uid`、`watchdog` 以及其他每个降级原因也都可能以 `persistence: "disabled"` 出现。`degraded` 模式下命名空间在内存中服务和失效：PURGE 与 REFRESH 继续工作，不进行任何快照，下次启动为冷启动。`disabled` 模式下命名空间缓存被关闭：模块会把 `$cache_purge_namespace_bypass` 加入每个绑定了命名空间且启用了缓存的 location 的 `proxy_cache_bypass` 和 `proxy_cache_no_cache`（以及 FastCGI、SCGI、uWSGI 的对应指令），该变量只在命名空间被禁用时为 `1`，此时每个请求都直通源站，不读写缓存条目。PURGE 与 REFRESH 返回 `500 cache_unavailable`。在 nginx 重启之前，源站会看到所有请求。启动时决定的模式在整个运行期间保持不变，包括跨 reload：reload 从不重新评估环境，因此同 UID、目录不可信或无随机数的命名空间保持其模式、原因和内存 epoch，直到完全重启才会重新决定，期间不会恢复快照写入或缓存。

<a id="namespace-restore-rotation-and-reset"></a>

### 恢复、轮换与重置

启动时，master 只有在以下条件全部成立时才恢复 `<hex(name)>.state`：不存在脏标记；控制目录中的 CLEAN 租约精确指向该状态路径、epoch、serial 和 baseline；父目录为 master 私有；快照和 lineage 记录都是归 master 所有的单链接普通文件，组和其他用户无权限；记录中对完整快照的 SHA-1 摘要及其头部字段匹配；并且在触碰任何共享状态之前，快照已通过完整格式校验并载入私有临时模型。任何违反——即使重算了 CRC32——都会被点名拒绝，以新 epoch 冷启动，绝不部分恢复。否则命名空间冷启动、继续服务，并记录一条指明运维恢复方式的 `[warn]`。脏标记意味着上一次运行没有提交：epoch 轮换，所有既有缓存条目都不可达，已失效条目仍不可达。当两个独占 epoch 候选都与既有标记冲突时，缓存被禁用，而不是在冲突的 epoch 下缓存。

快照用 CRC32 检测损坏，但不能检测伪造；lineage 记录的 SHA-1 绑定完整快照，因此在记录可信时替换正文无法通过。两者都不是针对同 UID 写入者的身份认证：该部署从不持久化，master 等价的攻击者位于边界之外。降级运行在提供服务前通过污染 lineage 记录来撤销自动恢复（被污染的记录永远不会授权恢复）；做不到时缓存被禁用。模块从不删除快照或 lineage 记录。

重置边界是统一的：只删除状态文件或只删除租约，都不会恢复旧快照（被拒绝的运行冷启动，并在自己干净提交后恢复暖重启）；同时删除状态文件和租约记录，或配置一个全新的状态路径，则立即重置一切。操作步骤见[迁移](MIGRATION.zh-CN.md#resetting-and-recovering-namespace-state)。

### 关闭

重启契约记录在[运维](OPERATIONS.zh-CN.md#the-clean-restart-contract)中：前台 master 或单进程模式下的有界尽力提前快照、master 退出时的最终快照，以及对任意 SIGKILL 不作任何承诺。`nginx -t` 和 `nginx -T` 只验证配置：不锁定、恢复、轮换、创建或删除任何状态，也不启动看门狗。

快照中的规则放不进配置的共享区时，命名空间保持持久化，epoch 轮换使所有既有缓存条目失效，并记录 `[alert]`；请增大 `cache_purge_namespace` 并重启 nginx。运行时规则分配失败会重置命名空间并返回 `507 namespace_full`（REFRESH 为 `refresh_namespace_full`）。

<a id="cache_purge_key"></a>

## `cache_purge_key`

```text
Syntax:  cache_purge_key <namespace> "<logical-key-expression>";
Default: none; inherited when configured
Context: http, server, location
```

将 location 绑定到已有命名空间并提供 `$cache_purge_key`。将完整的 `proxy_cache_key`、`fastcgi_cache_key`、`scgi_cache_key` 或 `uwsgi_cache_key` 设为此变量，对应的独立 PURGE location 也必须如此。若展开后的原生键与生成键不同，PURGE 返回 `500`，不会声称完成严格失效。逻辑表达式中不要引用 `$cache_purge_key` 自身。逻辑键最大 8096 字节。表达式展开为空字符串的 PURGE（例如缺少参数的 `"$arg_v"`）会被 `400 empty_selector` 拒绝；只有 `*` 和 `purge_all` 才能选择整个命名空间。表达式为空的所有请求还会共用同一个缓存条目，因此请在表达式中包含 URI 等非空部分。若其他 location 需要传统语义，仅绑定参与的 location；没有用于取消继承绑定的 `off` 形式。

<a id="proxy_cache_refresh"></a>

## `proxy_cache_refresh`

```text
Syntax:  proxy_cache_refresh <zone> "<native-key-expression>";
Default: off
Context: location
```

创建仅接受主请求的显式 REFRESH 端点，其他方法返回 `405`。需要绑定 `cache_purge_key`，原生表达式使用 `$cache_purge_key`，并配置 refresh 探测配置。逻辑键选择精确键、末尾 `*` 的前缀，或用 `*` 选择此缓存路径中的整个命名空间。使用核心访问控制／认证保护此 location。REFRESH 仅支持代理缓存，PURGE 仍支持全部四种协议。

<a id="cache_purge_refresh_profile"></a>

## `cache_purge_refresh_profile`

```text
Syntax:  cache_purge_refresh_profile <internal-uri> <logical-key-prefix>;
Default: none
Context: location
```

将一个已知表示映射到固定的内部代理 location。从逻辑键移除大小写敏感的精确前缀后，必须得到以 `/` 开头的 origin URI；查询字符串与转义保留。模块不会猜测主机，也不会在键中搜索 `://`。目标必须启用 `internal`，关闭缓存及请求头／请求体转发，使用 HEAD、非空字面值 Host 和字面值表示头。两个条件头必须分别完整使用 `$cache_purge_refresh_etag` 与 `$cache_purge_refresh_last_modified`。`$cache_purge_refresh_uri` 向 `proxy_pass` 提供映射 URI。这三个无副作用变量仅在探测中有意义。preaccess 会检查目标及内部重定向。管理员必须确保映射指向与缓存键相同的 origin 表示；原生元数据不保存原请求头，因此 Vary 条目会跳过。

在探测 location 中设置 `proxy_intercept_errors off`；继承的错误拦截会被拒绝，防止 origin 错误被改写为触发失效的成功响应。

<a id="cache_purge_refresh_timeout"></a>

## `cache_purge_refresh_timeout`

```text
Syntax:  cache_purge_refresh_timeout <time>;
Default: 10s
Context: http, server, location
Range:   1ms .. 1h
```

限制 REFRESH 页中新扫描／探测的启动时间，包含等待 worker 扫描器的时间。到期后停止新工作并标记响应不完整。已运行的 HEAD 依赖核心 `proxy_connect_timeout`、`proxy_send_timeout` 和 `proxy_read_timeout` 完成，请显式设置它们。此值不是严格响应期限，也无法中断文件系统调用。断连或 graceful shutdown 会停止后续分派，并保留活动线程的存储直至原生完成回调。

<a id="cache_purge_refresh_batch"></a>

## `cache_purge_refresh_batch`

```text
Syntax:  cache_purge_refresh_batch <number>;
Default: 32
Context: http, server, location
Range:   1 .. 256
```

设置单个 REFRESH 页面在返回前最多收集多少个匹配条目。页面总是从缓存根目录开始扫描，因此覆盖大量条目的选择条件会被拆成多页，而每页都要重新遍历尚未完成的目录；批次越大，页数越少，重复遍历也越少。代价是单次请求的内存占用随批次线性增长。
