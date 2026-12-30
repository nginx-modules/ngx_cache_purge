# 模块组成

构建产物仍然是一个 NGINX 模块。其实现按职责拆分，源文件在 `config` 中显式列出。

| 文件 | 职责 |
|---|---|
| `ngx_cache_purge_module.c` | 模块注册、指令、配置与生命周期接线 |
| `ngx_cache_purge_handler.c` | HTTP 分派、访问检查、协议／缓存查找与精确清理 |
| `ngx_cache_purge_queue.c` | SHM 准入与去重、调度、worker 生命周期与状态指标 |
| `ngx_cache_purge_walk.c` | 有界目录遍历、原生缓存头校验、unlink 与 Vary 清理 |
| `ngx_cache_purge_invalidation.c` | 命名空间状态、generation 规则、缓存键绑定与失效 |
| `ngx_cache_purge_refresh.c` | 有界扫描、条件式 HEAD 子请求与续页 |
| `ngx_cache_purge_response.c` | HTTP 结果目录、响应头、转义与响应体 |
| `ngx_cache_purge.h` | 私有共享类型／契约与公共路径辅助函数 |
| `ngx_cache_purge_invalidation.h` | 私有失效接口 |
| `ngx_cache_purge_upstream.h` | 协议接口与版本相关的核心布局适配 |
| `ngx_cache_purge_posix.h`、`ngx_cache_purge_win32.h` | 平台文件系统操作 |

“Generation”指的是某个逻辑缓存键／命名空间的版本。提升该版本会让旧条目不可达，包括使用旧键的迟到写入。它只描述一种机制，并不覆盖 v4 的全部功能；该机制由失效组件负责。

私有头文件不构成第三方 ABI。拆分文件并不会消除对特定 NGINX 版本的缓存与协议结构的依赖；原生布局检查和边界构建用于覆盖这些依赖。

<a id="execution-ownership"></a>

## 缓存键不变量

上游模块构建原生缓存键时，`$cache_purge_key` 是一个全函数：它返回 generation 键（`p4:<namespace>:<epoch>:<generation>:<logical key>`）或隔离键（quarantine key），不会在该阶段失败。原因是 nginx 会把变量处理器返回失败的变量展开为空字符串；所有此类请求随后共用同一个空键，而且该键无法通过任何失效操作触达。可能的失败原因包括逻辑键超长、逻辑表达式引用 `$cache_purge_key` 自身、内存耗尽，或在未绑定 `cache_purge_key` 的 location 中使用此变量。

这一阶段可通过核心状态识别：`ngx_http_upstream_cache()` 创建 `r->cache`，调用 `u->create_key()`，之后才附加 cache zone。因此，从 NGINX 1.7.9 起，只有在 `create_key()` 内部才会出现 `r->cache` 已设置而 `file_cache` 尚未设置的状态；PURGE 则在设置 `r->cache` 之前计算自己的键。在其他位置（日志格式、响应头、条件判断等）使用该变量时，它仍保持原有结果：不可用的键展开为空值，可用的键则是 generation 键，而且不会记录日志。若在这些位置返回隔离键，NUL 字节可能进入请求或响应头，worker nonce 也可能泄漏到日志中。

隔离键格式为 `p4::<NUL><nonce><pid>.<sequence>`：PID 使用 10 位十进制数，序列号使用 16 位十六进制数，因此隔离键固定为 48 字节。`p4::` 不可能成为 generation 键的前缀，因为命名空间名称不能为空。NGINX 会拒绝路径、请求头和 Cookie 中的 NUL 字节；`$arg_*` 会保留其百分号编码形式，因此只有原始请求体构建出的键才能包含该标记。PID 与每个 worker 独立的序列号确保存活请求之间不重复。nonce 为 16 位十六进制数，worker 启动时优先从 `/dev/urandom` 获取；不可用时使用 `random()`、PID 和时间生成较弱的替代值。nonce 用于保护读取路径：cache zone 的生命周期可能跨越进程，而旧版本在过滤器启用前写入的 `p4::<NUL>` 加上可猜测的 PID 和计数器，不应被新请求命中。键长度必须固定，因为 NGINX 会先计算 complex value 的空间再复制；引用该变量的 `map` 可能在两个阶段之间重新求值。长度增长一个数字时，未进行复制长度检查的 NGINX（例如 1.30.0）可能发生越界写入，带检查的版本则可能以 `no buffer space in script copy` 使请求失败。请求池分配失败时，键会写入每个 worker 自己的缓冲区；complex value 会在 worker 处理其他内容之前复制它，后续重新求值写入的仍是相同长度。共享的回退键并不安全，因为错误响应可能在响应头过滤器运行前就被存储。

