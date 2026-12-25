# Changelog

## 未发布

热路径与连接池（aura-pg#32）：

- 连接池热路径重写：pool/slot 状态改为可变 hash（去掉逐次 alist assq 与 cell 闭包调用），metric 计数器按索引直取，`pg-with-connection` 的无争用释放不再经过 waiter 锁（`waiting=0` 时直接归还 free channel），无 expiration 配置时跳过时钟/过期检查。
- 连接层新增 `usable` / `rp` 复合操作并把 hot op 的 dispatch 提到最前；命名语句缓存从线性 alist 改为 hash（O(1)）；`probe` 返回 boolean 并合并 native buffer 同步；`apply-native-reply!` 在无参数更新/通知时跳过循环。
- 新增池级热 SQL 预编译：`pg-pool-open` 的 `(prepared . (sql ...))` 选项、`pg-pool-prepare!`（一次 `Parse*+Sync` 准备当前空闲连接，后续新开连接在 open 时自动准备）以及 `pg-prepare-all`。开环低并发下每条连接首次执行不再重复 Parse/Plan。
- 测试：pool/client 单测更新为新连接操作并新增 `pg-prepare-all` 线序断言；integration 新增预热/新建连接的 prepared 断言；`./run-tests.sh`（PG18 全量含 integration/features/native_full/client native，PG19 单测）全绿。
- 微基准（本机 PG19 本地 TCP，native 全路径，500–2000 次均值）：conn cached start 0.41→0.27ms、plain 0.28→0.16ms、poll 0.26→0.16ms、query-one 0.15→0.09ms；pool acquire+release 空操作 0.35→0.11ms；pool cached start 0.82→0.43ms、plain 0.62→0.33ms、poll 0.63→0.29ms、query-one 0.52→0.22ms；12 条新连接首次 start 执行 5→4ms（开环冷 Parse 消除）。

连接池容量/预热/归因与 extended pipeline（aura-pg#30、#31）：

- `pg-pool-open` 新增 `max-size`、`min-connections`、`prewarm` 配置（以及 `AURA_PG_POOL_SIZE`/`AURA_PG_POOL_MIN`/`AURA_PG_POOL_PREWARM`/`AURA_PG_POOL_WAIT_MS` 环境变量），默认行为保持兼容；启动预热会把热连接放到空闲队列前端，`pg-pool-maintain` 保持至少 `min-connections` 个常驻连接。池等待改为受锁保护的 FIFO waiter 队列，释放槽位直接交给最早等待者。
- `pg-pool-metrics` 新增 `wait-count`/`wait-total-ms`/`wait-max-ms`/`queue-length`/`acquires`/`timeouts`/`active`/`idle`，便于压测归因。
- 新增 `pg-execute-batch`：一帧写入多条 Parse（可缓存）/Bind/Describe/Execute 并在末尾一次 Sync，支持事务、`SET LOCAL` 租户上下文、标量/二进制参数与按顺序结果解码；错误路径读取到 ReadyForQuery、回滚事务、清理计划缓存后抛错，连接可安全复用。同时修复纯 Aura 路径在 binary 结果格式下误用文本 decoder 的问题。
- 测试：pool 单测覆盖配置/预热/维护保留/等待指标/超时/FIFO；client 单测覆盖事务 batch 一次发送、错误回滚与清理、tenant context 打包；集成覆盖批内事务原子性、错误后连接复用、单 RTT、上下文隔离、预热池并发与指标；run-tests 全绿（wire/scram/decode/client/pool/network denied/ integration/features/native full/client native）。

拟定 0.2.0（代码已在 main 上备好；不打 tag、不写入 aura-index，等维护者明确同意后再发）。`aura.toml` 的 version 仍是 `0.1.0`，避免在获准之前被当成已发布版本。0.2.0 会包含本节全部条目：PostgreSQL 19 CI、pgvector `vector`、以及下面尚未发布的 TLS、COPY、迁移、读写路由、队列、连接池与预编译缓存。

PostgreSQL 19 与 pgvector（aura-pg#21、#22）：

