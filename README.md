# aura-pg

Aura 的 PostgreSQL 客户端包：用纯 Aura 实现 PG wire v3，不依赖 libpq。

- 启动、SCRAM-SHA-256（也接受 cleartext；md5 不支持）
- 简单查询（可多语句）、扩展查询（Parse/Bind/Describe/Execute/Sync，`$1` 参数）
- 错误不会弄坏连接：读到 ReadyForQuery 后再抛 `pg: <severity> <sqlstate>: <message>`
- 结果列可选文本格式（默认）或二进制格式（`(pg-execute c sql params 'binary)`）
- 事务 `pg-transaction`，LISTEN/NOTIFY，固定大小连接池
- 跑在 fiber 和 `std/socket` 上（recv 会挂起当前 fiber，等通知时同一 worker 上的其他 fiber 照常运行）

设计与验收见 [aura#5705](https://github.com/cybrid-systems/aura/issues/5705)，总跟踪 [aura#5691](https://github.com/cybrid-systems/aura/issues/5691)。

## 用法

```scheme
(require "aura-pg/client" all:)

(define c (pg-connect "127.0.0.1" 5432 "app" "appdb" (getenv "PGPASSWORD")))
(pg-rows (pg-execute c "SELECT id, name FROM users WHERE id = $1" (list 42)))
;; => ((42 "alice"))

(pg-transaction c (lambda ()
  (pg-execute c "INSERT INTO jobs (payload) VALUES ($1)" (list "hello"))))

(pg-listen c "jobs")
(pg-wait-notification c 5000)   ; => ((type . notification) (pid . …) (channel . "jobs") (payload . …)) 或 #f
(pg-close c)
```

连接池：

```scheme
(require "aura-pg/pool" all:)
(define pool (pg-pool-open 8 (lambda () (pg-connect "127.0.0.1" 5432 "app" "appdb" pw))))
(pg-with-connection pool (lambda (c) (pg-rows (pg-execute c "SELECT 1" (list)))))
```

连接池可以被多个 fiber 共用：空闲槽位放在 buffered channel 里，同时存在的连接不超过 `max-size`；池耗尽时 `pg-pool-acquire` 按 FIFO 队列阻塞等待空闲槽位（默认 30 秒），超时报 `pg: pool exhausted`。一个连接对象同一时刻只给一个 fiber 用。

第三个参数可以是等待毫秒数，也可以是一个选项 alist：

```scheme
(define pool (pg-pool-open 8 connect
  '((max-size . 16)            ; 最大连接数，默认 size；AURA_PG_POOL_SIZE 可覆盖
    (min-connections . 4)      ; 最小常驻连接数，默认 0
    (prewarm . #t)             ; 启动时预热 min-connections（或指定整数）个连接
    (prepared . (sql ...))     ; 热 SQL：连接建立时与 pg-pool-prepare! 时预先 Parse
    (wait-ms . 30000)          ; 借出等待，默认 30 s；AURA_PG_POOL_WAIT_MS
    (idle-ms . 60000)          ; 空闲超过 60 s 的连接借出前关闭重建
    (max-lifetime-ms . 1800000); 连接存活上限 30 min
    (health-check . 'lazy)     ; 默认：热复用不发查询，仅本地探测；空闲超过 health-check-ms 才 ping
    (health-check-ms . 5000))))  ; 懒 ping 的空闲阈值，也是 ping 超时
(pg-pool-maintain pool)        ; 顺手关掉已空闲/过期/已断开的空闲连接
(pg-pool-prepare! pool sqls)   ; 登记热 SQL，并给当前空闲连接各发一次 Parse*+Sync
```

`prepared`/`pg-pool-prepare!` 让热 SQL 在每条连接建立（含 `prewarm`）或登记时预先 Parse，之后首次 `pg-execute-cached` 直接命中命名语句缓存，避免新连接/开环低并发下每个连接重复 Parse+Plan；后续新开连接也会按登记的列表自动预 Parse。`(pg-prepare-all conn sqls)` 可单独对一条连接批量执行同一操作。

池没有后台 fiber：空闲超时和存活上限在下次借出或 `pg-pool-maintain` 时生效。归还时不是 idle（事务中或失败事务后）或已关闭的连接会直接关掉，槽位下次借出时重连。`pg-ping` 可单独用来做健康检查（空查询，可选超时毫秒）。

默认 `health-check` 是 `'lazy`：热复用的连接不发 `pg-ping`（不增加 roundtrip），只做一次 0ms 本地 socket 探测（发现已关闭就地重建，不丢已到达的异步 NOTIFY 字节）；连接空闲达到 `health-check-ms` 后才用空查询 ping。`(health-check . #t)` 保持旧的每次复用前 ping，`(health-check . #f)` 关闭检查。若复用连接在任何服务端回复前已断开，`pg-with-connection` 会丢弃它并在新连接上重试一次，不把坏连接交给业务请求。`(pg-pool-metrics pool)` 暴露累计 `roundtrips`/`pings`/`reuses`/`opens`/`probes`，以及池等待归因 `wait-count`/`wait-total-ms`/`wait-max-ms`、`queue-length`、`acquires`、`timeouts`、`active`、`idle`；`(pg-stats conn)` 暴露单连接 `roundtrips`/`pings`/`ready`/`errors`。

扩展查询可以按连接缓存 Parse 结果：第一次 `pg-execute-cached` 把 Parse/Bind/Describe/Execute/Sync 一次写出（一个 roundtrip），同一 SQL 第二次起只发 Bind/Describe/Execute/Sync，不再 Parse。

```scheme
(pg-execute-cached c "SELECT id, name FROM users WHERE id = $1" (list 42))
;; binary 结果： (pg-execute-cached c sql params 'binary)
```

缓存命中后如果服务端说计划失效（如 `ALTER TABLE` 改了结果类型，SQLSTATE `0A000`，或语句被 `DEALLOCATE`，`26000`），会清掉该条缓存、重新 Parse 并重试一次。`pg-prepare` / `pg-execute-prepared` / `pg-deallocate` 用于手动管理命名语句。

单条无参数 SQL 可用 `(pg-query-one c "SELECT 1")` 走简单查询快速路径（返回一个结果）；`pg-query` 仍返回全部结果。`pg-transaction-context` 把 `BEGIN` 与 `SET LOCAL app.tenant_id`/`app.admin` 合并成一条简单查询（一个 roundtrip），`pg-transaction-setup` 接受任意 SQL setup 片段；两者与 `pg-transaction` 一样在提交/回滚和 RLS 语义上保持一致。`pg-quote-literal` 可安全地把字符串值写成 SQL 字面量。

`(pg-execute-batch conn specs [opts])` 把多条绑定语句打成一条 extended-query pipeline，只在末尾发一次 `Sync`（一次网络往返）。`specs` 每项可为 SQL 字符串、`(sql params [binary])` 或含 `"sql"`/`"params"`/`"binary"` 的 hash；`opts` 支持 `(transaction . #t)`（同一次往返里打包 `BEGIN`/`COMMIT`，服务端任一语句报错时后续消息按 PG 协议跳过，客户端回滚并清空该连接计划缓存后抛错）、`(tenant . "...")`/`(admin . ...)`（同一次往返里打包事务 + `SET LOCAL`）、`(binary . #t)`，以及 `(cache . #f)`（动态 SQL 用 unnamed statement，不把每条文本记入命名计划缓存）。返回结果列表只包含用户语句，顺序与 `specs` 一致；内部 `BEGIN`/setup/`COMMIT` 不返回。出错后连接会回到 idle 并可复用：

```scheme
(pg-execute-batch c
  (list (list "INSERT INTO t (id, name) VALUES ($1, $2)" (list 1 "one"))
        (list "SELECT name FROM t WHERE id = $1" (list 1)))
  '((tenant . "t1") (admin . #f)))
```

参数类型在第一次 Parse 时由服务端推断，之后同一 SQL 的调用沿用该类型；参数类型会变时请写显式 cast（如 `$1::text`），或改用每次重 Parse 的 `pg-execute`。

本包声明 `capabilities = ["network"]`，应用不授予 network 时连接会被拒（`effect-denied`）。

### COPY

```scheme
;; COPY ... FROM STDIN：chunks 是 bytes/string 列表，或自己流式发
(pg-copy-in c "COPY jobs (id, payload) FROM STDIN" (list "1\thello\n"))
(define s (pg-copy-in-start c "COPY jobs FROM STDIN"))
(pg-copy-send s row-bytes)
(pg-copy-end s)

;; COPY ... TO STDOUT：整块返回，或逐 CopyData 块回调
(define all (pg-copy-out c "COPY jobs TO STDOUT"))
(define sink (make-bytes 0 0))
(pg-copy-out-stream c "COPY jobs TO STDOUT"
                    (lambda (chunk) (set! sink (bytes-append sink chunk))))
```

### 迁移

```scheme
(pg-migrate c "migrations")        ; 目录下 *.sql 按文件名顺序
(pg-migrate-status c "migrations") ; ((file . "applied"|"pending"|"changed") ...)
```

迁移读写文件，需要文件系统 read/write 权限（例如 `--grant network,write`）。每个文件在一个事务里执行并写入 `aura_pg_migrations (version, checksum, applied_at)`；已应用文件内容变了报 `migration checksum changed`。`pg_advisory_lock(5705, 13)` 串行化并发 runner。文件里不要写 BEGIN/COMMIT，也不要在里面跑 `CREATE INDEX CONCURRENTLY`。

### 读写路由

```scheme
(define r (pg-router-open primary-thunk (list replica-a replica-b) '((size . 4))))
(pg-router-read r "SELECT * FROM jobs WHERE id = $1" (list 42))
(pg-router-write r "UPDATE jobs SET state = $1 WHERE id = $2" (list "running" 42))
```

读查询在副本间轮转，包在 `BEGIN READ ONLY` 里；副本连接失败/掉线会换下一个，全挂后回退主库（仍只读）。`25006`（试图写）直接报错，不会因为回退而落到主库执行。写只走主库。主库自身不做自动选主，交给外部 HA。

### 队列

```scheme
(define q (pg-queue-open c "jobs"))
(define id (pg-queue-push q "{\"task\":1}"))
(define job (pg-queue-pop q 30000))     ; ((id . 1) (payload . "...") (attempts . 1))
(pg-queue-ack q (cdr (assq 'id job)))
(pg-queue-fail q (cdr (assq 'id job)) 5000) ; 5 s 后重试，超过 max-attempts 记 failed
```

表由 `pg-queue-open` 建（`state` / `attempts` / `run_at`）；认领用 `FOR UPDATE SKIP LOCKED`，多个消费者不会拿到同一行。`pg-queue-push` 发 `NOTIFY` 唤醒正在等 `pg-queue-pop` 的消费者；未收到通知也会每秒重查一次，重试延迟也能被拾取。

### TLS（可选，依赖 aura-tls）

明文 `pg-connect` 仍是默认路径；TLS 只在 `aura-pg/tls` 里，需要 [aura-tls](https://github.com/cybrid-systems/aura-tls) 及其原生部件：

```scheme
(require "aura-pg/tls" all:)
(define c (pg-connect-tls "db.example.com" 5432 "app" "appdb" pw
                          '((ca-file . "/etc/ssl/certs/ca-certificates.crt")
                            (server-name . "db.example.com"))))
```

`pg-connect-tls` 先发 PostgreSQL SSLRequest，服务端回 `S` 后把 socket 交给 aura-tls 做握手，启动消息与 SCRAM 全在 TLS 上；服务端回 `N` 默认报错，可显式 `(allow-plaintext . #t)`。默认校验证书链与主机名（`ca-file` / `ca-path` / `server-name`），`(verify . #f)` 才关闭。

应用需要 `aura add aura-tls --path <aura-tls>`、`[allow-native] aura-tls = true`、`--grant network,ffi`，并构建 `native/libaura_tls_ext.so`（`AURA_TLS_EXT` 指定路径）。CI 的 TLS job 用 `ssl=on` 的 PostgreSQL 17 和 19 跑明文 + TLS 两套测试。

### vector（pgvector）

`vector` 没有固定 OID，是 `CREATE EXTENSION vector` 时写进 `pg_type` 的。读列之前登记一次（进程内保留，二进制参数用最近一次的 OID）：

```scheme
(pg-load-vector! c)    ; => OID；没装扩展则 #f
(pg-execute c "INSERT INTO items (embedding) VALUES ($1)" (list #(1.0 2.0 3.0)))
(pg-rows (pg-execute c "SELECT embedding FROM items WHERE id = $1" (list 1)))
;; => ((#(1.0 2.0 3.0)))
```

登记 OID 后，数值 vector 参数默认走 pgvector 二进制（int16 维度、int16 0、随后维度个大端 float32），Parse 自动带上类型 OID；未登记 OID 时仍走文本 `[1.0,2.0,3.0]`。`(pg-vector-binary vec [oid])` 可强制二进制并指定 OID。维度跟列定义走：`vector(3)` 对不上由服务端报错，连接仍可用，不用把列 cast 成 `float4[]`。

还没登记 OID 时，文本结果保持字符串，二进制结果报 `pg: binary decode unsupported for type oid N`，不丢字段。

装了 pg-native 并且登记了 OID 之后，二进制 `vector` 列走和 `float4[]` 相同的批量路径：float 写入 arena，一次 `make_rows_typed` 造出整列 vector，不再逐元素 `make_float`。

## 模块

| 模块 | 内容 |
|---|---|
| `aura-pg/client` | 连接、认证、查询、事务、LISTEN/NOTIFY、COPY、ping、预编译语句缓存 |
| `aura-pg/tls` | 可选 TLS：PostgreSQL SSLRequest + aura-tls，SCRAM 叠在 TLS 之上 |
| `aura-pg/pool` | 固定大小连接池，可跨 fiber 共用；借出等待、空闲/存活上限、借出前健康检查 |
| `aura-pg/migrate` | 有序 SQL 迁移：事务 + 校验和 + advisory lock |
| `aura-pg/router` | 主库 + 读副本路由，副本失效回退，读只读事务 |
| `aura-pg/queue` | 表 + LISTEN/NOTIFY + SKIP LOCKED 的作业队列 |
| `aura-pg/wire` | 消息编解码 |
| `aura-pg/scram` | SCRAM-SHA-256（RFC 5802 / 7677） |
| `aura-pg/decode` | 列解码。文本格式：bool、整数、浮点、bytea、一维数值数组，登记 OID 后的 pgvector `vector`，其余为字符串。二进制格式：bool、int2/4/8、float4/8、文本类、jsonb、bytea、date、timestamp(tz)、uuid、一维 int4/int8/float4/float8 数组，以及登记后的 `vector`。其他类型报 `pg: binary decode unsupported for type oid N`。NULL 为 `'null` |

## 测试

```sh
./run-tests.sh                                   # 只跑夹具：不设 PGHOST 就跳过集成测试
PGHOST=127.0.0.1 PGUSER=… PGPASSWORD=… ./run-tests.sh   # 再加真实 PG 集成测试
AURA_PG_BENCH=1 PGHOST=… ./run-tests.sh          # 再加 1 万行 × 8 列解码基准
```

## 可选原生解码（pg-native）

二进制格式的 DataRow 可以交给 `native/pg_ext.c`（经 `aura_ext`）一次解完，结果与纯 Aura 解码逐值相同。它是 `native/` 下单独的包 `pg-native`（声明 `ffi`），所以 `aura-pg` 本身仍只需要 `network`，不用原生代码的应用不受影响。

```sh
AURA_INCLUDE=<aura>/include native/build.sh          # 生成 native/libaura_pg_ext.so
aura add pg-native --path <aura-pg>/native
```

应用的 `aura.toml` 写 `[allow-native]` 下 `pg-native = true`（原生代码是完全信任），运行时授予 `ffi`：

```scheme
(require "aura-pg/decode" all:)
(require "pg-native/native" all:)
(pg-install-native! (pg-native-load))   ; 路径默认 $AURA_PG_EXT；失败返回 #f，继续走纯 Aura
```

装上后，所有列都是二进制且类型受支持的结果集走原生解码，否则仍走纯 Aura。需要 Aura ≥ aura#5841（host 能构造混合值 vector / list），更早的 host 上加载失败、自动退回。

CI（`.github/workflows/ci.yml`）：一个无服务 job 只跑夹具；另外用 GitHub Actions 的 `postgres:16` / `postgres:17` / `postgres:19` 服务容器（开启 SCRAM）跑集成测试和基准。`postgres 19 pgvector` 用已发布的 `pgvector/pgvector:pg19`（PostgreSQL 19 官方镜像加上 pgvector，测试里 `CREATE EXTENSION vector`；`AURA_PG_VECTOR=1` 时扩展缺失会失败）。TLS job 覆盖 PostgreSQL 17 和 19。

## 现状与限制

- 1 万行 × 8 列（int4、int8、text、float8、bool、timestamp、bytea、float4[]），本机 PG 17.12，解释器（Aura dev cfa89cd）：

  | 路径 | 查询端到端 | 只算解码 |
  |---|---|---|
  | 纯 Aura，文本格式 | 2.3 s | — |
  | 纯 Aura，二进制格式 | 5.4 s | 5.4 s |
  | 原生解码（pg-native），二进制格式 | 17–22 ms | 1–2 ms |

  原生解码达到 3 ms 目标（best-of-5，两次 1–2 ms），结果与纯 Aura 解码逐值相同。此前的瓶颈是 host 逐值构造 Aura 值（aura#5856），经 `make_rows_typed`、日期文本缓存与 DataRow 预扫后降到约 2.6k Ir/行。PostgreSQL 19 上同一基准的原生解码 best-of-5 仍是 3 ms；`vector` 列走同一条 FLOATS 批量路径，不改这条热路径的分配。
- 在 Aura 修复 aura#5839 之前，包里在 catch 中先复制错误消息再清理。
- `--jit` 暂时解析不到包内自名 require（aura#5840），会退回解释器，结果不变。
- 非目标：主库自动选主（读副本路由/回退见 `aura-pg/router`，主备切换交给外部 HA）。TLS 由可选的 `aura-pg/tls` + aura-tls 提供；`pg-connect` 明文路径不变。

## 许可

[Apache License 2.0](LICENSE)
