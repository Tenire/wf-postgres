#include "workflow/WFFacilities.h"
#include "WFPostgresConnection.h"
#include "PostgresResult.h"
#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using namespace wfpg;
using namespace wfpg::protocol;

static void append_u32(std::string& out, uint32_t value)
{
    out.push_back(static_cast<char>((value >> 24) & 0xff));
    out.push_back(static_cast<char>((value >> 16) & 0xff));
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>(value & 0xff));
}

static std::string make_negotiation_frame(uint32_t version,
                                          const std::vector<std::string>& unsupported)
{
    std::string payload;
    append_u32(payload, version);
    append_u32(payload, static_cast<uint32_t>(unsupported.size()));
    for (size_t i = 0; i < unsupported.size(); ++i) {
        payload += unsupported[i];
        payload.push_back('\0');
    }

    std::string frame;
    frame.push_back('v');
    append_u32(frame, static_cast<uint32_t>(4 + payload.size()));
    frame += payload;
    return frame;
}

static int test_offline_negotiation()
{
    int result = 0;

    {
        PostgresResponse response;
        response.set_is_startup(true);
        response.set_auth("neg_user", "neg_pass");

        std::vector<std::string> unsupported;
        unsupported.push_back("_pq_.unsupported_test");
        unsupported.push_back("_pq_.second_option");
        std::string frame = make_negotiation_frame(196610, unsupported);

        size_t first_size = 3;
        response.append_data(frame.data(), &first_size);
        size_t second_size = frame.size() - first_size;
        response.append_data(frame.data() + first_size, &second_size);

        if (response.get_negotiated_protocol_version() != 196610) {
            std::cerr << "FAILURE: offline parser did not read negotiated version, got "
                      << response.get_negotiated_protocol_version() << "\n";
            result = 1;
        }
        const std::vector<std::string>& options = response.get_negotiated_unsupported_options();
        if (options.size() != 2 || options[0] != "_pq_.unsupported_test" ||
            options[1] != "_pq_.second_option") {
            std::cerr << "FAILURE: offline parser did not read unsupported options\n";
            result = 1;
        }
    }

    {
        PostgresResponse response;
        response.set_is_startup(true);
        response.set_auth("neg_user", "neg_pass");
        std::string frame = make_negotiation_frame(196610, std::vector<std::string>());
        size_t size = frame.size();
        response.append_data(frame.data(), &size);

        if (response.get_negotiated_protocol_version() != 196610 ||
            !response.get_negotiated_unsupported_options().empty()) {
            std::cerr << "FAILURE: offline parser mishandled an empty unsupported option list\n";
            result = 1;
        }
    }

    if (result == 0)
        std::cout << "SUCCESS: offline negotiation parser validated\n";
    return result;
}

static int test_driver_startup(const std::string& url)
{
    WFPostgresConnection conn(1);
    if (conn.init(url) != 0) {
        std::cerr << "FAILURE: driver connection init failed\n";
        return 1;
    }

    std::atomic<int> result{0};
    WFFacilities::WaitGroup wait_group(1);

    auto *task = conn.create_query_task("SELECT 42;", [&](WFPostgresTask *t) {
        if (t->get_state() != WFT_STATE_SUCCESS) {
            std::cerr << "FAILURE: driver query failed, state=" << t->get_state()
                      << " error=" << t->get_error() << "\n";
            result = 1;
        } else if (t->get_resp()->is_error()) {
            std::cerr << "FAILURE: driver query returned SQL error: "
                      << t->get_resp()->get_error().message << "\n";
            result = 1;
        } else {
            PostgresResultCursor cursor(*t->get_resp());
            std::vector<PostgresCellView> row;
            int32_t n;
            if (cursor.fetch_row(row) != PostgresFetch::Row || row.size() != 1 || !row[0].try_get(n) || n != 42) {
                std::cerr << "FAILURE: driver query did not return the expected row\n";
                result = 1;
            } else if (t->get_resp()->get_backend_pid() == 0) {
                std::cerr << "FAILURE: startup completed without a backend session\n";
                result = 1;
            }
        }
        wait_group.done();
    });

    task->set_receive_timeout(5000);
    task->start();
    wait_group.wait();

    if (conn.get_backend_pid() == 0) {
        std::cerr << "FAILURE: driver did not record the backend session after startup\n";
        result = 1;
    }

    conn.deinit();
    if (result == 0)
        std::cout << "SUCCESS: driver completed startup and executed the query\n";
    return result;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "USAGE: " << argv[0] << " <postgres_url>\n";
        return 1;
    }

    int result = test_offline_negotiation();
    if (test_driver_startup(argv[1]) != 0)
        result = 1;

    return result;
}
