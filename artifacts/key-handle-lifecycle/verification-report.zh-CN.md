# 密钥模块句柄泄漏修复验收报告（UID 80388 / tpm2-tss）

## 结论

本次修改落在 FAPI 密钥库实际使用的 `IFAPI_IO` 文件句柄链路和 FAPI 上下文退出路径，没有新增脱离仓库构建的模拟组件。官方 Autotools 目标 `test/unit/fapi-key-handle-lifecycle` 编译通过，`make check` 为 1/1 PASS；原有 `test/unit/fapi-io` 的 4 个 CMocka 用例全部通过；新增快速回归在 ASan/UBSan 下无报告。

最终一轮 10 秒加速浸泡完成 577339 个“写密钥文件 + 读回校验”循环，累计打开/关闭各 1154678 次，审计计数 `live=0`，临时密钥目录对应的 `/proc/self/fd` 计数始终回到基线；首末窗口中位耗时比为 0.968。额外的 120 秒浸泡完成 7891344 轮，累计打开/关闭各 15782688 次，23681968 项检查全部通过，首末窗口中位耗时比为 0.740。

## 根因与修复

`src/tss2-fapi/ifapi_io.c` 原先只在正常 `read_finish`/`write_finish` 或部分错误分支中关闭 `FILE *`，但没有统一的中止/重置入口。高层异步操作被放弃、上下文在挂起 I/O 状态下销毁，或初始化失败时，仍可能保留已打开的密钥库文件描述符。写路径还存在一个具体 FD 泄漏：`open()` 成功后若 `fdopen()` 失败，原始 FD 没有关闭。

修复包含三部分：

- 在 `src/tss2-fapi/ifapi_io.h:17` 增加阶段枚举和 `IFAPI_IO_AUDIT`，记录打开、关闭、当前存活、峰值、失败、获取耗时以及每个调用阶段的尝试/失败次数。
- 在 `src/tss2-fapi/ifapi_io.c:43` 提供阶段名、计数校验和泄漏报告；所有 `fopen`/`open`/`fdopen`、锁、缓冲分配、非阻塞设置和读写关闭路径都经过统一计数或 `ifapi_io_close_stream()`；新增 `ifapi_io_reset()` 关闭挂起流并释放缓冲。`ifapi_io_audit_verify()` 同时核对 `stream`、审计 `live`、`fileno()` 和 `fcntl(F_GETFD)`。
- 在 `src/tss2-fapi/api/Fapi_Finalize.c:54` 和 `src/tss2-fapi/api/Fapi_Initialize.c:393` 的退出/错误清理路径调用已有的 `ifapi_session_clean()`、`ifapi_primary_clean()` 和 `ifapi_io_reset()`。这会在 ESYS 资源表释放前尽力 flush FAPI 缓存的会话、非持久 SRK/EK，并关闭遗留密钥库 I/O；正常命令结束时这些句柄通常已由状态机清理，因此最终化路径不会增加常规操作开销。

新增 `test/unit/fapi-key-handle-lifecycle.c` 直接编译真实的 `ifapi_io.c`，在临时密钥目录中执行读写、内容比对、失败阶段归因、弃用操作重置、长循环和浸泡。`Makefile-test.am` 末尾把该程序注册为默认 `FAPI` 条件下的 `check_PROGRAMS` 和 `TESTS`，因此不依赖 CMocka 开发包也能构建运行；启用 unit 时它也会进入 `make check`。`test/unit/fapi-io.c` 中原有 mock 用例在致命读错误后复用了已关闭的 mock 流；关闭语义收紧后，测试在后续序列前重新武装 `MOCK_STREAM` 和索引，断言意图不变。

## 需求对照

