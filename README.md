# aura-pg

Aura 的 PostgreSQL 客户端包：用 Aura 实现 PG wire v3（启动、SCRAM-SHA-256、简单/扩展查询、LISTEN/NOTIFY），不依赖 libpq。热点行解码可由可选的原生扩展提供。

**状态：初始化阶段。** 尚未实现。设计与验收见 [cybrid-systems/aura#5705](https://github.com/cybrid-systems/aura/issues/5705)；总跟踪单 [aura#5691](https://github.com/cybrid-systems/aura/issues/5691)。`aura.toml` 字段是草案，以 [aura#5694](https://github.com/cybrid-systems/aura/issues/5694) 为准。

本包是三方包，由 cybrid-systems 维护，经 Aura 包管理器获取，与社区包机制相同。

## 许可

[Apache License 2.0](LICENSE)
