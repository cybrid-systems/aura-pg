# Changelog

## 未发布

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
