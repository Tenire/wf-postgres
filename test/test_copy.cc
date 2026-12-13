#include "workflow/WFFacilities.h"
#include "workflow/Workflow.h"
#include "WFPostgresConnection.h"
#include "WFPostgresError.h"
#include "PostgresResult.h"

#include <chrono>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace wfpg;
using namespace wfpg::protocol;

namespace {
int failures = 0;

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

bool ok(WFPostgresTask *task)
{
    return task->get_state() == WFT_STATE_SUCCESS && !task->get_resp()->is_error();
}

// Wait for series completion, after the task callback and task teardown.
void run(WFPostgresConnection& conn, const std::string& sql,
         postgres_callback_t callback,
         const std::function<void(WFPostgresTask *)>& configure = {})
{
    WFFacilities::WaitGroup done(1);
    WFPostgresTask *task = conn.create_query_task(sql, std::move(callback));
    if (configure) configure(task);
    SeriesWork *series = Workflow::create_series_work(task, [&](const SeriesWork *) {
        done.done();
    });
    series->start();
    done.wait();
}

bool query(WFPostgresConnection& conn, const std::string& sql)
{
    bool success = false;
    run(conn, sql, [&](WFPostgresTask *task) { success = ok(task); });
    require(success, "SQL setup or recovery failed");
    return success;
}

void disconnect(WFPostgresConnection& conn)
{
    WFFacilities::WaitGroup done(1);
    WFPostgresTask *task = conn.create_disconnect_task([](WFPostgresTask *t) {
        require(ok(t), "explicit disconnect failed");
    });
    Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
    done.wait();
}

bool begin_copy(WFPostgresConnection& conn)
{
    bool ready = false;
    run(conn, "COPY copy_input (id, val) FROM STDIN", [&](WFPostgresTask *task) {
        ready = ok(task) && task->get_resp()->is_copy_in();
    });
    require(ready, "COPY IN did not return CopyInResponse");
    return ready;
}

void check_input(WFPostgresConnection& conn)
{
    run(conn, "SELECT id, val FROM copy_input ORDER BY id", [](WFPostgresTask *task) {
        require(ok(task), "COPY IN data query failed");
        if (!ok(task)) return;
        PostgresResultCursor cursor(*task->get_resp());
        std::vector<PostgresCellView> row;
        const char *values[] = {"alpha", "beta", "gamma"};
        for (int64_t expected = 1; expected <= 3; ++expected) {
            int64_t id = 0;
            std::string value;
            bool match = cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 2 &&
                         row[0].try_get(id) && row[1].try_get(value) &&
                         id == expected && value == values[expected - 1];
            require(match, "COPY IN data or ordering mismatch");
        }
        require(cursor.fetch_row(row) == PostgresFetch::End && !cursor.failed(),
                "COPY IN has unexpected extra rows");
    });
}

void copy_in(WFPostgresConnection& conn)
{
    if (!query(conn, "CREATE TEMP TABLE copy_input (id integer PRIMARY KEY, val text)")) {
        disconnect(conn);
        return;
    }
    if (!begin_copy(conn)) {
        disconnect(conn);
        return;
    }
    // Exactly one continuation task: three separate d messages followed by c.
    run(conn, "", [](WFPostgresTask *task) {
        require(ok(task), "batched COPY IN failed");
        if (ok(task)) {
            PostgresResultCursor cursor(*task->get_resp());
            require(cursor.get_command_tag() == "COPY 3" && cursor.get_affected_rows() == 3,
                    "COPY IN affected rows mismatch");
        }
    }, [](WFPostgresTask *task) {
        task->get_req()->append_copy_data(std::string("1\talpha\n2\tbe"));
        task->get_req()->append_copy_data(std::string("ta\n3\tgam"));
        task->get_req()->append_copy_data(std::string("ma\n"));
        task->get_req()->finish_copy();
    });
    check_input(conn);

    if (begin_copy(conn)) {
        run(conn, "", [](WFPostgresTask *task) {
            require(task->get_state() == WFT_STATE_SUCCESS &&
                    task->get_resp()->get_sql_state() == "22P02" &&
                    task->get_resp()->get_transaction_state() == 'I',
                    "malformed autocommit COPY did not roll back");
        }, [](WFPostgresTask *task) {
            task->get_req()->append_copy_data("4\tdelta\n");
            task->get_req()->append_copy_data("invalid\tbroken\n");
            task->get_req()->finish_copy();
        });
        check_input(conn);
    }
    if (query(conn, "BEGIN") && begin_copy(conn)) {
        run(conn, "", [](WFPostgresTask *task) {
            require(task->get_state() == WFT_STATE_SUCCESS && task->get_resp()->is_error() &&
                    task->get_resp()->get_sql_state() == "22P02" &&
                    task->get_resp()->get_transaction_state() == 'E',
                    "malformed COPY row did not fail the transaction");
        }, [](WFPostgresTask *task) {
            task->get_req()->append_copy_data(std::string("4\tdelta\n"));
            task->get_req()->append_copy_data(std::string("invalid\tbroken\n"));
            task->get_req()->append_copy_data(std::string("5\tepsilon\n"));
            task->get_req()->finish_copy();
        });
        run(conn, "ROLLBACK", [](WFPostgresTask *task) {
            require(task->get_state() == WFT_STATE_SYS_ERROR && task->get_error() == ECONNRESET,
                    "failed transaction ran ROLLBACK on a new session");
        });
    }
    disconnect(conn);

    if (query(conn, "CREATE TEMP TABLE copy_input (id integer, val text)") && begin_copy(conn)) {
        run(conn, "", [](WFPostgresTask *task) {
            require(task->get_state() == WFT_STATE_SUCCESS && task->get_resp()->is_error() &&
                    task->get_resp()->get_sql_state() == "57014",
                    "CopyFail did not produce the server COPY cancellation error");
        }, [](WFPostgresTask *task) {
            task->get_req()->set_copy_fail("intentional COPY test cancellation");
        });
        run(conn, "SELECT count(*) FROM copy_input", [](WFPostgresTask *task) {
            require(ok(task), "query after CopyFail failed");
            if (!ok(task)) return;
            PostgresResultCursor cursor(*task->get_resp());
            std::vector<PostgresCellView> row;
            int64_t count = -1;
            require(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 &&
                    row[0].try_get(count) && count == 0,
                    "CopyFail left committed rows");
        });
    }
    disconnect(conn);
}

void buffered_copy(WFPostgresConnection& conn)
{
    run(conn, "COPY (SELECT v FROM (VALUES ('A'), ('B'), ('C')) AS t(v) ORDER BY v) TO STDOUT; SELECT 42",
        [](WFPostgresTask *task) {
            require(ok(task), "buffered COPY OUT failed");
            if (!ok(task)) return;
            PostgresResponse& response = *task->get_resp();
            require(response.is_copy_out() && response.is_copy_done(), "buffered COPY flags missing");
            require(response.get_copy_data() == std::vector<std::string>({"A\n", "B\n", "C\n"}),
                    "buffered COPY payload mismatch");
            PostgresResultCursor cursor(response);
            std::vector<PostgresCellView> row;
            require(cursor.get_command_tag() == "COPY 3" && cursor.get_affected_rows() == 3,
                    "buffered COPY cursor command mismatch");
            for (const char *expected : {"A\n", "B\n", "C\n"}) {
                std::string data;
                require(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 &&
                        row[0].try_get(data) && data == expected, "buffered COPY cursor payload mismatch");
            }
            require(cursor.fetch_row(row) == PostgresFetch::End && !cursor.failed(),
                    "buffered COPY cursor did not terminate");
            require(cursor.next_result_set(), "cursor lost result following COPY");
            int64_t answer = 0;
            require(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 &&
                    row[0].try_get(answer) && answer == 42,
                    "cursor result following COPY corrupted");
            require(cursor.fetch_row(row) == PostgresFetch::End && !cursor.next_result_set() &&
                    !cursor.failed(), "buffered COPY cursor termination mismatch");
        });
}

void streamed_copy(WFPostgresConnection& conn)
{
    const size_t rows = 4096;
    const size_t width = 768;
    size_t frames = 0, bytes = 0;
    bool ordered = true, bounded = true;
    run(conn, "COPY (SELECT i, repeat('x', 768) FROM generate_series(1,4096) AS s(i) ORDER BY i) TO STDOUT",
        [&](WFPostgresTask *task) {
            require(ok(task), "streaming COPY OUT failed");
            require(ordered && frames == rows && bytes > 2 * 1024 * 1024,
                    "streamed COPY payload count, order or size mismatch");
            require(bounded && task->get_resp()->get_buf_size() <= 64 * 1024,
                    "streamed COPY retained more than 64 KiB");
            require(task->get_resp()->is_copy_out() && task->get_resp()->is_copy_done(),
                    "streamed COPY completion flags missing");
            require(task->get_resp()->get_copy_data().empty(), "streamed COPY buffered payloads");
            if (ok(task)) {
                PostgresResultCursor cursor(*task->get_resp());
                require(cursor.get_affected_rows() == rows, "streamed COPY command row count mismatch");
            }
        }, [&](WFPostgresTask *task) {
            PostgresResponse *response = task->get_resp();
            response->set_copy_sink([&, response](const void *data, size_t size) {
                ++frames;
                bytes += size;
                const std::string prefix = std::to_string(frames) + '\t';
                const char *payload = static_cast<const char *>(data);
                bool match = size == prefix.size() + width + 1;
                if (match) {
                    match = std::memcmp(payload, prefix.data(), prefix.size()) == 0 && payload[size - 1] == '\n';
                    for (size_t i = prefix.size(); i + 1 < size && match; ++i)
                        match = payload[i] == 'x';
                }
                ordered = ordered && match;
                bounded = bounded && response->get_buf_size() <= 64 * 1024;
                // Bounded backpressure: only eight short delays for the entire stream.
                if (frames % 512 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return true;
            }, 64 * 1024);
        });
}

void failure_cases(WFPostgresConnection& conn)
{
    size_t calls = 0;
    run(conn, "COPY (SELECT i FROM generate_series(1,1000) AS s(i) ORDER BY i) TO STDOUT",
        [&](WFPostgresTask *task) {
            require(calls == 3 && task->get_state() == WFT_STATE_TASK_ERROR &&
                    task->get_error() == wfpg::WFT_ERR_POSTGRES_STREAM_ABORTED,
                    "sink rejection did not abort with STREAM_ABORTED");
        }, [&](WFPostgresTask *task) {
            task->get_resp()->set_copy_sink([&](const void *, size_t) { return ++calls < 3; }, 1024);
        });
    disconnect(conn);

    calls = 0;
    run(conn, "COPY (SELECT repeat('x', 2048)) TO STDOUT", [&](WFPostgresTask *task) {
        require(calls == 0 && task->get_state() == WFT_STATE_TASK_ERROR &&
                task->get_error() == wfpg::WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE,
                "oversized CopyData frame did not fail before sink delivery");
    }, [&](WFPostgresTask *task) {
        task->get_resp()->set_copy_sink([&](const void *, size_t) { ++calls; return true; }, 128);
    });
    disconnect(conn);

    run(conn, "COPY (SELECT repeat('x', 512)) TO STDOUT", [](WFPostgresTask *task) {
        require(task->get_state() == WFT_STATE_TASK_ERROR &&
                task->get_error() == wfpg::WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE,
                "buffered COPY response size limit was not enforced");
    }, [](WFPostgresTask *task) { task->get_resp()->set_size_limit(128); });
    disconnect(conn);
    query(conn, "SELECT 1");
}
} // namespace

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "Expected one PostgreSQL URL argument\n";
        return 2;
    }
    WFPostgresConnection conn(301);
    if (conn.init(argv[1]) != 0) {
        std::cerr << "Connection initialization failed\n";
        return 1;
    }
    copy_in(conn);
    buffered_copy(conn);
    streamed_copy(conn);
    failure_cases(conn);
    disconnect(conn);
    conn.deinit();
    if (!failures) std::cout << "PASS COPY input, buffered output, streaming and limits\n";
    return failures ? 1 : 0;
}
