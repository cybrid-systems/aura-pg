# Changelog

## 0.1.0（2026-12-06）

范围：明文与 SCRAM-SHA-256 认证，不含 TLS。


- 可选原生二进制 DataRow 批量解码（aura-pg#7）：`native/pg_ext.c` + 单独的包 `pg-native`（`native/`），`pg-install-native!` 装上后 1 万行 × 8 列解码 10.7 s → 10–12 ms（含 aura#5860 与 make_rows）；aura-pg 本身仍只要 network。
- PG wire v3 编解码、SCRAM-SHA-256、简单 / 扩展查询、错误恢复、事务、LISTEN/NOTIFY、固定大小连接池（aura#5705）。
- 二进制结果格式解码；连接池改为跨 fiber 安全（channel 槽位）。
- 单元测试（脚本化后端）与 PG 16/17 集成测试（GitHub Actions 服务容器）。
