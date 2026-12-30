# 字幕词典 GET 对照（2026-12-30）

[HTTP 清单](RUST_C_API_AUDIT_20261228.tsv)第 168、171、175、243、247、250 行：浏览器和独立字幕服务各自的来源、词条、导入预设。对照 [Rust SourceQuery / EntryQuery](../../../rust/src/subtitle_dictionary_v1.rs#L135) 和 [隔离测试](../tests/dictionary_get_isolated.py)。

在 `dd798bdf` 上，两个角色各复现 15 组不一致，包括重复字段仍返回列表、长前导零的 `limit=1` 被忽略、合法简写及 URN 来源 ID 被拒绝、400 类型及文本不同。修正为按收到的顺序解析已知字段，保留不同查询各自忽略的字段、Unicode 修剪顺序和原 SQL。预设只读，不执行导入。

复验每角色 94 组过滤、鉴权、类型及错误顺序，另 6 组分页，共 200 组。批量夹具新增 503 个来源及各一条词条，实测默认 100、上限 500、末页 3 条与空页。每阶段检查词典、操作和事件共五张表的全行快照，应用只授予 SELECT。未测原始路径保真、超长输入、真实历史或写入。

使用两个本地程序，缓存的 PG18 镜像及[共享隔离夹具](../tests/paired_read_fixture.py)，从项目根运行：

```sh
/usr/bin/python3 -B backend/c/tests/dictionary_get_isolated.py --rust "$RUST_BIN" --c "$C_BIN"
```
