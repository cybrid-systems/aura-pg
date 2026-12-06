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

连接池可以被多个 fiber 共用：空闲槽位放在 buffered channel 里，同时存在的连接不超过 size；池耗尽时 `pg-pool-acquire` 用 `fiber:sleep` 轮询等待（默认 30 秒，`pg-pool-open` 第三个参数可改），超时报 `pg: pool exhausted`。一个连接对象同一时刻只给一个 fiber 用。

本包声明 `capabilities = ["network"]`，应用不授予 network 时连接会被拒（`effect-denied`）。

## 模块

| 模块 | 内容 |
|---|---|
| `aura-pg/client` | 连接、认证、查询、事务、LISTEN/NOTIFY |
| `aura-pg/pool` | 固定大小连接池，可跨 fiber 共用 |
| `aura-pg/wire` | 消息编解码 |
| `aura-pg/scram` | SCRAM-SHA-256（RFC 5802 / 7677） |
| `aura-pg/decode` | 列解码。文本格式：bool、整数、浮点、bytea、一维数值数组，其余为字符串。二进制格式：bool、int2/4/8、float4/8、文本类、jsonb、bytea、date、timestamp(tz)、uuid、一维 int4/int8/float4/float8 数组（pgvector 请转成 `float4[]`），其他类型报 `pg: binary decode unsupported for type oid N`。NULL 为 `'null` |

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

CI（`.github/workflows/ci.yml`）：一个无服务 job 只跑夹具；另外用 GitHub Actions 的 `postgres:16` / `postgres:17` 服务容器（开启 SCRAM）跑集成测试和基准。

## 现状与限制

- 1 万行 × 8 列（int4、int8、text、float8、bool、timestamp、bytea、float4[]），本机 PG 17，解释器（Aura main ab9f0566a）：

  | 路径 | 查询端到端 | 只算解码 |
  |---|---|---|
  | 纯 Aura，文本格式 | 5.2 s | — |
  | 纯 Aura，二进制格式 | 13.1 s | 10.7 s |
  | 原生解码（pg-native），二进制格式 | 58–130 ms | 14–24 ms |

  原生解码离 3 ms 的目标还差约 5–8 倍：callgrind 里每行约 1.2 万条指令几乎都在 host 侧逐值构造 Aura 值（`make_list` 每个 pair 约 560 条，`make_string` 约 1.2k），见 aura#5856。
- 在 Aura 修复 aura#5839 之前，包里在 catch 中先复制错误消息再清理。
- `--jit` 暂时解析不到包内自名 require（aura#5840），会退回解释器，结果不变。
- 非目标：COPY、主备切换、迁移、TLS（等 aura-tls）。

## 许可

[Apache License 2.0](LICENSE)