对于隔离请求，“不存储”表示不会写入响应文件。NGINX 在响应头过滤器执行后才决定是否存储响应（`ngx_http_upstream_send_response()` 会先调用 `ngx_http_send_header()`），因此本模块的 header filter 会清除 `upstream->cacheable`，由核心释放 cache node 并丢弃临时文件。过滤器不保存逐请求状态：只要请求的任一原生键在任何位置包含隔离前缀，就拒绝存储响应。这也覆盖包装 `$cache_purge_key` 的键表达式（例如 `"$scheme$cache_purge_key"`）、自引用的逻辑键以及仅含标记的回退键；内部重定向前发生的失败也不会污染后续 location。代价是：在加载此模块的 NGINX 实例中，任何包含该前缀的键都会被禁止存储，不受 location 影响。实际情况下，只有原始请求体或其他二进制值构建的键才可能包含它。

过滤器由每个 worker 在 `init_process` 中链接，而不是在 `postconfiguration` 中链接：普通 HTTP 类型模块的初始化早于 `ngx_http_header_filter_module`，后者的 `postconfiguration` 会覆盖过滤器链顶端。将模块注册为 `HTTP_AUX_FILTER` 又会改变 `ngx_modules[]` 中所有阶段处理器的位置。在 master 中通过 `init_module` 链接也不够：reload 若在 `postconfiguration` 后失败，失败配置留下的过滤器指针可能被重生的 worker 使用，而该 worker 并未正确运行过滤器。关闭 master 进程（`master_process off`）时，则由 `init_module` 完成链接。

在单进程模式下，如果检测到失败的 reload 重置了过滤器链，变量 getter 也会延迟重新链接过滤器。链接辅助函数具备幂等性，因此不会重复插入过滤器。

限制：在 `u->create_key()` 与 `ngx_http_file_cache_open()` 之间，NGINX 没有可供变量处理器跳过缓存查找的钩子。因此，读取路径依赖于没有其他请求存储隔离键，而不是依赖跳过查找。过滤器运行期间写入的条目不会包含该前缀；此前其他版本写入的条目也无法猜中 nonce。上游 finalizer（例如针对 502 或 504 的 `proxy_cache_valid`）以及 `proxy_intercept_errors` 会在 header filter 运行前把错误状态写入 keys zone；这些节点使用每个请求唯一的键，因此不会被其他请求命中。如果攻击者能从 worker 内存中读取 nonce，这一保证不再成立。新增的不可用键原因只需返回隔离键，存储侧无需修改。

测试入口：使用 `-DNGX_HTTP_CACHE_PURGE_FAULT_QUARANTINE_ALLOC=1` 构建，会使隔离键分配按需失败，从而触发每 worker 缓冲区回退路径。该宏默认关闭，不会影响普通构建；`t/purge_runtime.t` 会从 `nginx -V` 读取构建标志，并对该路径执行相同断言。

## 执行所有权

worker 负责 HTTP 请求与完成回调。共享队列独立于提交请求，负责已接纳的物理清理任务。可选的核线程池执行文件系统操作；事件循环回调发布结果并释放准入额度。没有可用线程池时，增量执行使用有界遍历步进。REFRESH 只在事件循环中执行 HTTP 子请求。