| 需求 | 实现位置 | 可复核证据 |
| --- | --- | --- |
| 长时间运行后句柄数回到基线 | `ifapi_io_reset()`、读写 finish 统一关闭；`test_repeated_recovery()` 每 1000 轮和结束时比较临时目录 FD 数 | `soak-10s.log`：577339 轮后 `opened=1154678 closed=1154678 live=0`；`make-check.log`：`PASS: test/unit/fapi-key-handle-lifecycle` |
| 泄漏能定位到具体调用阶段 | `IFAPI_IO_STAGE` 覆盖 `key-store-read-open/lock/io/close`、`key-store-write-open/fdopen/lock/io/close/reset`；日志输出 `acquire_stage` 和 `current_stage` | `test-quick.log` 中弃用写操作被重置时输出 `acquire_stage=key-store-write-open current_stage=key-store-write-nonblocking`；`test_failure_stage_attribution()` 断言打开失败计入对应阶段 |
| 句柄计数与实际持有一致 | `IFAPI_IO_AUDIT.live` 与 `stream`/FD 交叉校验；测试通过 `/proc/self/fd` 统计指向临时目录的真实 FD | `test-quick.log`：`checks=6047 failures=0`；`test-full.log`：`checks=60065 failures=0`；ASan 快速档 `checks=6047 failures=0` |
| 申请耗时不明显上升 | 计数为普通整数更新，无锁、无额外堆分配；仅在打开路径用 `CLOCK_MONOTONIC` 统计耗时 | 2 万轮官方构建：首/末 256 周期中位耗时比 0.939；10 秒浸泡比值 0.968；平均获取耗时约 3.1–3.8 us。高负载下最大调度延迟会出现在 `acquire_max_ns`，测试保留 100 ms 宽松闸门 |

## 复现命令

```bash
cd /home/dev/feedback/uid80388
./scripts/verify-key-handle-lifecycle.sh

# 快速回归
BUILD_DIR=/tmp/uid80388-kh-default-build \
  /tmp/uid80388-kh-default-build/test/unit/fapi-key-handle-lifecycle --quick

# 精确两小时浸泡（本次作业未挂钟等待 7200 秒）
/tmp/uid80388-kh-default-build/test/unit/fapi-key-handle-lifecycle \
  --soak-seconds=7200 --cycles=20000000
```

一键脚本会重新生成 Autotools、在 `/tmp/uid80388-key-handle-build` 配置 `--disable-unit --disable-integration`、构建官方测试目标，并把 quick/full/soak 日志写入 `artifacts/key-handle-lifecycle/`。本机已有 `/home/dev/autoconf-archive/m4` 时，脚本会自动加入 `ACLOCAL_PATH`。

## 验证产物

- `artifacts/key-handle-lifecycle/test-quick.log`：2000 轮功能与计数检查，6047 项检查全过。
- `artifacts/key-handle-lifecycle/test-full.log`：20000 轮压力，60065 项检查全过。
- `artifacts/key-handle-lifecycle/soak-10s.log`：10 秒加速浸泡，1732639 项检查全过。
- `artifacts/key-handle-lifecycle/soak-120s.log`：120 秒加速浸泡，7891344 轮、23681968 项检查全过。
- `artifacts/key-handle-lifecycle/make-check.log`：Automake 测试套件 1/1 PASS。
- `artifacts/key-handle-lifecycle/fapi-io-unit.log`：原有 `fapi-io` CMocka 测试 4/4 PASS。
- `artifacts/key-handle-lifecycle/asan-quick.log` 与 `asan-build.log`：ASan/UBSan 构建和快速运行无诊断。
- `artifacts/key-handle-lifecycle/verify-script.log`：一键脚本完整输出，结尾 `VERIFY_KEY_HANDLE_LIFECYCLE_OK`。

## 边界说明

自动化回归直接覆盖真实的 FAPI 密钥库文件 I/O 和句柄台账，并通过完整 Autotools 构建编译了修改后的 FAPI/ESYS 库。当前容器没有 `tpm_server` 或 `swtpm` 可执行程序，因此没有跑物理 TPM/模拟器上的完整 FAPI 密钥创建链路；FAPI 退出时 flush 缓存 TPM 临时句柄的改动已通过编译和现有 `fapi-io` mock 回归，但端到端 TPM 句柄容量需要在带模拟器或真实 TPM 的 CI 中用 `fapi-key-create-sign` 一类集成测试继续验证。`soak-120s.log` 是 120 秒高循环加速证据，不等同于题目中的连续数小时挂钟测试；程序保留 `--soak-seconds=7200` 入口用于长时验收。
