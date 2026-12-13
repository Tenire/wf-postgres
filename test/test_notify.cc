#include "workflow/WFFacilities.h"
#include "workflow/WFTaskFactory.h"
#include "workflow/Workflow.h"
#include "WFPostgresConnection.h"

#include <cerrno>
#include <chrono>
#include <iostream>
#include <thread>

using namespace wfpg;
using namespace wfpg::protocol;

namespace {
std::string channel;
const int deadline_ms = 3000;

struct Result {
    int state = -1;
    int error = 0;
    bool sql_error = false;
    size_t notifications = 0;
    bool matched = false;
};

void record(Result& result, WFPostgresTask *task, const char *payload = nullptr)
{
    result.state = task->get_state();
    result.error = task->get_error();
    result.sql_error = task->get_resp()->is_error();
    const auto& notifications = task->get_resp()->get_notifications();
    result.notifications = notifications.size();
    result.matched = payload && notifications.size() == 1 &&
                     notifications.front().channel == channel &&
                     notifications.front().payload == payload;
}

bool require(bool condition, const char *message)
{
    if (!condition) std::cerr << "FAIL: " << message << '\n';
    return condition;
}

bool succeeded(const Result& result)
{
    return result.state == WFT_STATE_SUCCESS && !result.sql_error;
}

// The series callback runs after task callbacks and teardown, so no work
// retains references to the local results when these helpers return.
void run(WFPostgresTask *task)
{
    WFFacilities::WaitGroup done(1);
    Workflow::create_series_work(task, [&](const SeriesWork *) { done.done(); })->start();
    done.wait();
}

void bound_query(WFPostgresTask *task)
{
    task->set_send_timeout(deadline_ms);
    task->set_receive_timeout(deadline_ms);
    task->set_watch_timeout(deadline_ms);
}

Result query(WFPostgresConnection& conn, const std::string& sql)
{
    Result result;
    auto *task = conn.create_query_task(sql, [&](WFPostgresTask *t) { record(result, t); });
    bound_query(task);
    run(task);
    return result;
}

Result notification(WFPostgresConnection& conn, const char *payload, int timeout = deadline_ms)
{
    Result result;
    run(conn.create_notify_task(timeout, [&](WFPostgresTask *task) {
        record(result, task, payload);
    }));
    return result;
}

bool expect_notification(const Result& result, const char *message)
{
    return require(succeeded(result) && result.matched, message);
}

struct Exchange {
    Result received;
    Result sent;
};

Exchange wait_with_sender(WFPostgresConnection& listener, WFPostgresConnection& sender,
                          const std::string& sql, const char *payload, int timeout)
{
    Exchange result;
    WFFacilities::WaitGroup done(2);
    auto *wait = listener.create_notify_task(timeout, [&](WFPostgresTask *task) {
        record(result.received, task, payload);
    });
    auto *send = sender.create_query_task(sql, [&](WFPostgresTask *task) {
        record(result.sent, task);
    });
    bound_query(send);
    auto *timer = WFTaskFactory::create_timer_task(100000, nullptr);
    auto *send_series = Workflow::create_series_work(timer, [&](const SeriesWork *) {
        done.done();
    });
    *send_series << send;
    auto *wait_series = Workflow::create_series_work(wait, [&](const SeriesWork *) {
        done.done();
    });
    wait_series->start();
    send_series->start();
    done.wait();
    return result;
}

bool exercise(WFPostgresConnection& listener, WFPostgresConnection& sender)
{
    if (!require(succeeded(query(listener, "SELECT 1")), "listener setup failed")) return false;
    channel = "wfpg_notify_" + std::to_string(listener.get_backend_pid());
    if (!require(succeeded(query(listener, "LISTEN " + channel)), "LISTEN failed"))
        return false;

    // PostgreSQL delivers this connection's own committed notifications before
    // ReadyForQuery; normal query completion must preserve all three for waits.
    Result self = query(listener,
        "BEGIN;"
        "SELECT pg_notify('" + channel + "', 'self_first');"
        "SELECT pg_notify('" + channel + "', 'self_second');"
        "SELECT pg_notify('" + channel + "', 'self_third');"
        "COMMIT;");
    if (!require(succeeded(self), "self-notification transaction failed")) return false;
    if (!expect_notification(notification(listener, "self_first"),
                             "first queued self notification was not delivered alone")) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!expect_notification(notification(listener, "self_second"),
                             "second self notification was not retained in order")) return false;
    if (!expect_notification(notification(listener, "self_third"),
                             "third self notification was not retained in order")) return false;

    Exchange active = wait_with_sender(listener, sender,
        "BEGIN;"
        "SELECT pg_notify('" + channel + "', 'sender_first');"
        "SELECT pg_notify('" + channel + "', 'sender_second');"
        "SELECT pg_notify('" + channel + "', 'sender_third');"
        "COMMIT;",
        "sender_first", deadline_ms);
    if (!require(succeeded(active.sent), "independent notification transaction failed")) return false;
    if (!expect_notification(active.received,
                             "active wait did not deliver only the first sender notification")) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!expect_notification(notification(listener, "sender_second"),
                             "second sender notification was not retained in order")) return false;
    if (!expect_notification(notification(listener, "sender_third"),
                             "third sender notification was not retained in order")) return false;

    if (!require(succeeded(query(listener, "UNLISTEN " + channel)), "UNLISTEN failed"))
        return false;
    Exchange unlistened = wait_with_sender(listener, sender,
        "SELECT pg_notify('" + channel + "', 'after_unlisten')", nullptr, 700);
    bool good = require(succeeded(unlistened.sent), "sender after UNLISTEN failed");
    good = require(unlistened.received.state == WFT_STATE_SYS_ERROR &&
                   unlistened.received.error == ETIMEDOUT &&
                   unlistened.received.notifications == 0,
                   "UNLISTEN wait did not expire with SYS_ERROR/ETIMEDOUT") && good;

    Result after_loss = notification(listener, nullptr, 300);
    good = require(after_loss.state == WFT_STATE_SYS_ERROR && after_loss.error == ECONNRESET,
                   "notification wait implicitly reattached after connection loss") && good;
    Result query_after_loss = query(listener, "SELECT 1");
    good = require(query_after_loss.state == WFT_STATE_SYS_ERROR &&
                   query_after_loss.error == ECONNRESET,
                   "query implicitly reattached after notification connection loss") && good;
    return good;
}

bool disconnect(WFPostgresConnection& conn)
{
    Result result;
    auto *task = conn.create_disconnect_task([&](WFPostgresTask *t) { record(result, t); });
    bound_query(task);
    run(task);
    conn.deinit();
    return require(succeeded(result), "explicit disconnect failed");
}
} // namespace

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "Usage: " << argv[0] << " <postgres_url>\n";
        return 1;
    }

    WFPostgresConnection listener(83001);
    WFPostgresConnection sender(83002);
    if (!require(listener.init(argv[1]) == 0, "listener init failed")) return 1;
    if (!require(sender.init(argv[1]) == 0, "sender init failed")) {
        disconnect(listener);
        return 1;
    }

    bool good = exercise(listener, sender);
    good = disconnect(listener) && good;
    good = disconnect(sender) && good;
    if (good) std::cout << "PASS: queued notifications, active waits, UNLISTEN and loss continuity\n";
    return good ? 0 : 1;
}
