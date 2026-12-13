#include "workflow/WFTaskFactory.h"
#include "workflow/Workflow.h"
#include "workflow/URIParser.h"
#include "workflow/StringUtil.h"
#include "WFPostgresConnection.h"
#include "WFPostgresError.h"
#include "PostgresResult.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace wfpg;
using namespace wfpg::protocol;
using Clock = std::chrono::steady_clock;

static void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct Completion {
    std::mutex mutex;
    std::condition_variable changed;
    bool done = false;

    void finish()
    {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        changed.notify_all();
    }

    void wait_until(Clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!changed.wait_until(lock, deadline, [&] { return done; })) {
            std::cerr << "FAIL: task completion deadline exceeded\n";
            std::exit(1);
        }
    }

    void wait() { wait_until(Clock::now() + std::chrono::seconds(10)); }
};

struct Result : Completion {
    int state = -1;
    int error = 0;
    bool sql_error = false;
    int32_t pid = 0;
    char transaction = 0;
    PostgresFetch fetched = PostgresFetch::End;
    PostgresRow row;
};

static void capture(WFPostgresTask *task, const std::shared_ptr<Result>& result)
{
    result->state = task->get_state();
    result->error = task->get_error();
    auto *resp = task->get_resp();
    result->sql_error = resp->is_error();
    result->pid = resp->get_backend_pid();
    result->transaction = resp->get_transaction_state();
    if (result->state == WFT_STATE_SUCCESS && !result->sql_error) {
        PostgresResultCursor cursor(*resp);
        result->fetched = cursor.fetch_row(result->row);
    }
}

static postgres_callback_t callback(const std::shared_ptr<Result>& result)
{
    return [result](WFPostgresTask *task) {
        capture(task, result);
        result->finish();
    };
}

static void configure(WFPostgresTask *task)
{
    task->set_send_timeout(5000);
    task->set_receive_timeout(5000);
    task->set_watch_timeout(5000);
    task->set_keep_alive(60000);
}

static bool ok(const Result& result)
{
    return result.state == WFT_STATE_SUCCESS && !result.sql_error;
}

static std::shared_ptr<Result> query(WFPostgresConnection& conn,
                                      const std::string& sql)
{
    auto result = std::make_shared<Result>();
    auto *task = conn.create_query_task(sql, callback(result));
    configure(task);
    task->start();
    result->wait();
    return result;
}

template<class T>
static T cell(const Result& result, size_t index)
{
    require(ok(result) && result.fetched == PostgresFetch::Row &&
            index < result.row.size(), "missing successful result row");
    T value;
    PostgresCellView view = result.row[index];
    require(view.try_get(value), "result cell conversion failed");
    return value;
}

static void disconnect(WFPostgresConnection& conn)
{
    auto result = std::make_shared<Result>();
    auto *task = conn.create_disconnect_task(callback(result));
    configure(task);
    task->start();
    result->wait();
    require(ok(*result), "disconnect failed");
}

static std::string lower(std::string value)
{
    for (size_t i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    return value;
}

static std::string parameter(const std::string& url, const std::string& key,
                              const std::string& value)
{
    const size_t fragment_pos = url.find('#');
    const std::string base = url.substr(0, fragment_pos);
    const std::string fragment = fragment_pos == std::string::npos ? "" : url.substr(fragment_pos);
    const size_t query_pos = base.find('?');
    const std::string head = base.substr(0, query_pos);
    const std::string query_string = query_pos == std::string::npos ? "" : base.substr(query_pos + 1);
    const std::map<std::string, std::string> params = URIParser::split_query(query_string);
    std::string encoded;
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (lower(it->first) == lower(key))
            continue;
        if (!encoded.empty())
            encoded += '&';
        encoded += it->first + "=" + it->second;
    }
    if (!encoded.empty())
        encoded += '&';
    encoded += key + "=" + StringUtil::url_encode_component(value);
    return head + "?" + encoded + fragment;
}

