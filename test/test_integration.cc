#include <iostream>
#include <string>
#include <vector>
#include <atomic>
#include <unistd.h>
#include "workflow/WFFacilities.h"
#include "WFPostgresConnection.h"

using namespace wfpg;
using namespace wfpg::protocol;

std::atomic<int> success_count{0};
std::atomic<int> fail_count{0};

void cb_insert(WFPostgresTask *task) {
    if (task->get_state() != WFT_STATE_SUCCESS || task->get_resp()->is_error()) {
        fail_count++;
        if (task->get_state() != WFT_STATE_SUCCESS) {
            std::cerr << "Fail state=" << task->get_state() << " error=" << task->get_error() << std::endl;
        } else {
            std::cerr << "Fail PG error: " << task->get_resp()->get_error().message << std::endl;
        }
    } else {
        success_count++;
    }
}

int main(int argc, char *argv[]) {
    if (argc != 2) return 2;
    const std::string url = argv[1];

    WFPostgresConnection setup_conn(1);
    if (setup_conn.init(url) != 0) return 1;
    auto exec = [&](const std::string& sql) {
        WFFacilities::WaitGroup wg(1);
        bool ok = false;
        setup_conn.create_query_task(sql, [&](WFPostgresTask *task) {
            ok = task->get_state() == WFT_STATE_SUCCESS && !task->get_resp()->is_error();
            wg.done();
        })->start();
        wg.wait();
        return ok;
    };

    const std::string table = "wfpg_matrix_" + std::to_string(getpid());
    if (!exec("CREATE TABLE " + table + " (val TEXT PRIMARY KEY)")) return 1;
    const std::string insert = "INSERT INTO " + table + " (val) VALUES ($1)";
    WFFacilities::WaitGroup inserts(90);
    for (int i = 0; i < 90; ++i) {
        auto *task = WFPostgresTaskFactory::create_postgres_task(url, 0, [&](WFPostgresTask *t) {
            cb_insert(t);
            inserts.done();
        });
        task->get_req()->set_query(insert, std::vector<std::string>{std::to_string(i)});
        task->start();
    }
    inserts.wait();
    if (!exec("DROP TABLE " + table)) return 1;
    if (success_count.load() != 90 || fail_count.load() != 0) {
        std::cerr << "Integration test failed: success_count=" << success_count << ", fail_count=" << fail_count << std::endl;
        return 1;
    }
    return 0;
}
