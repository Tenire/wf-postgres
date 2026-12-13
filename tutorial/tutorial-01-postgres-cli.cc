#include <iostream>
#include <string>
#include "workflow/WFFacilities.h"
#include "WFPostgresClient.h"

using namespace wfpg;
using namespace wfpg::protocol;

int main(int argc, char *argv[])
{
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <postgres_url> <sql_query> [params...]\n"
                  << "Example: " << argv[0] << " postgres://user:pass@127.0.0.1:5432/db 'SELECT $1, $2;' '1' 'hello'" << std::endl;
        return 1;
    }

    std::string url = argv[1];
    std::string query = argv[2];
    std::vector<std::string> params;
    for (int i = 3; i < argc; ++i) {
        params.push_back(argv[i]);
    }

    WFFacilities::WaitGroup wait_group(1);

    auto callback = [&wait_group](WFPostgresTask *task) {
        PostgresStatus status = PostgresStatus::from_task(task);
        if (!status.ok()) {
            std::cerr << "Query failed: " << status.to_string() << std::endl;
            if (status.kind() == PostgresStatusKind::SERVER_ERROR) {
                const auto& err = status.server_error();
                std::cerr << "  Severity: " << err.severity << "\n";
                if (!err.detail.empty()) std::cerr << "  Detail: " << err.detail << "\n";
                if (!err.hint.empty()) std::cerr << "  Hint: " << err.hint << "\n";
                if (!err.position.empty()) std::cerr << "  Position: " << err.position << "\n";
                std::cerr << "  SQLSTATE: " << err.sql_state << "\n";
            }
        } else {
            auto* resp = task->get_resp();
            std::cout << "Task success! Backend completed query." << std::endl;
            std::cout << "Response buffer size: " << resp->get_buf_size() << std::endl;

            PostgresResultCursor cursor(*resp);
            std::vector<PostgresCellView> row;
            do {
                for (const auto& field : cursor.get_fields()) std::cout << field.name << '\t';
                std::cout << '\n';
                while (cursor.fetch_row(row) == PostgresFetch::Row) {
                    for (const auto& cell : row) {
                        if (cell.is_null()) std::cout << "NULL";
                        else std::cout.write(static_cast<const char *>(cell.data()), cell.length());
                        std::cout << '\t';
                    }
                    std::cout << '\n';
                }
                std::cout << cursor.get_command_tag() << '\n';
            } while (cursor.next_result_set());
            if (cursor.failed()) std::cerr << "Invalid result data\n";
        }

        wait_group.done();
    };

    WFPostgresTask *task = create_postgres_task(url, 0, callback);
    if (params.empty()) {
        task->get_req()->set_query(query);
    } else {
        task->get_req()->set_query(query, params);
    }

    task->start();

    wait_group.wait();
    return 0;
}
