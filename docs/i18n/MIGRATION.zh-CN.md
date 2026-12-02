# ngx_cache_purge

[README](README.zh-CN.md) · [指令](DIRECTIVES.zh-CN.md)

<a id="migration"></a>

## 迁移

<a id="queue-and-status-changes"></a>

### 队列和状态变更

共享内存布局变更需要完整重启。方法／ACL 语法和各协议处理器保持可用。v4 默认使用 JSON，响应头和正文提供一致的结果代码，缺失条目返回 `200 no_match`，`cache_purge_legacy_status` 仅产生警告。请依据 [HTTP 响应契约](../HTTP_RESPONSES.md) 更新客户端。队列容量包含已分配任务；过载时请求会等待准入。运行中的重复任务可以安排一次重放。

状态增加字段，同时保留现有字段名。`requests.overflow` 现统计接纳等待者。指标为近似值，累计计数器为 64 位。支持线程的构建在引用时自动注册 `default`；要隔离 PURGE I/O，请选择命名池。仅配置状态端点也会分配 SHM。

v4.0 的 generation 失效与 REFRESH 均需显式启用。在所有参与的 location 中绑定 `cache_purge_key`，并将整个原生缓存键设为 `$cache_purge_key`。这会改变物理文件名，已有传统文件不再 HIT，保留至核心过期清理或显式传统清理。状态标记必须与缓存一同保留。原有 PURGE location 不会自动获得 REFRESH。使用实验性 PR60 的用户必须配置新的端点、探测配置和分页；PR60 的无界响应、对 URI/Host 的猜测以及隐式方法扩展都不在兼容承诺范围内。

<a id="enabling-namespace-persistence"></a>

### 启用命名空间持久化