struct PrepareGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
    bool timed_out = false;
    int calls = 0;

    void hold()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++calls;
        entered = true;
        changed.notify_all();
        if (!changed.wait_until(lock, Clock::now() + std::chrono::seconds(15),
                                [&] { return released; }))
            timed_out = true;
    }

    void await_entry()
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_until(lock, Clock::now() + std::chrono::seconds(5),
                                   [&] { return entered; }), "prepare gate was not entered");
    }

    void release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        changed.notify_all();
    }

    void check()
    {
        std::lock_guard<std::mutex> lock(mutex);
        require(calls == 1 && !timed_out, "prepare gate repeated or exceeded its deadline");
    }
};

struct HeldStart {
    std::shared_ptr<PrepareGate> gate;
    std::thread starter;

    HeldStart(WFPostgresTask *task, const std::shared_ptr<PrepareGate>& gate)
        : gate(gate), starter([task] { task->start(); }) {}

    void release()
    {
        gate->release();
        if (starter.joinable())
            starter.join();
    }

    ~HeldStart() { release(); }
};

class Sequence {
public:
    Sequence(WFPostgresConnection& observer, const char *label) : observer(observer)
    {
        name = "public.wfpg_dispatch_" + std::string(label) + "_" +
               std::to_string(static_cast<long long>(getpid())) + "_" +
               std::to_string(Clock::now().time_since_epoch().count());
        require(ok(*query(observer, "CREATE SEQUENCE " + name)), "sequence creation failed");
        exists = true;
    }

    void check(int64_t expected, bool called)
    {
        auto result = query(observer, "SELECT last_value, is_called FROM " + name);
        require(cell<int64_t>(*result, 0) == expected &&
                cell<bool>(*result, 1) == called, "unexpected sequence execution count");
    }

    void drop()
    {
        require(ok(*query(observer, "DROP SEQUENCE " + name)), "sequence cleanup failed");
        exists = false;
    }

    ~Sequence()
    {
        if (exists) {
            try { drop(); }
            catch (const std::exception& error) {
                std::cerr << "FAIL: " << error.what() << " (" << name << ")\n";
            }
        }
    }

    std::string name;

private:
    WFPostgresConnection& observer;
    bool exists = false;
};

