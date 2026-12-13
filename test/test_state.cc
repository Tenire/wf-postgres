#include "workflow/WFFacilities.h"
#include "workflow/WFTaskFactory.h"
#include "WFPostgresConnection.h"
#include "PostgresResult.h"
#include <atomic>
#include <cerrno>
#include <iostream>
#include <string>
#include <vector>

using namespace wfpg;
using namespace wfpg::protocol;

static bool query_succeeded(WFPostgresTask *task)
{
    return task->get_state() == WFT_STATE_SUCCESS && !task->get_resp()->is_error();
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "USAGE: " << argv[0] << " <postgres_url>\n";
        return 1;
    }

    const std::string url = argv[1];
    std::atomic<int> exit_code{0};

    WFPostgresConnection conn(1);
    if (conn.init(url) != 0) {
        std::cerr << "FAILURE: connection init failed\n";
        return 1;
    }

    {
        WFFacilities::WaitGroup phase(1);
        auto *setup = conn.create_query_task(
            "CREATE TEMP TABLE test_state (val TEXT);",
            [&](WFPostgresTask *t) {
                if (!query_succeeded(t)) {
                    std::cerr << "FAILURE: setup failed, state=" << t->get_state()
                              << " error=" << t->get_error() << "\n";
                    exit_code = 1;
                    phase.done();
                    return;
                }

                auto *copy_in = conn.create_query_task(
                    "COPY test_state(val) FROM STDIN;",
                    [&](WFPostgresTask *t2) {
                        if (t2->get_state() != WFT_STATE_SUCCESS || !t2->get_resp()->is_copy_in()) {
                            std::cerr << "FAILURE: COPY IN did not enter copy mode, state="
                                      << t2->get_state() << " error=" << t2->get_error() << "\n";
                            exit_code = 1;
                            phase.done();
                            return;
                        }

                        auto *bad_query = conn.create_query_task(
                            "SELECT 1;",
                            [&](WFPostgresTask *t3) {
                                const auto status = get_status(t3);
                                if (t3->get_state() != WFT_STATE_SYS_ERROR || t3->get_error() != EPROTO ||
                                    status.ok() || status.kind() != PostgresStatusKind::TRANSPORT_ERROR ||
                                    status.transport_state() != WFT_STATE_SYS_ERROR ||
                                    status.transport_error() != EPROTO || !status.sqlstate().empty()) {
                                    std::cerr << "FAILURE: query during COPY IN was not rejected with EPROTO, state="
                                              << t3->get_state() << " error=" << t3->get_error() << "\n";
                                    exit_code = 1;
                                    phase.done();
                                    return;
                                }

                                auto *disconnect = conn.create_disconnect_task(
                                    [&](WFPostgresTask *t4) {
                                        if (t4->get_state() != WFT_STATE_SUCCESS) {
                                            std::cerr << "FAILURE: explicit reset after COPY IN failed, state="
                                                      << t4->get_state() << " error=" << t4->get_error() << "\n";
                                            exit_code = 1;
                                            phase.done();
                                            return;
                                        }

                                        auto *listen = conn.create_query_task(
                                            "CREATE TEMP TABLE wfpg_state_after_reset(val TEXT); LISTEN wfpg_state_chan;",
                                            [&](WFPostgresTask *t5) {
                                                if (!query_succeeded(t5)) {
                                                    std::cerr << "FAILURE: LISTEN failed, state="
                                                              << t5->get_state() << " error=" << t5->get_error() << "\n";
                                                    exit_code = 1;
                                                } else {
                                                    std::cout << "SUCCESS: COPY IN reset and LISTEN completed\n";
                                                }
                                                phase.done();
                                            });
                                        listen->set_receive_timeout(5000);
                                        listen->start();
                                    });
                                disconnect->set_receive_timeout(5000);
                                disconnect->start();
                            });
                        bad_query->set_receive_timeout(5000);
                        bad_query->start();
                    });
                copy_in->set_receive_timeout(5000);
                copy_in->start();
            });
        setup->set_receive_timeout(5000);
        setup->start();
        phase.wait();
    }

    if (exit_code == 0) {
        WFPostgresConnection sender(2);
        if (sender.init(url) != 0) {
            std::cerr << "FAILURE: notification sender init failed\n";
            exit_code = 1;
        } else {
            WFFacilities::WaitGroup phase(2);
            auto *wait = conn.create_notify_task(5000, [&](WFPostgresTask *t) {
                if (t->get_state() != WFT_STATE_SUCCESS) {
                    std::cerr << "FAILURE: notification wait failed, state="
                              << t->get_state() << " error=" << t->get_error() << "\n";
                    exit_code = 1;
                } else {
                    bool matched = false;
                    const auto& notifications = t->get_resp()->get_notifications();
                    for (size_t i = 0; i < notifications.size(); ++i) {
                        const PostgresNotification& n = notifications[i];
                        if (n.channel == "wfpg_state_chan" && n.payload == "wfpg_state_payload")
                            matched = true;
                    }
                    if (!matched) {
                        std::cerr << "FAILURE: expected notification was not delivered\n";
                        exit_code = 1;
                    } else {
                        std::cout << "SUCCESS: notification delivered while waiting\n";
                    }
                }
                phase.done();
            });
            wait->start();

            auto *timer = WFTaskFactory::create_timer_task(500 * 1000, [&](WFTimerTask *) {
                auto *notify = sender.create_query_task(
                    "NOTIFY wfpg_state_chan, 'wfpg_state_payload';",
                    [&](WFPostgresTask *t) {
                        if (!query_succeeded(t)) {
                            std::cerr << "FAILURE: NOTIFY failed, state="
                                      << t->get_state() << " error=" << t->get_error() << "\n";
                            exit_code = 1;
                        }
                        phase.done();
                    });
                notify->set_receive_timeout(5000);
                notify->start();
            });
            timer->start();
            phase.wait();
            sender.deinit();
        }
    }

    if (exit_code == 0) {
        WFFacilities::WaitGroup phase(1);
        auto *query = conn.create_query_task("SELECT 1;", [&](WFPostgresTask *t) {
            const auto status = get_status(t);
            if (!query_succeeded(t) || !status.ok() ||
                status.kind() != PostgresStatusKind::SUCCESS || !status.sqlstate().empty()) {
                std::cerr << "FAILURE: query after notification wait failed, state="
                          << t->get_state() << " error=" << t->get_error() << "\n";
                exit_code = 1;
            } else {
                PostgresResultCursor cursor(*t->get_resp());
                std::vector<PostgresCellView> row;
                int32_t n;
                if (cursor.fetch_row(row) != PostgresFetch::Row || row.size() != 1 || !row[0].try_get(n) || n != 1) {
                    std::cerr << "FAILURE: query after notification wait returned unexpected data\n";
                    exit_code = 1;
                } else {
                    std::cout << "SUCCESS: query after notification wait returned 1\n";
                }
            }
            phase.done();
        });
        query->set_receive_timeout(5000);
        query->start();
        phase.wait();
    }

    if (exit_code == 0) {
        WFFacilities::WaitGroup phase(1);
        auto *error_query = conn.create_query_task("SELECT * FROM wfpg_missing_table;", [&](WFPostgresTask *t) {
            const auto status = get_status(t);
            if (t->get_state() != WFT_STATE_SUCCESS) {
                std::cerr << "FAILURE: SQL error query did not complete, state="
                          << t->get_state() << " error=" << t->get_error() << "\n";
                exit_code = 1;
            } else if (!t->get_resp()->is_error()) {
                std::cerr << "FAILURE: expected SQL error for missing table\n";
                exit_code = 1;
            } else if (status.ok() || status.kind() != PostgresStatusKind::SERVER_ERROR ||
                       status.transport_state() != WFT_STATE_SUCCESS ||
                       status.transport_error() != 0 || status.sqlstate() != "42P01" ||
                       status.server_error().message != t->get_resp()->get_error_msg() ||
                       t->get_resp()->get_sql_state() != "42P01" ||
                       t->get_resp()->get_error_msg().find("wfpg_missing_table") == std::string::npos) {
                std::cerr << "FAILURE: SQL error accessors returned unexpected values\n";
                exit_code = 1;
            } else {
                std::cout << "SUCCESS: SQL error accessors are correct\n";
            }
            phase.done();
        });
        error_query->set_receive_timeout(5000);
        error_query->start();
        phase.wait();
    }

    if (exit_code == 0) {
        WFFacilities::WaitGroup phase(1);
        auto *insert = conn.create_query_task(
            "INSERT INTO wfpg_state_after_reset(val) VALUES ('abc');",
            [&](WFPostgresTask *t) {
                if (!query_succeeded(t)) {
                    std::cerr << "FAILURE: insert failed, state="
                              << t->get_state() << " error=" << t->get_error() << "\n";
                    exit_code = 1;
                } else {
                    PostgresResultCursor cursor(*t->get_resp());
                    if (cursor.get_affected_rows() != 1) {
                        std::cerr << "FAILURE: expected 1 affected row, got "
                                  << cursor.get_affected_rows() << "\n";
                        exit_code = 1;
                    } else {
                        std::cout << "SUCCESS: affected rows are correct\n";
                    }
                }
                phase.done();
            });
        insert->set_receive_timeout(5000);
        insert->start();
        phase.wait();
    }

    conn.deinit();
    return exit_code.load();
}
