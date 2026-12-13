#include "workflow/WFFacilities.h"
#include "PostgresTask.h"
#include "PostgresStatus.h"
#include "WFPostgresConnection.h"
#include "WFPostgresError.h"
#include <iostream>
#include <atomic>
#include "workflow/WFTaskFactory.h"

using namespace wfpg;
using namespace wfpg::protocol;

static void cancel_first_query(WFPostgresConnection& conn, std::atomic<int>& code)
{
    WFFacilities::WaitGroup done(2);
    bool scheduled = false;
    auto *query = conn.create_query_task("SELECT pg_sleep(4)", [&](WFPostgresTask *t) {
        const auto status = get_status(t);
        if (t->get_state() != WFT_STATE_SUCCESS || t->get_resp()->get_sql_state() != "57014" ||
            status.ok() || status.kind() != PostgresStatusKind::SERVER_ERROR ||
            status.transport_state() != WFT_STATE_SUCCESS || status.transport_error() != 0 ||
            status.sqlstate() != "57014") code = 1;
        if (!scheduled) done.done();
        done.done();
    });
    query->set_keep_alive(0);
    query->set_prepare([&](WFPostgresTask *) {
        scheduled = true;
        WFTaskFactory::create_timer_task(250000, [&](WFTimerTask *) {
            conn.create_cancel_task([&](WFPostgresTask *t) {
                if (t->get_state() != WFT_STATE_SUCCESS) code = 1;
                done.done();
            })->start();
        })->start();
    });
    query->start();
    done.wait();
}

int main(int argc, char *argv[])
{
    if (argc != 2) return 2;

    WFFacilities::WaitGroup wait_group(2);
    WFPostgresConnection conn(1);
    if (conn.init(argv[1]) != 0) return 1;

    std::atomic<int> exit_code{0};

    cancel_first_query(conn, exit_code);
    int32_t original = conn.get_backend_pid();
    cancel_first_query(conn, exit_code);
    if (!original || original == conn.get_backend_pid()) return 1;

    auto *dummy = conn.create_query_task("SELECT 1;", [&conn, &wait_group, &exit_code](WFPostgresTask *task) {
        if (task->get_state() != WFT_STATE_SUCCESS || task->get_resp()->is_error()) {
            std::cerr << "Dummy query failed, state: " << task->get_state() << " error: " << task->get_error() << "\n";
            exit_code = 1;
            wait_group.done();
            wait_group.done();
            return;
        }

        int32_t pid = task->get_resp()->get_backend_pid();
        std::string secret_data = task->get_resp()->get_backend_secret_data();

        if (pid == 0) {
            std::cerr << "Failed to retrieve PID or Secret from backend.\n";
            exit_code = 1;
            wait_group.done();
            wait_group.done();
            return;
        }

        std::cout << "Target PID: " << pid << ", Secret len: " << secret_data.size() << "\n";

        auto *long_task = conn.create_query_task("SELECT pg_sleep(10);", [&wait_group, &exit_code](WFPostgresTask *t) {
            if (t->get_state() == WFT_STATE_SUCCESS) {
                if (t->get_resp()->is_error()) {
                    if (t->get_resp()->get_error().sql_state == "57014") { // query_canceled
                        std::cout << "Query canceled successfully!\n";
                    } else {
                        std::cerr << "Query failed with unexpected error: " << t->get_resp()->get_error().message << "\n";
                        exit_code = 1;
                    }
                } else {
                    std::cerr << "Query finished normally, but it should have been canceled!\n";
                    exit_code = 1;
                }
            } else {
                std::cerr << "Connection closed abnormally or failed. state: " << t->get_state() << " error: " << t->get_error() << "\n";
                exit_code = 1;
            }
            wait_group.done();
        });
        
        long_task->start();

        auto *timer = WFTaskFactory::create_timer_task(1000 * 1000, [&conn, &exit_code, &wait_group](WFTimerTask *) {
            auto *cancel_task = conn.create_cancel_task([&exit_code, &wait_group](WFPostgresTask *t) {
                if (t->get_state() != WFT_STATE_SUCCESS) {
                    std::cerr << "Cancel request network failure.\n";
                    exit_code = 1;
                } else {
                    std::cout << "Cancel request dispatched via connection without raw credentials.\n";
                }
                wait_group.done();
            });
            cancel_task->start();
        });
        timer->start();
    });

    dummy->start();
    wait_group.wait();
    WFFacilities::WaitGroup idle(1);
    auto *late = conn.create_cancel_task([&](WFPostgresTask *t) {
        const auto status = get_status(t);
        if (t->get_state() != WFT_STATE_TASK_ERROR || t->get_error() != WFT_ERR_POSTGRES_NO_ACTIVE_QUERY ||
            status.ok() || status.kind() != PostgresStatusKind::TRANSPORT_ERROR ||
            status.transport_state() != WFT_STATE_TASK_ERROR ||
            status.transport_error() != WFT_ERR_POSTGRES_NO_ACTIVE_QUERY || !status.sqlstate().empty())
            exit_code = 1;
        idle.done();
    });
    late->start();
    idle.wait();
    conn.deinit();

    return exit_code.load();
}