static void admission(const std::string& url)
{
    WFPostgresConnection conn(83061), alias(83061), observer(83062);
    require(conn.init(url) == 0 && alias.init(url) == 0 && observer.init(url) == 0,
            "admission connection init failed");
    Sequence sequence(observer, "busy");
    require(ok(*query(conn, "BEGIN")), "BEGIN failed");
    auto initial = query(alias, "SELECT pg_backend_pid()");
    const int32_t pid = cell<int32_t>(*initial, 0);
    require(conn.get_backend_pid() == pid && alias.get_backend_pid() == pid &&
            conn.in_transaction() && alias.in_transaction(), "handles do not share the fixed session");
    const std::string secret = conn.get_backend_secret_data();
    require(!secret.empty() && alias.get_backend_secret_data() == secret,
            "fixed session backend credentials missing");

    auto gate = std::make_shared<PrepareGate>();
    auto active = std::make_shared<Result>();
    auto nested = std::make_shared<Result>();
    auto rejected_prepares = std::make_shared<std::atomic<int> >(0);
    auto simple = std::make_shared<Result>();
    auto extended = std::make_shared<Result>();
    auto closing = std::make_shared<Result>();
    const std::string probe = "SELECT nextval('" + sequence.name + "'); COMMIT";
    auto *simple_task = conn.create_query_task(probe, callback(simple));
    auto *extended_task = alias.create_query_task(
        "SELECT nextval('" + sequence.name + "') + $1::bigint",
        std::vector<PostgresParameter>{PostgresParameter("0")}, callback(extended));
    auto *close_task = alias.create_disconnect_task(callback(closing));
    WFPostgresTask *rejected[] = {simple_task, extended_task, close_task};
    for (auto *task : rejected) {
        configure(task);
        task->set_prepare([rejected_prepares](WFPostgresTask *) { ++*rejected_prepares; });
    }
    auto *active_task = conn.create_query_task("SELECT 11", [&, active, nested](WFPostgresTask *task) {
        capture(task, active);
        auto *next = alias.create_query_task("SELECT 22", callback(nested));
        configure(next);
        next->start();
        active->finish();
    });
    configure(active_task);
    active_task->set_prepare([gate](WFPostgresTask *) { gate->hold(); });
    {
        HeldStart held(active_task, gate);
        gate->await_entry();
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        for (auto *task : rejected)
            task->start();
        simple->wait_until(deadline);
        extended->wait_until(deadline);
        closing->wait_until(deadline);
        for (const auto& result : {simple, extended, closing})
            require(result->state == WFT_STATE_TASK_ERROR &&
                    result->error == wfpg::WFT_ERR_POSTGRES_BUSY,
                    "overlapping fixed operation was not rejected as BUSY");
        require(rejected_prepares->load() == 0, "rejected operation reached prepare");
        require(conn.in_transaction() && alias.in_transaction() &&
                conn.get_backend_pid() == pid && alias.get_backend_pid() == pid &&
                conn.get_backend_secret_data() == secret && alias.get_backend_secret_data() == secret,
                "rejection changed fixed session state or credentials");
        held.release();
    }
    active->wait();
    nested->wait();
    gate->check();
    require(cell<int64_t>(*active, 0) == 11 && cell<int64_t>(*nested, 0) == 22 &&
            active->pid == pid && nested->pid == pid &&
            active->transaction == 'T' && nested->transaction == 'T',
            "callback dispatch lost admission or transaction continuity");
    sequence.check(1, false);
    require(ok(*query(conn, "ROLLBACK")), "ROLLBACK failed");

    auto first = std::make_shared<Result>();
    auto second = std::make_shared<Result>();
    auto third = std::make_shared<Result>();
    auto complete = std::make_shared<Completion>();
    auto *begin = conn.create_query_task("BEGIN", callback(first));
    auto *body = alias.create_query_task("SELECT 33", callback(second));
    auto *commit = conn.create_query_task("COMMIT", callback(third));
    configure(begin);
    configure(body);
    configure(commit);
    auto *series = Workflow::create_series_work(begin, [complete](const SeriesWork *) {
        complete->finish();
    });
    *series << body << commit;
    series->start();
    complete->wait();
    require(ok(*first) && first->transaction == 'T' &&
            cell<int64_t>(*second, 0) == 33 && second->transaction == 'T' &&
            ok(*third) && third->transaction == 'I' &&
            first->pid == pid && second->pid == pid && third->pid == pid,
            "prebuilt series reserved admission before dispatch");
    sequence.drop();
    disconnect(conn);
    disconnect(observer);
    std::cout << "PASS fixed dispatch admission, callback dispatch and prebuilt series\n";
}

static void no_replay(const std::string& url, bool fixed)
{
    WFPostgresConnection observer(83063);
    require(observer.init(url) == 0, "retry observer init failed");
    Sequence sequence(observer, "retry");
    sequence.check(1, false);
    auto result = std::make_shared<Result>();
    const std::string route = fixed ? parameter(url, "transaction", sequence.name) : url;
    auto *task = WFPostgresTaskFactory::create_postgres_task(route, 3, callback(result));
    task->get_req()->set_query("SELECT nextval('" + sequence.name +
                               "'); SELECT pg_terminate_backend(pg_backend_pid())");
    configure(task);
    task->start();
    result->wait();
    require(!ok(*result), "self-termination unexpectedly succeeded");
    sequence.check(1, true);
    sequence.drop();
    disconnect(observer);
    std::cout << "PASS retry_max=3 never replays SQL after backend termination\n";
}

static void handle_lifetime(const std::string& url)
{
    auto result = std::make_shared<Result>();
    WFPostgresTask *task;
    {
        WFPostgresConnection conn(83101);
        require(conn.init(url) == 0, "temporary handle initialization failed");
        task = conn.create_query_task("SELECT 42", callback(result));
    }
    task->set_keep_alive(0);
    task->start();
    result->wait();
    require(cell<int32_t>(*result, 0) == 42, "task did not retain the destroyed handle's configuration");
}

