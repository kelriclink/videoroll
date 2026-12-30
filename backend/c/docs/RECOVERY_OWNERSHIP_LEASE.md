# 任务 17 子项：过期字幕与暂停媒体租约离线回归

在项目根目录执行（Python 3、Linux cc、支持 --gc-sections 的链接器、ICU 头文件）：

```sh
python3 -B backend/c/tests/recovery_ownership_lease.py
```

[测试入口](../tests/recovery_ownership_lease.py)在唯一临时目录串行编译 [C 测试替身](../tests/recovery_ownership_lease.c) 和 [真实恢复代码](../src/services/worker_failure.c)，不链接数据库驱动、不读取应用配置、不启动 Worker。每条路径验证 10 例：0、100、101、非法计数、NULL、开启事务/加锁/执行/提交失败，以及故障后成功。检查领取锁顺序、结果释放、回滚调用和提交成功前不报告变更。提交失败按事务已消费处理，不据此推断数据库最终状态。

再将 C 实际传出的两条 CTE 与 [Rust Scheduler](../../../rust/src/scheduler.rs) 对应方法逐词比较，覆盖归属、代次、租约、镜像与活动渲染保护等条件的文本一致性。若 Rust 字符串形式改变需人工复核。未执行 SQL，不证明真实并发、回滚落库、重启幂等或资产安全。Rust 常驻调度与 C 单次维护入口仍有差异；这里不生成历史任务接管清单，也不执行归属变更。
