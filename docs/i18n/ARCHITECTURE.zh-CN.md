# 模块组成

构建产物仍然是一个 NGINX 模块。其实现按职责拆分，源文件在 `config` 中显式列出。

| 文件 | 职责 |
|---|---|
| `ngx_cache_purge_module.c` | 模块注册、指令、配置与生命周期接线 |
| `ngx_cache_purge_handler.c` | HTTP 分派、访问检查、协议／缓存查找与精确清理 |
| `ngx_cache_purge_queue.c` | SHM 准入与去重、调度、worker 生命周期与状态指标 |
| `ngx_cache_purge_walk.c` | 有界目录遍历、原生缓存头校验、unlink 与 Vary 清理 |
| `ngx_cache_purge_invalidation.c` | 命名空间状态、generation 规则、缓存键绑定与失效，以及分阶段的持久化启动、快照、lineage 与租约 |
| `ngx_cache_purge_persistence.c` | master 自有的持久化注册表：跨 reload 的身份、阶段迁移、只关闭不释放的描述符弃用 |
| `ngx_cache_purge_refresh.c` | 有界扫描、条件式 HEAD 子请求与续页 |
| `ngx_cache_purge_response.c` | HTTP 结果目录、响应头、转义与响应体 |
| `ngx_cache_purge.h` | 私有共享类型／契约与公共路径辅助函数 |
| `ngx_cache_purge_invalidation.h` | 私有失效接口、持久化模式与降级原因 |
| `ngx_cache_purge_persistence.h` | 私有注册表条目、生命周期阶段与 OFD 锁后端守卫 |
| `ngx_cache_purge_upstream.h` | 协议接口与版本相关的核心布局适配 |
| `ngx_cache_purge_posix.h`、`ngx_cache_purge_win32.h` | 平台文件系统操作 |

“Generation”指的是某个逻辑缓存键／命名空间的版本。提升该版本会让旧条目不可达，包括使用旧键的迟到写入。它只描述一种机制，并不覆盖 v4 的全部功能；该机制由失效组件负责。

私有头文件不构成第三方 ABI。拆分文件并不会消除对特定 NGINX 版本的缓存与协议结构的依赖；原生布局检查和边界构建用于覆盖这些依赖。

<a id="execution-ownership"></a>

## 执行所有权

worker 负责 HTTP 请求与完成回调。共享队列独立于提交请求，负责已接纳的物理清理任务。可选的核线程池执行文件系统操作；事件循环回调发布结果并释放准入额度。没有可用线程池时，增量执行使用有界遍历步进。REFRESH 只在事件循环中执行 HTTP 子请求。

NGINX 1.7.11 引入了线程池，但其 `epoll` 通知在安装回调之前就写出唤醒事件，worker 可能观察到空回调。该顺序在 NGINX 1.7.12 中修正。在受影响的早期 epoll 构建上，本模块会告警并对 purge/REFRESH I/O 使用增量执行。该回退不会修复旧核心线程池 API 的其他使用者。兼容性矩阵同时覆盖 1.7.11 的回退路径与 1.7.12 的线程池路径。

<a id="native-cache-loader"></a>

## 原生缓存加载器

当前设计在冷启动时不需要重建文件系统的标签索引。generation 规则与命名空间 epoch 无需在开始服务前发现每一个缓存文件。因此，复用原生缓存加载器并不会取代本实现中的任何启动引导流程。

