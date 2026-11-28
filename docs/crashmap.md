# 课程测试 · lab6-test2：受控断电恢复（崩溃状态表 · v2 实测版）

> 配套模块：`support/crash.c`（内核断电复位驱动）与 `support/tests/{crashtest.c,cat.c}`。
> 对应《实验说明书》阶段三。表中「实测」列来自 `make clean && make fs.img && make qemu` 后，
> 在 `sh>` 下依次执行 `crashtest 0` ～ `crashtest 5`，每次自动热复位重启后再执行 `cat crashfile`
> 的结果；每个阶段均从一份新的 `fs.img` 副本开始，避免跨阶段污染。

## 1. 预测与实测对照表

| 断电阶段 | 模拟断电时刻（`log.c` 对应位置） | 重启时日志头 `header.n > 0`？ | `recover_from_log()` 动作 | `cat crashfile` 期望输出 | 代码插入位置 | 实测结果 |
| :---: | :--- | :---: | :--- | :--- | :--- | :--- |
| Stage 0 | 新事务开启（`begin_op`）之前 | 否（`n == 0`） | 无未完成提交，不重放 | `OLD-CONTENT` | `kernel/crash.c:62-63`，`sys_crash_at()` 在 `stage == CRASH_BEFORE_OP` 时直接 `crash_at(0)` 复位 | 打印 `[crash] injecting power-off at stage 0`；重启后 `cat crashfile` → `OLD-CONTENT` |
| Stage 1 | `write_log()` 向磁盘日志数据区写入途中（仅写完前一半日志块） | 否（`n == 0`） | 放弃未提交日志，不重放 | `OLD-CONTENT` | `kernel/log.c:208-209`，`write_log()` 循环内 `tail + 1 == half`，此时 `write_head()` 尚未执行 | 打印 `[crash] injecting power-off at stage 1`；重启无 `recovering` 行；`OLD-CONTENT` |
| Stage 2 | `write_log()` 日志数据块全部落盘、`write_head()` 提交标记尚未写入 | 否（`n == 0`） | 放弃未提交日志，不重放 | `OLD-CONTENT` | `kernel/log.c:217-218`，`commit()` 中 `write_log()` 之后、`write_head()` 之前 | 打印 `[crash] injecting power-off at stage 2`；重启无 `recovering` 行；`OLD-CONTENT` |
| Stage 3 | `write_head()` 提交标记（`header.n > 0`）刚落盘、`install_trans` 未开始 | 是（`n == 2`） | 执行 `install_trans(1)` 重放至原位并清零日志头 | `STAGE-3-COMMITTED` | `kernel/log.c:221-222`，`commit()` 中 `write_head()` 之后、`install_trans(0)` 之前 | 打印 `[crash] injecting power-off at stage 3`；重启打印 `recovering tail 0 dst 253`、`recovering tail 1 dst 40`；`STAGE-3-COMMITTED` |
| Stage 4 | `install_trans(0)` 向磁盘原位块回写一半时断电 | 是（`n == 2`） | 重新执行 `install_trans(1)` 覆盖写回全部原位块并清零日志头 | `STAGE-4-COMMITTED` | `kernel/log.c:96-98`，`install_trans()` 中 `recovering == 0 && tail + 1 == half` | 打印 `[crash] injecting power-off at stage 4`；重启重放 2 块；`STAGE-4-COMMITTED` |
| Stage 5 | `install_trans(0)` 全部写回原位、日志头尚未清零复位前断电 | 是（`n == 2`） | 幂等重放 `install_trans(1)` 后清零日志头，数据不产生叠加副作用 | `STAGE-5-COMMITTED` | `kernel/log.c:225-226`，`commit()` 中 `install_trans(0)` 之后、`log.lh.n = 0` 之前 | 打印 `[crash] injecting power-off at stage 5`；重启重放 2 块；`STAGE-5-COMMITTED` |

## 2. 预测依据

- `crashtest` 武装的那笔事务是对 `crashfile` 的 18 字节写入（偏移 12），只涉及 2 个块：
  数据块 253 与 inode 块 40，因此提交点的 `header.n == 2`。
- 提交点（Commit Point）是 `commit()` 中把 `log.lh.n > 0` 写入日志头块的第一次 `write_head()`：
  - 提交点之前（Stage 0/1/2）：磁盘日志头的 `n` 仍为 0（或根本未写过），重启后
    `recover_from_log()` 不重放，`crashfile` 保持 `OLD-CONTENT`；
  - 提交点之后（Stage 3/4/5）：磁盘日志头 `n == 2`，重启后 `install_trans(1)` 把两个
    日志数据块重放回原位块，最终可见 `STAGE-N-COMMITTED`。
- Stage 4/5 的幂等性来源：日志数据块在提交点之前就已完整落盘，重放只是把同一份字节
  再次覆盖到原位块，与断电时原位块已经写到哪一块无关。
- 断电钩子统一写成 `if (crash_should_fire(stage)) crash_at(stage);`；`crash_at()` 在向
  `0x100000` 写入 `0x7777` 复位后不会返回。`install_trans()` 的 Stage 4 钩子额外要求
  `recovering == 0`，避免启动重放过程中再次断电导致无法恢复。

## 3. 实测记录（原始输出节选）

```
sh> crashtest 0
[crashtest] baseline committed (OLD-CONTENT), triggering stage 0...
[crash] injecting power-off at stage 0
init: starting sh
sh> cat crashfile
OLD-CONTENT

sh> crashtest 1
[crashtest] baseline committed (OLD-CONTENT), triggering stage 1...
[crash] armed stage 1 for next transaction
[crash] injecting power-off at stage 1
init: starting sh
sh> cat crashfile
OLD-CONTENT

sh> crashtest 2
[crashtest] baseline committed (OLD-CONTENT), triggering stage 2...
[crash] armed stage 2 for next transaction
[crash] injecting power-off at stage 2
init: starting sh
sh> cat crashfile
OLD-CONTENT

sh> crashtest 3
[crashtest] baseline committed (OLD-CONTENT), triggering stage 3...
[crash] armed stage 3 for next transaction
[crash] injecting power-off at stage 3
recovering tail 0 dst 253
recovering tail 1 dst 40
init: starting sh
sh> cat crashfile
STAGE-3-COMMITTED

sh> crashtest 4
[crashtest] baseline committed (OLD-CONTENT), triggering stage 4...
[crash] armed stage 4 for next transaction
[crash] injecting power-off at stage 4
recovering tail 0 dst 253
recovering tail 1 dst 40
init: starting sh
sh> cat crashfile
STAGE-4-COMMITTED

sh> crashtest 5
[crashtest] baseline committed (OLD-CONTENT), triggering stage 5...
[crash] armed stage 5 for next transaction
[crash] injecting power-off at stage 5
recovering tail 0 dst 253
recovering tail 1 dst 40
init: starting sh
sh> cat crashfile
STAGE-5-COMMITTED
```

## 4. 结论

- Stage 0/1/2 断电发生在提交点之前，重启后不重放，`crashfile` 均为 `OLD-CONTENT`；
- Stage 3/4/5 断电发生在提交点及之后，重启后 `recover_from_log()` 重放日志，
  `crashfile` 分别为 `STAGE-3-COMMITTED`、`STAGE-4-COMMITTED`、`STAGE-5-COMMITTED`；
- 六个阶段的实测与预测完全一致，满足写前日志的原子性与幂等恢复要求。