- CI 矩阵增加官方 `postgres:19` 服务容器；TLS job 同时覆盖 17 和 19。协议、SCRAM-SHA-256、COPY、迁移、路由、队列、池和二进制解码在 PostgreSQL 19.0 上无需协议层改动即可通过。
- `postgres 19 pgvector` job 使用已发布的 `pgvector/pgvector:pg19`（不用自建镜像）。`AURA_PG_VECTOR=1` 时 `CREATE EXTENSION vector` 失败会让测试失败；官方 postgres 镜像没有扩展时跳过。
- pgvector `vector` 的文本格式 `[1,2,3]` 与二进制格式（int16 维度、int16 0、大端 float32）都能作为参数写入、也能从结果读回成 float vector。OID 不固定，`(pg-load-vector! conn)` / `(pg-set-vector-oid! oid)` 登记后文本和二进制解码才认这个类型；未登记时文本仍是字符串，二进制报 `pg: binary decode unsupported for type oid N`。
- 登记 vector OID 后，数值 vector 参数默认走二进制，Parse 自动带上 OID；未登记时仍走文本。`(pg-vector-binary vec [oid])` 可显式强制二进制/指定 OID。`pg-prepare` 可选传入 params，让预编译语句在首次 Parse 时带 vector OID。维度以列定义为准。
- 原生解码把 `vector` 放进和 `float4[]` 相同的 FLOATS arena，由 `make_rows_typed` 一次造出，不逐元素 `make_float`。10k×8 基准的热路径不登记 vector OID。本机 best-of-5 仍是 3 ms；`monotonic-ms` 只有整毫秒，GitHub runner 上同一二进制曾量到 4 ms，所以 CI 只在超过 5 ms 时失败。

wire 编码与连接池往返（aura-pg#25、#26）：

- 前端消息改为单 bytes 缓冲写入：`pg-message` 接受 bytes（仍兼容 u8 list），`pg-parse-message`/`pg-bind-message`/`pg-describe-message`/`pg-execute-message`/`pg-query-message`/startup/SASL/COPY 不再经过 `bytes->list` + list append + `pg-u8-list->bytes`；`pg-bind-message` 直接把 portal/名字/格式码/参数/结果格式写进一帧，pgvector 二进制参数直接写入帧。
- `pg-vector->binary` 按 8 维展开直接写 `f32be` 到目标 bytes，不再逐元素 `exact->inexact`，非数值元素保持原错误；`pg-read-int16`/`pg-read-int32` 改用 `bytes-ref` 大端原语。
- 连接池 `health-check` 默认改为 `'lazy`：热复用不发 `pg-ping`（只做 0ms 本地 socket 探测，已到达的字节保留在连接缓冲），空闲达到 `health-check-ms` 才 ping；显式 `(health-check . #t)` 保持每次复用前 ping，`(health-check . #f)` 关闭检查。复用连接在任何服务端回复前断开时，`pg-with-connection` 丢弃并换新连接重试一次。
- 新增 `pg-pool-metrics`（原子累计 `roundtrips`/`pings`/`reuses`/`opens`/`probes`）与 `pg-stats`；`pg-transaction-context` / `pg-transaction-setup` 把 `BEGIN` 与 `SET LOCAL`/app 租户配置合并成一条简单查询（一个 roundtrip，保持提交/回滚与 RLS 语义）；`pg-query-one` 是简单查询单结果快速路径；`pg-execute-cached` 首次调用把 Parse+Bind+Describe+Execute+Sync 一次写出（1 RTT）。
- 测试：wire 覆盖空参数、NULL、多参数、二进制结果、pgvector、非法元素；client 覆盖简单查询计数、SQL 字面量转义、合并事务往返/回滚、懒健康检查热复用零 ping、health-check-ms 超时 ping；集成覆盖 RLS 租户隔离（superuser 下用非 superuser 角色）、死连接恢复、health-check-ms 过期重连。
- 微基准（本机同时有 aura 构建任务，wall-clock 有波动）：`pg-parse-message` 240B 0.61→0.03 ms/call（目标 <0.05）；`pg-bind-message` 512d 5.85→0.8–0.9 ms/call，`pg-vector->binary` 512d 1.82→0.7–0.8 ms/call（目标 0.2 未达，安静单核微基准约 0.35ms，残余在 Aura 解释器逐元素 `bytes-set!`）；`pg-execute $1::int8` 0.80→0.61–0.74 ms/call（本地 RTT 下限 `pg-ping` ~0.17ms）；13k 次微基准进程 user CPU 19.8s→3.8s。连接池固定往返中去掉热复用 ping、BEGIN+set_config 2→1、`pg-execute-cached` 首调用 2→1。