static void pooled_transactions(const std::string& url)
{
    auto run = [&](const std::string& sql) {
        auto result = std::make_shared<Result>();
        auto *task = WFPostgresTaskFactory::create_postgres_task(url, 0, callback(result));
        task->get_req()->set_query(sql);
        configure(task);
        task->start();
        result->wait();
        return result;
    };
    auto open = run("BEGIN");
    auto failed = run("BEGIN; SELECT 1/0");
    auto idle = run("SELECT 1/0");
    auto next = run("SELECT 7");
    require(ok(*open) && open->transaction == 'T' && open->pid != failed->pid, "pooled BEGIN was reused");
    require(failed->sql_error && failed->transaction == 'E' && failed->pid != idle->pid, "pooled E was reused");
    require(idle->sql_error && idle->transaction == 'I' && idle->pid == next->pid && cell<int32_t>(*next, 0) == 7,
            "idle SQL error prevented reuse");
}

static void check_route(const Result& result, const std::string& timezone,
                         const std::string& path, int32_t pid)
{
    require(cell<std::string>(result, 0) == timezone &&
            cell<std::string>(result, 1) == path &&
            cell<int32_t>(result, 2) == pid && result.pid == pid,
            "startup parameters or backend leaked between routes");
}

static void route_isolation(const std::string& url)
{
    const std::string settings =
        "SELECT current_setting('TimeZone'), current_setting('search_path'), pg_backend_pid()";
    const std::string base = parameter(parameter(url, "timezone", "UTC"),
                                        "pgparam.search_path", "wfpg_dispatch_a");
    WFPostgresConnection a(83064), b(83064), c(83064);
    require(a.init(base) == 0 &&
            b.init(parameter(base, "timezone", "Asia/Tokyo")) == 0 &&
            c.init(parameter(base, "pgparam.search_path", "wfpg_dispatch_b")) == 0,
            "route connection init failed");
    WFPostgresConnection *connections[] = {&a, &b, &c};
    int32_t pids[3];
    for (size_t i = 0; i < 3; ++i) {
        auto result = std::make_shared<Result>();
        auto prepares = std::make_shared<std::atomic<int> >(0);
        auto *task = connections[i]->create_query_task("SELECT 0", callback(result));
        configure(task);
        task->set_prepare([prepares, settings](WFPostgresTask *t) {
            ++*prepares;
            t->get_req()->set_query(settings);
        });
        task->start();
        result->wait();
        require(prepares->load() == 1, "prepare did not run exactly once on actual query");
        pids[i] = cell<int32_t>(*result, 2);
        check_route(*result, i == 1 ? "Asia/Tokyo" : "UTC",
                    i == 2 ? "wfpg_dispatch_b" : "wfpg_dispatch_a", pids[i]);
    }
    require(pids[0] != pids[1] && pids[0] != pids[2] && pids[1] != pids[2],
            "different startup settings reused one physical session");

    auto gate = std::make_shared<PrepareGate>();
    auto active = std::make_shared<Result>();
    auto other_b = std::make_shared<Result>();
    auto other_c = std::make_shared<Result>();
    auto *task_a = a.create_query_task(settings, callback(active));
    auto *task_b = b.create_query_task(settings, callback(other_b));
    auto *task_c = c.create_query_task(settings, callback(other_c));
    configure(task_a);
    configure(task_b);
    configure(task_c);
    task_a->set_prepare([gate](WFPostgresTask *) { gate->hold(); });
    {
        HeldStart held(task_a, gate);
        gate->await_entry();
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        task_b->start();
        task_c->start();
        other_b->wait_until(deadline);
        other_c->wait_until(deadline);
        check_route(*other_b, "Asia/Tokyo", "wfpg_dispatch_a", pids[1]);
        check_route(*other_c, "UTC", "wfpg_dispatch_b", pids[2]);
        held.release();
    }
    active->wait();
    gate->check();
    check_route(*active, "UTC", "wfpg_dispatch_a", pids[0]);
    disconnect(a);
    disconnect(b);
    disconnect(c);
    std::cout << "PASS timezone/search_path route isolation and actual-query prepare\n";
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "Usage: " << argv[0] << " <postgres_url>\n";
        return 1;
    }
    try {
        admission(argv[1]);
        no_replay(argv[1], false);
        no_replay(argv[1], true);
        handle_lifetime(argv[1]);
        pooled_transactions(argv[1]);
        route_isolation(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
