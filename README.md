# WFPostgres: Asynchronous PostgreSQL Client for C++ Workflow

[English](README.md) | [中文说明](README_zh.md)

WFPostgres implements the PostgreSQL frontend/backend wire protocol for [Sogou Workflow](https://github.com/sogou/workflow), without libpq. It supports C++11, simple and extended queries, typed parameters and results, fixed connections, COPY, LISTEN/NOTIFY, cancellation, and protocol 3.0/3.2 negotiation.

## Build and test

Requires C++11, Workflow and OpenSSL 3. For a local Workflow build, pass `-DWORKFLOW_DIR=/path/to/workflow` to CMake.

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DBUILD_TUTORIAL=ON
cmake --build build -j
export WFPG_TEST_URL='postgres://user:password@127.0.0.1:5432/testdb'
export WFPG_TEST_SSL_URL='postgresqls://user:password@localhost:5432/testdb'
ctest --test-dir build --output-on-failure
```

Use a disposable database and a role allowed to create tables and run the integration tests. Set both environment variables to exercise plain and TLS connections. Tests requiring a live server are skipped or omitted when their URL is absent. For Xmake, export the variables **before configuring**, since live test registration reads them at configuration time:

```sh
xmake f --tests=true
xmake
xmake test -j1
```

Set `WFPG_TEST_NO_SSL_URL` to an additional non-TLS server for the SSL refusal case. Use `ctest --test-dir build -L unit` or `xmake test -g unit` for offline tests.

For CMake consumers, define your executable and then link the subdirectory target:

```cmake
add_subdirectory(wf-postgres)
target_link_libraries(my_app PRIVATE wfpg::wf_postgres)
```

Public headers are in `include/`; runnable programs are in [`tutorial/`](tutorial/). No server/proxy API is provided.

## Query, binary parameters and results

Each C++ block below is a separate program. Change the example URL for your server. Start a `SeriesWork` explicitly and signal its completion callback; a task callback can enqueue further tasks, so it is too early to treat that callback as series completion.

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

`set_query(sql)` uses simple query; `set_query(sql, bind_params(...))` uses extended query. Bind values rather than interpolating untrusted SQL. Parameters own their bytes. Boolean, signed integers, supported unsigned integers, float/double, and BYTEA use binary binding; `uint64_t` uses text NUMERIC. Strings use text; use the typed helpers for NUMERIC, JSON/JSONB, UUID, dates/timestamps and arrays. A `std::vector<uint8_t>` is BYTEA, including an empty vector. `PostgresValue::bytea(nullptr, 0)` is SQL NULL; a non-null pointer with length zero is empty BYTEA.

`set_result_format(1)` requests binary results for an extended query; the default is text. Decode through `PostgresCellView::try_get(out)` with a compatible type. BYTEA decodes to `std::vector<uint8_t>` in both text and binary formats. NULL and invalid/unsupported conversions return false without changing `out`; use `is_null()` to distinguish NULL. Arrays preserve dimensions, lower bounds, element OID and NULLs in row-major order.

Use `auto name = row[0].as<std::string>();` to keep a decoded value after reusing or destroying the row. `auto cell = row[0];` only copies a view. Keep the row or array in a named variable before indexing it.

`as<T>()` throws `std::invalid_argument` for SQL NULL or a failed conversion. `row[1].value_or<int64_t>(0)` substitutes zero only for SQL NULL, not malformed or out-of-range input. Prefer `try_get(out)` in callbacks; never let exceptions escape into Workflow.

### Status and lifetime

- `get_status(task)` / `PostgresStatus::from_task(task)` copies the outcome: transport/task failure takes precedence over a server SQL error. Inspect `kind()`, `transport_state()`, `transport_error()`, `sqlstate()`, `message()` and `server_error()` as appropriate. `WFT_STATE_SUCCESS` alone does not imply SQL success.
- `PostgresResult result(*task)` moves the response out of the task and copies its status. Retain the result itself outside the callback if you need it later; do not read the moved-from task response. Constructing a result from a response alone cannot recover a transport error.
- Fetch into `PostgresRowView` to borrow a row from the result or `PostgresRow` to keep an independent copy. Views survive cursor destruction and result-set changes, but moving, modifying or destroying their owner invalidates them.
- For single-column results, `cursor.fetch_cell(cell)` reads one row into a borrowed `PostgresCellView` without allocating a row container. SQL NULL returns `Row`; a row with zero or multiple columns returns `Error`. To require exactly one row, check that the next fetch returns `End`.
- Check `PostgresFetch::Error` or `cursor.failed()` when iterating, and use `next_result_set()` for multiple results. Keep the result alive for every cursor/view that borrows it.

## Fixed connections and transaction failures

Use a distinct connection ID for each independent logical session. The following blocking wrapper is for a caller thread, never a Workflow callback or poller. Each step starts its own series and waits for **series** completion. It stops at the first failed step and never commits after failure.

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

A server response with `ReadyForQuery='E'` closes the socket immediately and preserves the original transaction error. Do not enqueue a compensating `ROLLBACK` or `COMMIT` on a replacement session: further SQL is guarded with `ECONNRESET`. Successfully execute `create_disconnect_task()` to reset the logical session before reuse. If a connection is lost during a transaction/COPY or execution becomes uncertain, the same reset is required; inspect `outcome_unknown()` rather than assuming rollback or success.

After idle loss in confirmed state `'I'`, an ordinary query can reconnect. A new session loses temporary tables, settings, prepared statements and LISTEN subscriptions. SQL is not automatically replayed after it may have been sent. COPY continuation and notification waits require the original session. Concurrent operations on one fixed identity fail at dispatch with `WFT_ERR_POSTGRES_BUSY`; tasks can be built ahead for serial dispatch. Admission is released before the task callback.

Tasks retain configuration and logical session state independently of the connection handle. Callback captures must still remain alive. `deinit()` releases handle references; use a disconnect task to close/reset the session. Task `set_keep_alive()` takes milliseconds (defaults: pooled 30 seconds, fixed 3600 seconds); failed transactions override it. `get_last_transaction_state()` reports the last confirmed state. `create_cancel_task()` cancels only the active operation; it does not reset a session, and idle/stale cancellation returns `WFT_ERR_POSTGRES_NO_ACTIVE_QUERY`.

## LISTEN / NOTIFY

Subscribe first on a fixed connection. A notification wait takes an explicit timeout in milliseconds and returns one notification, retaining additional notifications in arrival order. This example sends a committed self-notification so it needs no second process; a production publisher normally uses another connection.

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

On fixed connections, notifications observed during ordinary queries are queued for later waits. At most **1024 pending notifications** are retained; overflow fails with `WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE` and closes the connection. Consume them promptly. Wait timeout reports `WFT_STATE_SYS_ERROR`/`ETIMEDOUT` and loses the listening connection; reset via a successful disconnect, establish the new session and issue LISTEN again. A wait never silently reconnects and restores a subscription. Neither a timeout nor a reconnect restores missed notifications.

## COPY IN and bounded COPY OUT

COPY IN is a two-task exchange on a fixed connection: first receive `CopyInResponse`, then send a batch of `CopyData` frames followed by `CopyDone` in **one continuation request**. There is no server acknowledgement per data frame; do not wait for completion of a data-only task before sending the finish. `set_copy_data()` replaces the batch; use `append_copy_data()` to append and `finish_copy()` once to terminate it. Check both return values. The request size limit bounds the entire encoded batch, including five bytes per data frame and five bytes for CopyDone.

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

The COPY OUT sink is **synchronous and runs on the Workflow poller**. Keep it short, nonblocking and nonthrowing; the payload pointer is valid only during that call. It receives a complete CopyData payload, which is not a general row-boundary guarantee. This example consumes data by counting bytes without retaining it. If handing data to another thread, use a bounded queue and return false when it cannot accept a frame; this API has no asynchronous pause/resume backpressure.

`set_copy_sink(sink, max_frame_bytes)` bounds each CopyData payload. Streaming retains at most one frame plus **64 KiB total control-message bytes**, further capped by the response `set_size_limit()`. That response limit bounds buffered/control bytes, not total streamed data. Streamed payloads are not returned by `get_copy_data()`. Without a sink, COPY OUT buffers payloads under the response size limit. Oversized frames/control data return `WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE`; a false sink result returns `WFT_ERR_POSTGRES_STREAM_ABORTED`. Both close the socket and require an explicit disconnect/reset before fixed-session reuse. Partial streamed output can already have reached the consumer when a later error occurs.

## URLs and TLS

Use `postgres://user:password@host:5432/database` or `postgresql://...` for plaintext by default. **`postgresqls://...` is the supported TLS scheme** and always requests PostgreSQL SSLRequest/STARTTLS; `postgress://` is unsupported. Plain schemes also enable TLS with `sslmode=require`, `verify-ca` or `verify-full`. There is no opportunistic plaintext fallback. `sslmode=disable` does not disable TLS for `postgresqls://`.

| Option | Meaning |
|---|---|
| `sslmode=disable` | Plaintext on a plain scheme |
| `sslmode=require` | Require encryption without certificate verification |
| `sslmode=verify-ca` | Require a trusted certificate chain |
| `sslmode=verify-full` | Verify the chain and server hostname |
| `sslrootcert=/path/to/ca.pem` | CA file for verification; otherwise system trust paths |
| `application_name`, `client_encoding`, `timezone`, `options` | Startup parameters (default encoding UTF8) |
| `pgparam.NAME=value` | Additional startup parameter |
| `protocol_version` or `protocol-version` | Decimal wire version, e.g. `196608` (3.0), `196610` (3.2, default) |
| `transaction` | Internal fixed-session routing identity; prefer `WFPostgresConnection` |

Percent-encode reserved characters in credentials, database names and option values (`@` as `%40`, `&` as `%26`, `+` as `%2B`); decoding is percent decoding, not form decoding, so literal `+` remains `+`. Malformed escapes and decoded NULs are rejected. Query keys are case-insensitive and the last duplicate wins. The default port is 5432. Keep credentials out of logs. With `init(url, SSL_CTX*)`, the library retains a reference to the custom context; configure its trust policy yourself.

## Errors

Always inspect `PostgresStatus`. SQL errors carry PostgreSQL SQLSTATE; transport errors use Workflow state/error values (including `ECONNRESET`, `ETIMEDOUT` and TLS errors). Invalid URLs use Workflow URI errors. Plugin errors below are declared in namespace `wfpg` by `WFPostgresError.h`, and are reported as `WFT_STATE_TASK_ERROR`.

| Error suffix (`WFT_ERR_POSTGRES_`) | Value | Meaning |
|---|---|---|
| `SSL_NOT_SUPPORTED` | 14001 | Server rejected SSLRequest |
| `SSL_INIT_FAILED` | 14002 | TLS context/handshake setup failed |
| `AUTH_FAILED` | 14003 | Authentication failed |
| `UNSUPPORTED_AUTH` | 14004 | Unsupported authentication method |
| `PROTOCOL_NOT_SUPPORTED` | 14005 | Unsupported negotiated protocol |
| `PROTOCOL_ERROR` | 14006 | Startup/protocol violation |
| `BAD_RESPONSE` | 14007 | Malformed backend response |
| `SSL_CERT_FAILED` | 14008 | Trust configuration/certificate failure |
| `BUSY` | 14009 | Overlapping fixed-session operation |
| `NO_ACTIVE_QUERY` | 14010 | Idle or stale cancellation |
| `RESPONSE_TOO_LARGE` | 14011 | Response/frame/control/backlog limit exceeded |
| `STREAM_ABORTED` | 14012 | COPY sink rejected a frame |

An aborted operation or uncertain outcome is not safe to replay blindly. Reset a guarded fixed session with a successful disconnect, then decide at the application level whether to retry.

## License

Apache License 2.0
