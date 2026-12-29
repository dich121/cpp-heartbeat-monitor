# cpp-heartbeat-monitor

[![ci](https://github.com/dich121/cpp-heartbeat-monitor/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/dich121/cpp-heartbeat-monitor/actions/workflows/ci.yml)

用 **C++17 + Linux epoll** 实现的定时任务心跳监控服务：任务通过 HTTP 上报心跳，超过「周期 + 宽限期」未上报就自动变为故障状态，再次上报则恢复。

这是独立的 C++ 系统编程项目，也是 [healthchecks-replica](https://github.com/dich121/healthchecks-replica)（Django 版）的 C++ 侧兄弟项目：不重复做 Web 后台和邮件，而是把 **非阻塞网络、定时调度、状态机与并发安全** 做到可测、可压。

## 亮点

- **Linux epoll 事件循环**：非阻塞 accept / read，单线程 Reactor，支持 HTTP/1.1 keep-alive 与管线化请求。
- **心跳状态机**：`waiting → up → down → up`；超时时刻精确判定，重复 tick 不会重复记故障，晚到的心跳会先记 timeout 再记 recovery。
- **定时线程**：用 `mutex + condition_variable::wait_until` 等到最早 deadline；`version_` 计数避免丢唤醒；不轮询扫表。
- **线程安全**：所有检查项状态由一把锁保护；支持多线程并发 ping；`start()/stop()` 可优雅启停。
- **HTTP/1.1 解析**：手写请求行、header、query string 和 Content-Length 解析；拒绝非法请求、chunked 和过大 header。
- **可验证的测试**：**50 个 GoogleTest**，覆盖定时边界、状态变化、线程池、超时回调、HTTP 解析、API 与真实 socket 集成测试；ASan + UBSan 全过。
- **可观测性与扩展**：超时事件经 `ThreadPool` 异步回调；Prometheus 风格 `GET /metrics` 汇总状态数、超时与恢复次数。
- **CI**：GitHub Actions（Ubuntu 24.04）自动编译并运行 `ctest`。

## 架构

```mermaid
flowchart LR
  C[curl / 定时脚本] -->|HTTP| E[epoll Reactor]
  E --> P[HTTP parser] --> A[Api routes]
  A --> M[Monitor 状态机<br/>mutex + condition_variable]
  M --> T[Timeout worker thread]
  M -->|timeout callback| P[ThreadPool · 4 workers]
  A -->|JSON / metrics| E
```

- `Monitor`：内存里的检查项注册表与状态机。
- `http::Server`：Linux epoll 非阻塞 I/O，单事件循环；处理 keep-alive / 部分包 / 400。
- `Api`：把 `GET /healthz`、检查项创建 / 查询、心跳与 `GET /metrics` 接到 Monitor。
- `ThreadPool`：固定 4 个 worker，`submit()` 返回 `std::future`，`shutdown()` 排空队列后回收线程；超时回调用它异步执行。

## 构建与测试（WSL2 / Ubuntu）

```bash
sudo apt-get install -y g++ cmake ninja-build libgtest-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DHB_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

项目只依赖 POSIX / Linux（epoll）和标准库；GoogleTest 仅测试需要。启用了 `-Wall -Wextra -Wpedantic`。

ASan + UBSan 运行：

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DHB_SANITIZE=ON -DHB_BUILD_TESTS=ON
cmake --build build-asan -j
./build-asan/hb_tests --gtest_brief=1
```

测试覆盖：16 个 Monitor 状态机 / 回调测试、3 个多线程测试、5 个 ThreadPool 测试、8 个 HTTP 解析测试、2 个 query 测试、1 个响应测试、10 个 API 测试、5 个真实 socket 集成测试（共 **50** 个）。

## 运行

```bash
./build/hb_server --bind 127.0.0.1 --port 8080
# 另一个终端（或直接 ./scripts/demo.sh）
curl -X POST 'http://127.0.0.1:8080/api/checks?id=backup&period_sec=60&grace_sec=10'
curl -X POST http://127.0.0.1:8080/ping/backup
curl http://127.0.0.1:8080/api/checks/backup
```

### API

| 方法 | 路径 | 说明 |
|---|---|---|
| `GET` | `/healthz` | `{"status":"ok"}` |
| `POST` | `/api/checks?id=NAME&period_sec=60&grace_sec=10` | 新建检查项，返回 201；两个时间参数可省（默认 60 / 10） |
| `GET` | `/api/checks` | 所有检查项 JSON |
| `GET` | `/api/checks/<id>` | 单个检查项（含状态、最近心跳、deadline、timeouts/recoveries） |
| `GET` / `POST` | `/ping/<id>` | 上报一次心跳 |
| `GET` | `/metrics` | Prometheus 风格的 `text/plain` 指标（按状态计数、timeouts、recoveries） |

状态 JSON 示例：

```json
{"id":"bench","state":"up","period_sec":300,"grace_sec":50,"timeouts":0,"recoveries":0,"last_ping_age_sec":0,"deadline_in_sec":349}
```

`state` 取值：`waiting`（尚未心跳）、`up`、`down`。

## 压测

本机 WSL2 Ubuntu 24.04（Intel i9-14900HX）、g++ 13.3，Release 构建；wrk 本地回环，仅用于对比和回归，不是容量承诺（多次运行会有波动）：

| 接口 | wrk 参数 | 结果 | p99 |
|---|---|---|---|
| `GET /healthz` | `-t4 -c100 -d5s` | ~14.3 万 req/s | 1.68 ms |
| `GET /api/checks/bench`（含 tick + JSON） | `-t4 -c50 -d3s` | ~9.5 万–13.2 万 req/s | 1.16–1.66 ms |

### 更长持续时间和不同任务数（2026-12-29 补测）

- `wrk -t4 -c100 -d20s --latency /healthz`：131,635 req/s，P99 1.27 ms。
- 单一 `bench` 检查项、`wrk -t4 -c50 -d3s` 查 `/api/checks/bench` 时，总检查项数为 **1 / 1,000 / 10,000** 的结果分别为 **135,456 / 71,783 / 22,218 req/s**，P99 **0.73 / 1.31 / 4.03 ms**。全部 `period_sec=3600`、`grace_sec=0`；任务数用现有的 `POST /api/checks` 创建。
- 仍是 WSL2 本机回环、单次运行，任务数增加时 `/api/checks/bench` 的 snapshot 需复制更多状态；该数据只作容量回归参考。

## 设计取舍

- **deadline 用 `last_ping + period_sec + grace_sec` 计算**；`deadline` 是绝对时间点，worker 用 `wait_until` 等到最近一个 deadline。
- **每次状态改变都会 `++version_` 并 `notify_all`**：ping 缩短/延长 deadline 时等待中的 worker 会醒来重新选最早时间。
- **超时只记录一次**：`down` 后清空 deadline，重复 tick 不会重复 `timeouts++`；下次 ping 才 `recoveries++` 并变为 `up`。
- **晚到心跳**：在锁内先调用 `collect_due_locked(now)`，所以即使 worker 还没跑，晚到 ping 也会产生一次 timeout + 一次 recovery。
- **内存态**：重启会丢状态，适合单机演示/系统编程练习；不包含持久化、鉴权、TLS 或 chunked encoding。
- **写路径简化**：响应在事件循环里用 `send + poll(POLLOUT)` 发完；优点是代码短，代价是慢客户端会阻塞事件循环，后续可以改成 EPOLLOUT / 输出队列。
- **单线程 I/O**：`hb_server` 是一个 epoll 事件循环；调度与超时在独立 Monitor 线程里，锁内只做内存操作。`ThreadPool` 只跑超时回调，不参与请求解析和响应写入。
- **超时回调**：状态提交并解锁后才调用 handler；handler 抛异常不会影响状态机；设置 handler 也会 `++version_` 触发重算。
- **线程池关闭**：`shutdown()` 先拒绝新任务，再排空已入队任务并 join 所有 worker；析构与显式调用都安全。

## 目录

```text
include/heartbeat/monitor.hpp   心跳状态机 / timer thread
include/heartbeat/http.hpp      HTTP parser / epoll server
include/heartbeat/api.hpp       JSON API routes
include/heartbeat/thread_pool.hpp  fixed-size worker pool
src/                            implementation + main
tests/                          GoogleTest: unit + real socket integration
scripts/demo.sh                 curl demo: add → ping → wait → timeout → recovery
.github/workflows/ci.yml        Ubuntu CI
```

## 已知限制 / 下一步

- 仅固定周期，不支持 cron；没有持久化、认证、邮件/Webhook 通知。
- HTTP parser 是教学级简化实现：支持 keep-alive 与简单管线化，不支持 chunked、压缩等高级特性。
- 可以把 I/O 写路径改为 EPOLLOUT，或把 Timer 索引换成最小堆 / 时间轮，进一步展示性能取舍。