NGINX 1.7.11 引入了线程池，但其 `epoll` 通知在安装回调之前就写出唤醒事件，worker 可能观察到空回调。该顺序在 NGINX 1.7.12 中修正。在受影响的早期 epoll 构建上，本模块会告警并对 purge/REFRESH I/O 使用增量执行。该回退不会修复旧核心线程池 API 的其他使用者。兼容性矩阵同时覆盖 1.7.11 的回退路径与 1.7.12 的线程池路径。

<a id="native-cache-loader"></a>

## 原生缓存加载器

当前设计在冷启动时不需要重建文件系统的标签索引。generation 规则与命名空间 epoch 无需在开始服务前发现每一个缓存文件。因此，复用原生缓存加载器并不会取代本实现中的任何启动引导流程。

若将来引入持久化的文件到标签索引，可以在原生加载器遍历期间填充它，从而避免第二次目录遍历。这需要定义元数据格式和一个核心集成点：`ngx_http_file_cache_loader` 是内部回调，而不是对外暴露的逐文件模块钩子。仅仅包装该路径的加载器回调无法暴露每个被访问的文件。任何集成都必须保留原生的 manager/loader 数据与生命周期，包括 1.11.5 中 manager 回调单位的变化。该边界的测试夹具只是原型，不是生产可用的加载器后端。

