# WFPostgres：基于 C++ Workflow 的异步 PostgreSQL 客户端

[English](README.md) | [中文说明](README_zh.md)

WFPostgres 为 [Sogou Workflow](https://github.com/sogou/workflow) 实现 PostgreSQL 前后端协议，无 libpq 依赖。支持 C++11、简单与扩展查询、类型化参数与结果、固定连接、COPY、LISTEN/NOTIFY、查询取消，以及协议 3.0/3.2 协商。

## 构建与测试

依赖 C++11、Workflow 和 OpenSSL 3。使用本地构建的 Workflow 时，给 CMake 传入 `-DWORKFLOW_DIR=/path/to/workflow`。

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DBUILD_TUTORIAL=ON
cmake --build build -j
export WFPG_TEST_URL='postgres://user:password@127.0.0.1:5432/testdb'
export WFPG_TEST_SSL_URL='postgresqls://user:password@localhost:5432/testdb'
ctest --test-dir build --output-on-failure
```

使用可丢弃的测试数据库，以及有权限建表和运行集成测试的用户。设置两个环境变量以覆盖明文和 TLS 连接；未提供 URL 时，需要数据库的测试会跳过或不注册。Xmake 在配置时读取环境变量来注册在线测试，因此必须先导出变量，再执行：

```sh
xmake f --tests=true
xmake
xmake test -j1
```

额外设置 `WFPG_TEST_NO_SSL_URL` 指向不支持 TLS 的服务器，验证 SSL 请求被拒绝的路径。仅运行离线测试可用 `ctest --test-dir build -L unit` 或 `xmake test -g unit`。

CMake 项目先定义应用目标，再链接子目录目标：

```cmake
add_subdirectory(wf-postgres)
target_link_libraries(my_app PRIVATE wfpg::wf_postgres)
```

公共头文件位于 `include/`，可运行程序位于 [`tutorial/`](tutorial/)。当前不提供服务端或代理 API。

## 查询、二进制参数与结果

下面每个 C++ 代码块都是独立程序，请替换连接 URL。显式创建并启动 `SeriesWork`，在串行任务流的完成回调中通知等待者。单个任务的回调还可能添加后续任务，因此不能把它当作整个任务流已经结束。

```cpp
#include <cstdint>
#include <iostream>
#include <vector>
#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "WFPostgresClient.h"

int main() {
    WFFacilities::WaitGroup done(1);
    auto *task = create_postgres_task(
        "postgres://user:password@127.0.0.1:5432/testdb", 0,
        [](WFPostgresTask *t) {
            PostgresResult result(*t);
            if (!result.status().ok()) {
                std::cerr << result.status().to_string() << '\n';
                return;
            }
            auto cursor = result.cursor();
            PostgresRow row;
            int32_t number = 0;
            std::vector<uint8_t> bytes;
            if (cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 2 &&
                row[0].try_get(number) && row[1].try_get(bytes))
                std::cout << number << ": " << bytes.size() << " bytes\n";
            else
                std::cerr << "Missing or invalid row\n";
        });
    task->get_req()->set_query("SELECT $1::int4, $2::bytea",
        wfpg::bind_params(int32_t(42), std::vector<uint8_t>{0, 1, 255}));
    task->get_req()->set_result_format(1);
    Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
    done.wait();
}
```

`set_query(sql)` 使用简单查询；`set_query(sql, bind_params(...))` 使用扩展查询。通过绑定值避免把不可信数据拼进 SQL。参数拥有自己的字节。布尔、带符号整数、支持的无符号整数、float/double 和 BYTEA 使用二进制绑定，`uint64_t` 使用文本 NUMERIC。字符串使用文本；NUMERIC、JSON/JSONB、UUID、日期/时间戳和数组可用相应类型构造器或辅助函数。

`std::vector<uint8_t>` 表示 BYTEA，空 vector 表示空 BYTEA；`PostgresValue::bytea(nullptr, 0)` 表示 SQL NULL，非空指针配合零长度表示空 BYTEA。扩展查询可用 `set_result_format(1)` 请求二进制结果，默认返回文本。通过兼容类型的 `PostgresCellView::try_get(out)` 解码；两种格式的 BYTEA 均可解码到 `std::vector<uint8_t>`。NULL、非法或不支持的转换返回 false 且不改写 `out`，用 `is_null()` 区分 NULL。数组按行优先顺序保留维度、下界、元素 OID 和 NULL。

要在行被复用或销毁后保留列值，请用 `auto name = row[0].as<std::string>();`。`auto cell = row[0];` 只复制视图。先把行或数组存入具名变量，再用下标读取。

`as<T>()` 遇到 SQL NULL 或转换失败会抛出 `std::invalid_argument`。`row[1].value_or<int64_t>(0)` 只把 SQL NULL 替换为零，格式错误或数值越界仍会抛出异常。回调中优先使用 `try_get(out)`，不要让异常传出回调进入 Workflow。

### 状态与生命周期

- `get_status(task)` / `PostgresStatus::from_task(task)` 复制操作状态；传输或任务错误优先于服务端 SQL 错误。按类别读取 `kind()`、`transport_state()`、`transport_error()`、`sqlstate()`、`message()` 和 `server_error()`。仅有 `WFT_STATE_SUCCESS` 不代表 SQL 成功。
- `PostgresResult result(*task)` 移走任务响应并复制状态。需要在回调外读取时，应保存 result 本身；不要再读取已被移走的任务响应。仅从响应构造 result 无法恢复传输错误。
- 使用 `PostgresRowView` 从结果中借用一行，需要独立保存时使用 `PostgresRow`。游标销毁、结果集切换不会使视图失效，但所有者移动、修改或销毁后视图失效。
- 对单列结果，`cursor.fetch_cell(cell)` 每次读取一行，返回借用的 `PostgresCellView`，无需分配行容器。SQL NULL 仍返回 `Row`，零列或多列的行返回 `Error`。若要求恰好一行，还需确认下一次读取返回 `End`。
- 遍历时检查 `PostgresFetch::Error` 或 `cursor.failed()`，通过 `next_result_set()` 遍历多个结果集。所有游标和视图使用期间，必须保留其所有者。

## 固定连接与事务失败

每个独立逻辑会话使用不同连接 ID。下面的阻塞包装器只能从调用线程使用，不能在 Workflow 回调或 poller 中等待。每一步都创建并启动自己的串行任务流，等待整个任务流完成。首个失败发生后停止执行，不会继续 COMMIT。

```cpp
#include <iostream>
#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "WFPostgresClient.h"

int main() {
    WFPostgresConnection conn(1);
    if (conn.init("postgres://user:password@127.0.0.1:5432/testdb") < 0)
        return 1;
    auto run = [](WFPostgresTask *task) {
        WFFacilities::WaitGroup done(1);
        bool ok = false;
        task->set_callback([&](WFPostgresTask *t) {
            auto status = get_status(t);
            ok = status.ok();
            if (!ok) std::cerr << status.to_string() << '\n';
        });
        Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
        done.wait();
        return ok;
    };
    bool ok = run(conn.create_query_task("BEGIN", nullptr)) &&
              run(conn.create_query_task("CREATE TEMP TABLE example (id int)", nullptr)) &&
              run(conn.create_query_task("INSERT INTO example VALUES (42)", nullptr)) &&
              run(conn.create_query_task("COMMIT", nullptr));
    if (!ok) {
        const auto error = conn.get_transaction_error();
        std::cerr << "Transaction error: " << error.sql_state << ' ' << error.message
                  << "; outcome unknown: " << conn.outcome_unknown() << '\n';
    }
    bool closed = run(conn.create_disconnect_task(nullptr));
    conn.deinit();
    return ok && closed ? 0 : 1;
}
```

服务端返回 `ReadyForQuery='E'` 后立即关闭 socket，并保留最初的事务错误。不要在替代会话上补发 ROLLBACK 或 COMMIT：后续 SQL 会被保护机制以 `ECONNRESET` 拒绝。重新使用前，必须成功执行 `create_disconnect_task()`，重置逻辑会话。事务或 COPY 期间连接中断、执行结果不确定时也需要重置；应检查 `outcome_unknown()`，不能直接认定回滚或成功。

最后确认状态为 `'I'` 时，普通查询可在空闲连接丢失后重连。新会话不会恢复临时表、会话设置、预处理语句和 LISTEN 订阅。SQL 一旦可能已发送，就不会自动重放。COPY 续传和通知等待依赖原会话。同一固定身份上的重叠操作在调度时返回 `WFT_ERR_POSTGRES_BUSY`；可以提前构造任务供串行调度使用，任务回调前会释放操作准入。

任务独立持有配置与逻辑会话，但回调捕获对象仍需保持存活。`deinit()` 释放句柄引用，关闭和重置会话应使用断连任务。任务的 `set_keep_alive()` 单位为毫秒，默认池化连接 30 秒、固定连接 3600 秒，失败事务强制关闭而不受此值影响。`get_last_transaction_state()` 返回最后确认的状态。`create_cancel_task()` 只取消当前操作、不重置会话；空闲或过期取消返回 `WFT_ERR_POSTGRES_NO_ACTIVE_QUERY`。

## LISTEN / NOTIFY

先在固定连接上订阅。通知等待必须传入毫秒超时，每次返回一条通知，其余按到达顺序排队。示例发送已提交的自身通知，无需第二个进程；实际发布者通常使用另一连接。

```cpp
#include <cerrno>
#include <iostream>
#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "WFPostgresClient.h"

int main() {
    WFPostgresConnection conn(2);
    if (conn.init("postgres://user:password@127.0.0.1:5432/testdb") < 0)
        return 1;
    auto run = [](WFPostgresTask *task) {
        WFFacilities::WaitGroup done(1);
        bool ok = false;
        task->set_callback([&](WFPostgresTask *t) {
            auto status = get_status(t);
            ok = status.ok();
            if (ok) {
                for (const auto& n : t->get_resp()->get_notifications())
                    std::cout << n.channel << ": " << n.payload << '\n';
            } else if (t->get_state() == WFT_STATE_SYS_ERROR && t->get_error() == ETIMEDOUT)
                std::cerr << "Notification wait timed out; subscribe again after reset\n";
            else
                std::cerr << status.to_string() << '\n';
        });
        Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
        done.wait();
        return ok;
    };
    bool ok = run(conn.create_query_task("LISTEN example_channel", nullptr)) &&
              run(conn.create_query_task("SELECT pg_notify('example_channel', 'hello')", nullptr)) &&
              run(conn.create_notify_task(1000, nullptr));
    bool closed = run(conn.create_disconnect_task(nullptr));
    conn.deinit();
    return ok && closed ? 0 : 1;
}
```

固定连接在普通查询期间收到的通知会排队，供之后的等待任务消费。最多保留 **1024 条待处理通知**；溢出返回 `WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE` 并关闭连接，请及时消费。

等待超时返回 `WFT_STATE_SYS_ERROR`/`ETIMEDOUT`，同时丢失监听连接。成功断连重置后，建立新会话并重新 LISTEN。等待任务不会静默重连并恢复订阅；超时和重连均无法补回错过的通知。

## COPY IN 与有界 COPY OUT

COPY IN 在固定连接上分两步：先接收 `CopyInResponse`，再在**一个续传请求**内发送一批 CopyData 帧和结尾的 CopyDone。服务端不会逐帧确认数据，因此不能先等待纯数据任务完成，再发送结束任务。`set_copy_data()` 会替换整批数据；追加应使用 `append_copy_data()`，最后调用一次 `finish_copy()`，并检查返回值。请求大小限制包含整批编码数据：每个数据帧额外占五字节，CopyDone 再占五字节。

```cpp
#include <iostream>
#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "WFPostgresClient.h"

int main() {
    WFPostgresConnection conn(3);
    if (conn.init("postgres://user:password@127.0.0.1:5432/testdb") < 0)
        return 1;
    auto run = [](WFPostgresTask *task) {
        WFFacilities::WaitGroup done(1);
        bool ok = false;
        task->set_callback([&](WFPostgresTask *t) {
            auto status = get_status(t);
            ok = status.ok();
            if (!ok) std::cerr << status.to_string() << '\n';
        });
        Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
        done.wait();
        return ok;
    };
    bool ok = run(conn.create_query_task("CREATE TEMP TABLE copy_example (id int, value text)", nullptr));
    bool ready = false;
    if (ok) {
        WFFacilities::WaitGroup done(1);
        auto *begin = conn.create_query_task("COPY copy_example FROM STDIN", [&](WFPostgresTask *t) {
            ready = get_status(t).ok() && t->get_resp()->is_copy_in();
            if (!ready) std::cerr << get_status(t).to_string() << '\n';
        });
        Workflow::create_series_work(begin, [&](const SeriesWork *) { done.done(); })->start();
        done.wait();
        ok = ready;
    }
    if (ok) {
        auto *batch = conn.create_query_task("", nullptr);
        auto *request = batch->get_req();
        request->set_size_limit(64 * 1024);
        bool built = request->append_copy_data("1\talpha\n") &&
                     request->append_copy_data("2\tbeta\n") && request->finish_copy();
        if (!built) request->set_copy_fail("COPY batch exceeds request limit");
        ok = run(batch) && built;
    }
    size_t bytes = 0;
    if (ok) {
        auto *out = conn.create_query_task("COPY (SELECT * FROM copy_example ORDER BY id) TO STDOUT", nullptr);
        out->get_resp()->set_size_limit(64 * 1024);
        out->get_resp()->set_copy_sink([&](const void *, size_t size) {
            bytes += size;
            return true;
        }, 64 * 1024);
        ok = run(out);
        if (ok) std::cout << "Consumed " << bytes << " bytes\n";
    }
    bool closed = run(conn.create_disconnect_task(nullptr));
    conn.deinit();
    return ok && closed ? 0 : 1;
}
```

COPY OUT sink **同步运行在 Workflow poller 上**，必须短小、不阻塞、不抛异常。数据指针仅在当前调用内有效。每次接收完整的 CopyData 载荷，但不能普遍假设每帧都对应完整一行。示例通过计数字节消费数据，不保存载荷。若交给其他线程，必须使用有界队列，队列满时返回 false；此 API 没有异步暂停/恢复背压。

`set_copy_sink(sink, max_frame_bytes)` 限制单个 CopyData 载荷。流式读取最多保留一帧，以及**总计 64 KiB 控制消息字节**；后者还受响应 `set_size_limit()` 的更小值限制。响应限制控制缓冲/控制消息，不限制流式数据累计总量。流式载荷不会出现在 `get_copy_data()` 中。不设置 sink 时，COPY OUT 在响应大小限制内缓存数据。

帧或控制消息过大返回 `WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE`，sink 返回 false 则返回 `WFT_ERR_POSTGRES_STREAM_ABORTED`。两者都会关闭 socket，固定会话重新使用前需显式断连重置。后续出错时，部分输出可能已经交付给消费者。

## URL 与 TLS

默认明文连接使用 `postgres://user:password@host:5432/database` 或 `postgresql://...`。**支持的 TLS 协议头为 `postgresqls://...`**，始终使用 PostgreSQL SSLRequest/STARTTLS；不支持 `postgress://`。明文协议头也可通过 `sslmode=require`、`verify-ca` 或 `verify-full` 启用 TLS。没有机会式回退明文；`postgresqls://` 上的 `sslmode=disable` 也不会关闭 TLS。

| 选项 | 含义 |
|---|---|
| `sslmode=disable` | 明文协议头上使用明文 |
| `sslmode=require` | 要求加密，不验证证书 |
| `sslmode=verify-ca` | 验证证书信任链 |
| `sslmode=verify-full` | 验证信任链和服务端主机名 |
| `sslrootcert=/path/to/ca.pem` | 验证所用 CA 文件；未指定时使用系统信任路径 |
| `application_name`、`client_encoding`、`timezone`、`options` | 启动参数，默认编码 UTF8 |
| `pgparam.NAME=value` | 额外启动参数 |
| `protocol_version` 或 `protocol-version` | 十进制协议版本，如 `196608`（3.0）、`196610`（3.2，默认） |
| `transaction` | 内部固定会话路由身份；建议使用 `WFPostgresConnection` |

凭据、数据库名和参数值中的保留字符应百分号编码，例如 `@` 为 `%40`、`&` 为 `%26`、`+` 为 `%2B`。这里不是表单解码，直接写出的 `+` 仍然是 `+`。非法转义和解码后的 NUL 会被拒绝。查询参数名不区分大小写，重复时最后一个值生效。默认端口为 5432。不要记录含凭据的 URL。`init(url, SSL_CTX*)` 会保留自定义上下文的引用；请自行配置该上下文的信任策略。

## 错误处理

始终检查 `PostgresStatus`。SQL 错误带 PostgreSQL SQLSTATE；传输错误使用 Workflow 状态和错误值（包括 `ECONNRESET`、`ETIMEDOUT` 和 TLS 错误）；非法 URL 使用 Workflow URI 错误。下表插件错误在 `WFPostgresError.h` 的 `wfpg` 命名空间中声明，以 `WFT_STATE_TASK_ERROR` 报告。

| 错误后缀（前缀 `WFT_ERR_POSTGRES_`） | 数值 | 含义 |
|---|---|---|
| `SSL_NOT_SUPPORTED` | 14001 | 服务端拒绝 SSLRequest |
| `SSL_INIT_FAILED` | 14002 | TLS 上下文或握手初始化失败 |
| `AUTH_FAILED` | 14003 | 认证失败 |
| `UNSUPPORTED_AUTH` | 14004 | 不支持的认证方式 |
| `PROTOCOL_NOT_SUPPORTED` | 14005 | 不支持的协商协议版本 |
| `PROTOCOL_ERROR` | 14006 | 启动或协议违例 |
| `BAD_RESPONSE` | 14007 | 响应格式错误 |
| `SSL_CERT_FAILED` | 14008 | 信任配置或证书错误 |
| `BUSY` | 14009 | 固定会话操作重叠 |
| `NO_ACTIVE_QUERY` | 14010 | 空闲或过期取消 |
| `RESPONSE_TOO_LARGE` | 14011 | 响应、帧、控制消息或通知积压超限 |
| `STREAM_ABORTED` | 14012 | COPY sink 拒绝数据帧 |

中止的操作或未知的执行结果不能直接盲目重放。先通过成功断连重置受保护的固定会话，再由应用决定是否重试。

## 开源协议

Apache License 2.0