持久化不改变这一点。暖恢复保留 epoch 和规则；冷启动会让每个既有文件在被再次请求之前都不可达。暖恢复之后，原生缓存加载器会从磁盘重建自己的共享内存索引，但对于尚未进入该索引的键，nginx 会按文件名直接打开缓存文件，因此 HIT 不需要等待这一过程。模块不替代这一过程。测试套件不测量重启行为（见[覆盖表](../../t/COVERAGE.md)）；[运维指南](OPERATIONS.zh-CN.md#origin-load)引用了已做过的那一次本地测量。

若将来引入持久化的文件到标签索引，可以在原生加载器遍历期间填充它，从而避免第二次目录遍历。这需要定义元数据格式和一个核心集成点：`ngx_http_file_cache_loader` 是内部回调，而不是对外暴露的逐文件模块钩子。仅仅包装该路径的加载器回调无法暴露每个被访问的文件。任何集成都必须保留原生的 manager/loader 数据与生命周期，包括 1.11.5 中 manager 回调单位的变化。该边界的测试夹具只是原型，不是生产可用的加载器后端。

相关核心实现：[`src/http/ngx_http_file_cache.c`](https://github.com/nginx/nginx/blob/master/src/http/ngx_http_file_cache.c)、[`src/event/modules/ngx_epoll_module.c`](https://github.com/nginx/nginx/blob/master/src/event/modules/ngx_epoll_module.c)，以及 [1.7.11](https://nginx.org/download/nginx-1.7.11.tar.gz) / [1.7.12](https://nginx.org/download/nginx-1.7.12.tar.gz) 源码归档。

<a id="namespace-state-persistence"></a>

## 命名空间状态持久化

本节描述[generation 键失效](OPERATIONS.zh-CN.md#generation-invalidation)中持久化契约的实现方式。它适用于具备描述符相对后端（`NGX_CACHE_PURGE_HAVE_AT`，在 `config` 中探测）和 Linux open-file-description 锁（`NGX_CACHE_PURGE_HAVE_OFD_LOCK`，在 `F_OFD_SETLK` 可用时定义）的 Linux 构建。在其他平台上，命名空间继续在内存中服务和失效，但不会恢复任何快照。

**所有权。** `ngx_cache_purge_persistence.c` 为每个命名空间保留一个注册表条目，从进程堆分配，因此跨 reload 存活，不会随 cycle 池释放。master（守护或前台）和单进程 NGINX 拥有状态目录描述符、锁描述符以及脏／污染证据。注册表阶段为 NEW → VERIFIED → LOCKED → ACTIVE → FINALIZING → RELEASED，FAILED 和 POISONED 是终态汇点；`ngx_http_cache_purge_persistence_transition()` 强制约束每一次迁移。worker、缓存管理器和缓存加载器在模块 `init_process` 钩子中对继承的描述符执行只关闭不释放的弃用：它从不解锁、不 unlink、不重写、不发布任何内容，因此被 fork 出来的进程既不能在 master 退出后让其锁继续存活，也不能再通过路径检查已不再约束的描述符触达状态目录。reload 只是附着到已有条目。

**启动。** `ngx_http_cache_purge_generation_boot()` 在 `init_module` 中运行，对 `nginx -t`/`-T` 立即返回。它是分阶段的：

1. 对每个命名空间预检：在触碰目录之前先从操作系统 CSPRNG 抽取两个 epoch 候选；由有效 UID 决定同 UID 结果（非 root master 无法切换用户，root master 从核心配置取 worker 用户）；要求状态目录的父目录为 master 私有；验证状态目录（不跟随符号链接、仅目录打开，检查属主与权限，记录设备号与 inode，把权限收紧为 `0700`）；检测解析到同一目录的两个命名空间。
2. 为每个仍计划持久化的命名空间在 `.lock` 上取得 OFD 锁；检测别名化的锁 inode。
3. 在不触碰共享状态的前提下，为每个命名空间决定恢复、轮换或冷启动。
4. 执行可能失败的持久化预提交：清扫残留临时文件、处理脏标记、按需创建新 epoch、发布 RUNNING 租约。
5. 单一提交点，只做纯内存工作，发布所有结果。

预提交失败会按逆序回滚每个命名空间：只移除本次启动创建的产物，恢复目录权限，并保留脏证据。会让整个启动失败的是：缺失共享状态、预检阶段注册表条目或启动 plan 的内存分配失败、两个命名空间解析到同一状态目录，以及两个命名空间使用同一锁 inode（除分配失败外，每种情形都记录一条 `[emerg]` 消息；所有情形都执行上述回滚）。环境问题只是为该命名空间选择降级或禁用结果。

**锚定与锁。** 之后对状态目录内部文件的每个操作都相对已验证的目录描述符解析（`openat`、`renameat`、`unlinkat`、`fstatat`）；对这些文件而言，配置的路径只是一个标签。目录之外的两个可信侧文件——lineage 记录和租约——则按绝对路径打开：只在状态目录的父目录或控制目录通过信任检查之后，带 `O_NOFOLLOW`，并用 `fstat` 认证（归 master 所有的单链接普通文件，组和其他用户无权限，记录长度精确一致）。锁是 `<state-directory>/.lock` 上的 `F_OFD_SETLK`，该文件必须是归 master 所有、没有硬链接、组和其他用户无权限的普通文件。没有旧的进程锁回退：缺少锚定描述符后端或 OFD 后端时，命名空间走显式的非持久路径（`degraded_reason: state-lock`）。锁竞争意味着第二个存活 master，此时命名空间缓存在该次运行中被禁用，而不是冒两个写入者的风险。

**快照与恢复。** 快照 `<hex(name)>.state` 是单个缓冲区：在命名空间锁内序列化、CRC32 校验、用同一批字节计算 lineage 记录的 SHA-1（不重新打开文件），然后通过不可预测的独占临时文件（`O_EXCL|O_NOFOLLOW`，16 位 CSPRNG 十六进制数字）、完整写入（零进展写入是硬错误）、文件 fsync、检查结果的 close、描述符相对的 rename 和目录 fsync 发布。恢复时，文件只被读取一次到一个有界缓冲区；租约绑定到其头部，可信记录对完整快照的 SHA-1 在同一批字节上重新计算，这些字节被解析到私有临时模型中，在触碰任何共享状态之前检查每一项已提交格式契约（魔数、版本、命名空间身份、保留字段、10 位 epoch、计数器、CRC32、规则数、规则种类、键长度、generation 范围、截断、尾随字节、重复）。被拒绝的模型会被释放；被拒绝的快照绝不部分恢复。

**可信侧证据。** `<state-directory>.p4-lineage` 是状态目录在父目录中的同级文件，用 SHA-1 摘要绑定完整快照。`/var/lib/ngx-cache-purge/<sha1(state path)>.lease` 是预提交的租约：每个持久化运行在接受第一次变更之前必须发布为 RUNNING，只有已提交的快照才能把它变为 CLEAN。启动时只有在没有脏标记、CLEAN 租约精确指向该快照且 lineage 记录匹配时才恢复。模块从不删除快照或 lineage 记录。降级运行在提供服务前污染该记录；做不到时（父目录不是 master 私有）改为禁用缓存。

**变更证据。** `ngx_http_cache_purge_generation_invalidate()` 按"开始与 serial"、"规则变更"、"发布"、"证据提交"运行，每一步各自获取命名空间锁，因此在步骤之间被杀的 worker 会释放锁，而不是把命名空间卡死。共享状态携带 `committed_serial`、`mutation_in_progress` 和 `poisoned`。快照首先查询这道闸门：提前尝试只拒绝、不闩上，因为存活的变更者仍可能完成；最终尝试在 worker 退出之后运行，会拒绝并为本次运行剩余时间闩上 `poisoned`。第一次提前尝试设置 `draining`，之后每个失效都会在每一步被拒绝。

**关闭看门狗。** `ngx_cache_purge_module.c` 中的一个 `pthread_mutex_t` 守护整个看门狗生命周期：cycle 指针、started/stop/done 标志和 atfork 重启标志。`init_module` 在锁内决定本次运行是否需要看门狗（前台 master 总是需要；守护 master 只在上一代线程仍在运行时需要），并在那里发布最新的 cycle，因此线程绝不会观察到与无锁读取者竞争的 cycle 写入。线程每次迭代取锁，观察 `ngx_quit`/`ngx_terminate`，在持锁状态下运行提前持久化（这也排除了并发的 fork），睡眠 100 ms，50 次尝试后带警告放弃。统一的停止流程在锁内设置 stop 标志，释放锁，然后才 join；atfork prepare 处理器以同样方式停止线程，并跨 `fork()` 持有互斥锁。创建线程前后屏蔽信号，使线程继承信号掩码；如果经过一次有界重试仍无法恢复之前的掩码，进程以状态 2 退出，而不是在 TERM/HUP 被屏蔽的状态下继续存活。

**范围限制。** lineage 的 SHA-1 绑定的是针对状态目录内部写入者的完整性；它不是针对同 UID 写入者的身份认证，任何本地记录都无法检测在假设边界之外完成的整体回滚。OFD 只解决锁和描述符生命周期。不同模块版本之间共享的状态（通过共享状态和快照的版本字段拒绝）以及网络文件系统，都不在可信保证之内。NGINX 共享区互斥锁不是健壮锁：持有它的进程被杀会让该命名空间卡死直到重启，不声称能恢复。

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