相关核心实现：[`src/http/ngx_http_file_cache.c`](https://github.com/nginx/nginx/blob/master/src/http/ngx_http_file_cache.c)、[`src/event/modules/ngx_epoll_module.c`](https://github.com/nginx/nginx/blob/master/src/event/modules/ngx_epoll_module.c)，以及 [1.7.11](https://nginx.org/download/nginx-1.7.11.tar.gz) / [1.7.12](https://nginx.org/download/nginx-1.7.12.tar.gz) 源码归档。

<a id="execution-model"></a>

## 执行模型

一个**任务**是一次通配符或 `purge_all` 操作。一个**批次**是 worker 在限速暂停之前处理的任务数。一个**分片**是增量目录遍历中工作量有界的一步；一个任务可能需要许多分片。

启用 generation 键后，每个缓存路径与命名空间用一个物理扫描任务合并已接受的失效请求。REFRESH 页是独立 HTTP 操作，不属于 PURGE 队列任务。

| 请求和配置 | 文件遍历 | HTTP 完成时机 |
|---|---|---|
| 传统精确键，启用或未启用 Vary 匹配 | 请求 worker；Vary 增加一次目录遍历 | 操作结束后 |
| 通配符或 `purge_all`，后台队列关闭 | 请求 worker 同步遍历 | 遍历结束后 |
| 后台任务，使用所选线程池 | 每个 worker 同时最多一个线程池任务 | 接纳后返回 `202` |
| 后台任务，无可用线程池 | worker 事件循环增量分片 | 入队后返回 `202` |
| 队列容量或分配空间耗尽 | 请求等待接纳，不启动请求专属遍历 | 接纳后返回 `202` |
| generation PURGE，任意键形式 | 延迟扫描命名空间；请求内不打开或删除缓存文件 | 发布失效状态并入队后返回 `200 invalidated` |
| REFRESH 端点 | 有界扫描及最多 32 次串行 HEAD 探测 | 返回包含完成状态及续查字段的 `200` JSON |

未使用 generation 键的行描述传统行为。因容量等待的 generation 请求在获准后返回 `200`，不是 `202`。

一个增量分片最多执行 64 次目录迭代，或在观察到耗时达到 5 ms 时停止。跳过的条目与目录结束也计入预算。但该预算无法限制单次文件系统调用的耗时。

要将后台文件操作移到线程中，请使用 `--with-threads` 构建，并在 `http` 外部的 **main** 上下文定义核心线程池：

```nginx
thread_pool default threads=2;
```

`cache_purge_thread_pool <name>` 可在 `http`、`server` 或 `location` 中选择命名线程池，默认值为 `default`。引用 `default` 却没有显式声明时，NGINX 会以其标准参数创建该池。其他名称必须通过核心 `thread_pool` 声明。选择规则会继承；合并任务的执行池由第一个被接纳的请求决定。每个 worker 有自己的核心线程池。池满时保留任务的接纳配额，并在 10 ms 后重试投递，不会因此启动同步遍历。未编译线程支持、Windows、单进程模式，或 reload 后旧任务的池已被移除时，使用增量游标执行。

REFRESH 在所选线程池中为每个 worker 最多增加一个扫描任务。原生 HTTP 子请求在事件循环中运行，I/O 线程不访问它们的状态。

队列和索引的结构修改使用 slab 互斥锁。接纳与后台回调使用 trylock，忙时通过定时器重试。等待中**和运行中**的任务都保留在每个缓存路径的核心字符串 rbtree 中，通过完整键比较解决哈希冲突。该路径有 `Q` 个未完成任务时，索引操作为 `O(log Q)`；路径查找与已注册路径数量呈线性关系。等待与活动任务由原生 `ngx_queue_t` 链表管理。运行中操作的第一个重复请求安排一次重放，后续重复请求合并到该次重放。当前遍历结束后，重跑进入等待队列尾部，因此较晚的 PURGE 不会被默默丢弃。持续到来的新 PURGE 可能引发更多轮遍历。只有最终完成后才释放容量配额。文件操作与响应格式化在锁外执行。

rbtree 仅用于物理清理任务去重。generation 规则存储在独立 SHM 区域的有界字节 trie 中。命名空间扫描与传统键任务具有不同索引标识；REFRESH 的失效决定也进入同一清理流程。

队列已满或任务分配失败时，HTTP 请求通过 10 ms 重试定时器等待接纳，并使用核心的断连检测。请求及 cleanup 处理器保留在所属 worker，SHM 不保存请求指针。不会关闭 HTTP/2 或 HTTP/3 整条连接的读取。队列压力不会产生 429/503；已读入的短 PURGE 也不保证触发 TCP Zero Window。等待请求仍消耗内存与连接，请根据部署的连接预算使用核心超时和接纳策略。

已接纳任务在普通 reload 后保留键、池名称和临时路径保护设置。较新的重复请求会更新等待任务或下一次重跑的保护设置。禁止新的后台接纳不会丢弃已接纳工作。优雅退出的 worker 完成当前一轮后不再领取新任务。快速退出会将未完成的增量任务交回等待队列，不会在 exit hook 中完成整个文件遍历。已投递线程任务的生命周期由核心线程池销毁流程负责。

已分配任务由 PID 和槽位 epoch（slot epoch）标识：即使 PID 与槽位被复用，epoch 也能区分前后两任占用者。worker 每秒执行一轮恢复，最多检查 64 条活动记录，并将所有者已退出的任务重新入队。这可恢复失去所有者的任务分配，但不是事务日志。在共享链表或 slab 修改期间崩溃，仍可能破坏状态并需要重启。崩溃前刚执行的删除可能不进入指标。待处理任务和重跑需要存活的 worker；若要求完成，应在停止前排空。队列不持久化。

内部队列布局不是升级 ABI。更换为不同布局的构建时，需要完整重启；必要时先完成已接纳工作。同一构建的普通 reload 会复用共享区。

删除采用尽力而为语义。`202` 表示已接纳，不代表删除完成；遍历结束也不是缓存的原子快照。并发请求可能在遍历期间或之后创建缓存，文件错误会写入日志。通配符与全缓存遍历会 unlink 文件，但不会同步更新每个核心缓存节点。精确键和 Vary 操作会使匹配节点失效。

后台扫描失败后分别等待 100 ms、1 秒和 10 秒，最多重试三次。延迟任务保留去重记录和队列额度，但不阻止其他任务执行。新 PURGE 会重置重试窗口。耗尽次数后记录错误并移除任务；检查 `cleanup.exhausted`，修复存储问题后重试。物理清理失败不会撤销 generation 失效。文件已消失视为正常竞争，格式无效的文件会跳过，不会无限重试。

<a id="generation-invalidation"></a>