generation 键需要显式启用（见上文）。让命名空间的 epoch 和规则跨优雅重启保留，是另一项有前提条件的显式选择。契约见[generation 键失效](OPERATIONS.zh-CN.md#generation-invalidation)，参考见[指令](DIRECTIVES.zh-CN.md#cache_purge_namespace)。

1. 让 master 与 worker 以不同用户运行。配置了 `user nobody;`（或任何其他 worker 用户）的 root master 满足条件；非 root 的 master、`user root` 和 rootless nginx 不满足：这样的运行从不恢复也不发布快照，也没有可以选择加入的开关。只有在 lineage 记录能够被撤销时——即状态目录的父目录归 master 所有且组和其他用户不可写时——它才以非持久方式运行（`degraded_reason: same-uid`）；否则其缓存被禁用、请求直通，原因相同。只有 Linux 提供所需的锁和描述符后端。
2. 准备状态目录的父目录。它必须归 master 用户所有，且组和其他用户不可写，因为 lineage 记录写在状态目录旁边。以 root master 和状态目录 `/var/lib/nginx/cache-purge` 为例：
   ```sh
   install -d -o root -g root -m 0755 /var/lib/nginx
   ```
   状态目录缺失时由 master 自己以 `0700` 模式创建。如果旧版本把它留给了 worker 用户，请一次性归还：`chown root /var/lib/nginx/cache-purge && chmod 0700 /var/lib/nginx/cache-purge`。挂载卷必须向 master 显示相同的属主。
3. 准备控制目录位置。模块在首次使用时以 `0700` 模式创建 `/var/lib/ngx-cache-purge`；其父目录（`/var/lib`）必须归 master 用户所有，且组和其他用户不可写，并且该位置必须对 master 可写。在容器中，确认它不是只读挂载或归 worker 所有。无法在那里发布租约时，命名空间缓存被禁用（`control-directory`）。
4. 保持目录在本机。网络文件系统，以及在多台主机或不同模块版本之间共享的状态目录，都不在可信保证之内。
5. 声明命名空间，用 `cache_purge_key` 绑定，把 `$cache_purge_key` 用作原生缓存键，然后启动 nginx。检查日志和状态响应：健康的命名空间不显示 `persistence` 字段。第一次启动必然是冷启动，因为此时还没有快照。
6. 优雅地停止 nginx，让第一份快照提交，然后再次启动：状态响应保持相同的 `epoch`，未触碰的条目重新成为 HIT。非干净关闭、快照完成之前被杀，或降级运行，都会让下次启动轮换 epoch，所有条目重新成为 MISS。

reload 从不重新评估环境：更换 worker 用户或修正目录只有完全重启后才生效。修改命名空间大小、路径或名称本来就需要完全重启。

随持久化实现而来的行为：命名空间缓存被禁用时，PURGE 和 REFRESH 返回 `500 cache_unavailable`；关闭快照开始之后到达的失效会被拒绝，客户端得不到成功响应，日志会点名该拒绝；状态响应中的 `namespaces[].epoch` 在干净可信的重启后保持不变，而不是每次完全重启都变化。参见 [HTTP 响应](HTTP_RESPONSES.zh-CN.md)。

<a id="resetting-and-recovering-namespace-state"></a>

### 重置与恢复命名空间状态

模块从不删除快照或 lineage 记录，也无法检测在假设边界之外完成的整体回滚。因此重置是运维动作，其边界是明确的：

| 操作 | 效果 |
|---|---|
| 只删除状态文件（`<hex(name)>.state`、标记、epoch 文件）或只删除租约记录 | 旧快照永远不会被恢复：下次启动冷启动，写入全新的快照和租约，并在自己干净提交后恢复暖重启 |
| 同时删除状态文件和租约记录，或配置一个全新的状态路径 | 立即重置一切：下次启动是无提示的冷启动 |
| 仅修复权限 | 不是恢复。自动恢复会重新信任已修复的路径；发生任何违规后请使用上面两行之一 |

以下情况请使用重置：状态目录、其父目录、控制目录或任一祖先目录在任何时间曾被攻击者或 worker 用户写入；某个 worker 曾被攻陷，即使攻击者从未写过状态目录，因为规则位于共享内存中，下一次干净关闭会把恶意 worker 的修改持久化；快照或 lineage 记录在模块之外被替换；上一次运行降级后希望确保没有旧状态残留；在运行过不带持久化的构建之后、要升级回带持久化的构建之前（参见[回退](#rolling-back)）；或者日志指出恢复被拒绝，而相对于等待下一次干净提交，你更希望得到一个干净的状态。

被拒绝或降级的启动从来不是清空 NGINX 缓存目录的理由：缓存文件以 epoch 为键，轮换后的 epoch 自己就会让它们不可达，并由正常的缓存管理器过期清理。

<a id="binary-upgrade"></a>

### 二进制升级

master 在上一个 master 仍然存活时启动，会发现状态锁被持有，并在自己的整个生命周期内以 `lock-contention` 为原因禁用每个持久化命名空间的缓存：请求直通源站，PURGE 和 REFRESH 返回 `500 cache_unavailable`。运行期没有任何东西会重新启用缓存；reload 和旧 master 的退出都不会改变这一点。二进制升级（`USR2`）之后要完整重启 nginx 才能找回缓存。只有在上一个 master 退出之后才启动的 master 才会正常恢复，有序的停止再启动就是这种情况。

<a id="rolling-back"></a>

### 回退

不带命名空间持久化的构建不会触碰状态目录。如果这样的构建运行在本构建持久化过的缓存上，之后你再次升级回来，最后一次干净快照会原样恢复。它的 epoch 让回退之前的所有缓存文件重新可达，其中包括在另一个构建运行期间被 PURGE 过的对象，因为那个构建无法记录这些 PURGE。升级回来之前请先重置状态：删除状态文件和租约记录，或者配置一个全新的状态路径。这样下次启动是以新 epoch 进行的冷启动。

<a id="from-the-original-frickle-module"></a>

### 从原始 FRiCKLE 模块迁移

方法／访问列表和区域／键两种形式保持可用。缺失条目返回 `200 no_match`；请删除 `cache_purge_legacy_status` 并更新客户端。启用后台处理时添加：

```nginx
http {
    cache_purge_background_queue on;
}
```

<a id="from-nginx-selective-cache-purge-module"></a>

### 从 nginx-selective-cache-purge-module 迁移

替换模块即可，后台队列功能已经内置。将原来的队列参数映射为 `cache_purge_queue_size`、`cache_purge_batch_size` 和 `cache_purge_throttle_ms`。
