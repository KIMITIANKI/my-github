# C++ 动态线程池

[项目索引](../README.md) · [ThreadPool.h](ThreadPool.h)

`ThreadPool` 基于 C++11 标准库实现，通过复用工作线程降低频繁创建和销毁线程的开销。核心线程按需创建并常驻。任务队列达到容量上限时，线程池可在总线程数限制内创建临时线程。临时线程空闲超时后自动退出。

## 慢请求批量统计用例

本用例将响应时间大于或等于 100 毫秒的请求定义为慢请求。四个任务分别统计各批次的慢请求数量，主线程负责汇总结果。

将以下代码保存为 `main.cpp`，与 `ThreadPool.h` 置于同一目录。

```cpp
#include "ThreadPool.h"
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <vector>

int count_slow(const std::vector<int>& times) {
    int count = 0;
    for (int ms : times) {
        if (ms >= 100) ++count;
    }
    return count;
}

int main() {
    const std::vector<std::vector<int>> batches = {
        {12, 100, 35}, {180, 23}, {8, 52, 71}, {120, 206}
    };
    ThreadPool pool(2, 3, 2, std::chrono::milliseconds(1000));
    std::vector<std::future<int>> results;

    for (const auto& batch : batches) {
        results.push_back(pool.submit(count_slow, std::cref(batch)));
    }
    pool.shutdown();

    int total = 0;
    for (auto& result : results) {
        total += result.get();
    }
    std::cout << "slow requests = " << total << '\n';
}
```

**Linux（GCC）**

```sh
g++ -std=c++11 -pthread main.cpp -o demo
./demo
```

**Windows（Visual Studio 开发者 PowerShell）**

```powershell
cl /EHsc /std:c++17 /utf-8 main.cpp
.\main.exe
```

**预期输出**为 `slow requests = 4`。主线程先提交全部任务，再依次调用 `get()` 获取结果。若每次提交后立即调用 `get()`，主线程将阻塞至当前任务完成，后续批次无法并行处理。

`std::cref` 以常量引用传递各批次数据，避免复制整个容器。`batches` 在 `pool` 之前构造、之后析构，保证工作线程执行期间引用有效。

## 线程池配置

| 构造参数 | 默认值 | 说明 |
| --- | --- | --- |
| `core_pool_size` | 4 | 核心线程数上限 |
| `max_pool_size` | 8 | 核心线程与临时线程的总数上限 |
| `tasks_capacity` | 80 | 等待队列容量，不含已分配给工作线程的任务 |
| `keep_alive_time` | 3000 毫秒 | 临时线程的空闲超时时间，类型为 `std::chrono::milliseconds` |

各参数均须大于零，且 `core_pool_size` 不得超过 `max_pool_size`。参数不满足上述条件时，构造函数抛出 `std::invalid_argument`。

## 任务调度与扩容策略

沿用上述用例的配置，核心线程数上限为 2，线程总数上限为 3，队列容量为 2。若从初始状态连续提交 6 个任务，且提交期间无任务完成，`dispatch_task()` 的调度过程如下。

| 任务序号 | 调度方式 | 调度后线程数 | 排队任务数 |
| --- | --- | ---: | ---: |
| 1、2 | 分别创建核心线程并直接执行任务 | 2 | 0 |
| 3、4 | 依次加入等待队列 | 2 | 2 |
| 5 | 队列已满，创建临时线程直接执行该任务 | 3 | 2 |
| 6 | 达到线程数与队列容量上限，拒绝提交 | 3 | 2 |

第 5 个任务未进入等待队列，因此可能先于第 3 个任务开始执行。先进先出（FIFO）仅约束已入队任务的出队顺序。增大队列容量会推迟临时线程的创建时机。

## 接口说明

### 任务提交与异常处理

| 接口 | 返回值 | 任务执行异常 |
| --- | --- | --- |
| `submit(f, args...)` | `std::future<T>` | 调用 `get()` 时重新抛出异常 |
| `execute(f, args...)` | `void` | 工作线程捕获异常并将错误信息写入 `std::cerr` |

即使任务返回类型为 `void`，仍可通过 `submit()` 返回的 `std::future<void>` 等待任务完成并检查异常。

两个接口均可能在提交阶段抛出异常。线程池满载时抛出 `std::overflow_error`，停止接收任务后抛出 `std::runtime_error`。

### 关闭与资源回收

- `shutdown()` 停止接收新任务，继续执行所有已接收的任务。
- `shutdown_now()` 停止接收新任务，丢弃队列中尚未分配的任务。已分配的任务继续执行。对已丢弃任务的 `future` 调用 `get()` 将抛出 `std::future_error`，错误码为 `std::future_errc::broken_promise`。

两种关闭方式均不等待工作线程退出。析构函数调用 `shutdown()` 后，依次通过 `join()` 等待工作线程结束。

### 状态查询

| 接口 | 说明 |
| --- | --- |
| `is_running()` | 是否仍接收新任务 |
| `get_alive_count()` | 存活线程数的估计值，含空闲线程 |
| `get_queue_size()` | 当前排队任务数。返回 0 时仍可能有任务正在执行 |

## 优点

- 线程总数和任务队列容量均设有上限，可限制突发负载下的资源占用。
- `worker_loop()` 在取出任务后释放队列锁，执行任务期间其他线程仍可访问队列。

## 缺点

- 任务提交与出队共用一把互斥锁。高频提交短任务时，锁竞争可能限制吞吐量。
- 工作线程同步等待同一线程池内的子任务时存在死锁风险。在单线程池中，父任务调用子任务的 `get()` 后，唯一的工作线程被阻塞，子任务无法执行。

## 后续优化方向

### 本地任务队列与任务窃取

可为每个工作线程配置独立的双端队列及互斥锁。外部提交的任务按轮询方式分配，工作线程派生的子任务优先进入本地队列。

工作线程从本地队尾取出任务。若线程 A 正在执行耗时任务，线程 B 已处理完本地任务，B 可从 A 的队首获取待执行任务。这种调度方式称为**任务窃取（work stealing）**，可减少对全局队列锁的竞争，并缓解线程间负载不均。

多队列之间不再保证统一的出队顺序。为保留现有容量限制和关闭语义，调度器还需协调以下操作。

- 全部队列共享 `tasks_capacity` 指定的排队总容量。
- 临时线程退出前停止接收新任务，并完成或移交本地剩余任务。
- `shutdown()` 允许继续执行任务直至全部队列为空。`shutdown_now()` 同时停止本地取任务和跨队列窃取，丢弃各队列中的剩余任务。

### 并发性能评估

在相同的线程配置与任务总量下，对比单队列与多队列实现。短任务负载主要考察吞吐量，长短任务混合负载主要考察从提交到开始执行的排队延迟，尤其是第 99 百分位（P99）。同时记录任务窃取成功率及查找任务的耗时，评估额外的调度开销。