TLS 与连接池加固（aura-pg#11、#12）：

- 可选 `aura-pg/tls`：`pg-connect-tls` 发 SSLRequest 后经 aura-tls（OpenSSL 3）握手，启动与 SCRAM 全在 TLS 上；默认校验证书链与主机名，服务端 `N` 默认报错，`verify . #f` / `allow-plaintext` 可显式放宽。明文 `pg-connect` 默认路径不变。
- CI 新增 `postgres-tls`：`ssl=on` 的 PostgreSQL 17 上跑明文 + TLS 集成测试（含错误 CA、主机名不匹配、TLS 池）。

COPY、迁移、读写路由与队列（aura-pg#13）：

- `pg-copy-in` / `pg-copy-in-start`（send/end/fail）/ `pg-copy-out` / `pg-copy-out-stream`：COPY FROM STDIN 与 COPY TO STDOUT，流式回调，错误后连接仍可用。
- `aura-pg/migrate`：目录内 `*.sql` 按名顺序、单事务、SHA-256 校验和、`aura_pg_migrations` 账本、`pg_advisory_lock(5705, 13)` 串行化；`pg-migrate-status`。
- `aura-pg/router`：主库 + 读副本池，读轮转并包 `BEGIN READ ONLY`，副本失效回退主库（只读），`25006` 不透传为写；写只走主库。
- `aura-pg/queue`：表 + `LISTEN/NOTIFY` + `FOR UPDATE SKIP LOCKED`；push/pop/ack/fail（延迟重试、max-attempts）、count。
- 测试：wire 夹具覆盖 COPY 消息；集成测试覆盖 COPY 错误恢复、迁移顺序/校验和/失败回滚、路由轮转/只读/死副本回退、队列唤醒/重试/多消费者不重领。

连接池加固与预编译语句缓存（aura-pg#11）：

- `pg-pool-open` 第三个参数可为选项 alist：`wait-ms`、`idle-ms`、`max-lifetime-ms`、`health-check`（默认开）、`health-check-ms`。空闲/过期连接在借出前关闭重建，容量不超过 size；`pg-pool-maintain` 立即清理空闲、过期或已断开的连接。
- 归还时校验连接状态；借出复用连接前用空查询 `pg-ping` 探活，死连接关闭重建。
- `pg-execute-cached` 按连接缓存 Parse 结果（同一 SQL 第二遍起不再 Parse），计划失效（`0A000` / `26000`）时清缓存重 Parse 并重试一次；另有 `pg-prepare`、`pg-execute-prepared`、`pg-deallocate`、`pg-deallocate-all`、`pg-ping`。

## 0.1.0（2026-12-06）

范围：明文与 SCRAM-SHA-256 认证，不含 TLS。


- 可选原生二进制 DataRow 批量解码（aura-pg#7）：`native/pg_ext.c` + 单独的包 `pg-native`（`native/`），`pg-install-native!` 装上后 1 万行 × 8 列解码 10.7 s → 10–12 ms（含 aura#5860 与 make_rows）；aura-pg 本身仍只要 network。
- PG wire v3 编解码、SCRAM-SHA-256、简单 / 扩展查询、错误恢复、事务、LISTEN/NOTIFY、固定大小连接池（aura#5705）。
- 二进制结果格式解码；连接池改为跨 fiber 安全（channel 槽位）。
- 单元测试（脚本化后端）与 PG 16/17 集成测试（GitHub Actions 服务容器）。
