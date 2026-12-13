#include "workflow/WFFacilities.h"
#include "workflow/URIParser.h"
#include "workflow/StringUtil.h"
#include "WFPostgresConnection.h"
#include "PostgresResult.h"
#include <atomic>
#include <cctype>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace wfpg;
using namespace wfpg::protocol;

static std::string lower_copy(std::string value)
{
    for (size_t i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    return value;
}

static std::string set_query_param(const std::string& url, const std::string& key,
                                   const std::string& value)
{
    size_t fragment_pos = url.find('#');
    std::string base = fragment_pos == std::string::npos ? url : url.substr(0, fragment_pos);
    std::string fragment = fragment_pos == std::string::npos ? "" : url.substr(fragment_pos);

    size_t query_pos = base.find('?');
    std::string head = query_pos == std::string::npos ? base : base.substr(0, query_pos);
    std::string query = query_pos == std::string::npos ? "" : base.substr(query_pos + 1);

    std::map<std::string, std::string> params = URIParser::split_query(query);
    const std::string lower_key = lower_copy(key);
    std::string result;

    for (std::map<std::string, std::string>::const_iterator it = params.begin();
         it != params.end(); ++it) {
        if (lower_copy(it->first) == lower_key)
            continue;
        if (!result.empty())
            result += '&';
        result += it->first;
        result += '=';
        result += it->second;
    }

    if (!result.empty())
        result += '&';
    result += key;
    result += '=';
    result += StringUtil::url_encode_component(value);

    return head + "?" + result + fragment;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "USAGE: " << argv[0] << " <postgres_url>\n";
        return 1;
    }

    std::string url = argv[1];
    url = set_query_param(url, "application_name", "wfpg_test");
    url = set_query_param(url, "client_encoding", "UTF8");
    url = set_query_param(url, "timezone", "UTC");
    url = set_query_param(url, "pgparam.search_path", "wfpg_startup_path");

    WFPostgresConnection conn(1);
    if (conn.init(url) != 0) {
        std::cerr << "FAILURE: connection init failed\n";
        return 1;
    }

    std::atomic<int> exit_code{0};
    WFFacilities::WaitGroup wait_group(1);

    auto *task = conn.create_query_task(
        "SHOW application_name; SHOW client_encoding; SHOW TimeZone; SHOW search_path;",
        [&wait_group, &exit_code](WFPostgresTask *t) {
            if (t->get_state() != WFT_STATE_SUCCESS) {
                std::cerr << "FAILURE: startup params query failed, state="
                          << t->get_state() << " error=" << t->get_error() << "\n";
                exit_code = 1;
                wait_group.done();
                return;
            }
            if (t->get_resp()->is_error()) {
                std::cerr << "FAILURE: startup params query returned SQL error: "
                          << t->get_resp()->get_error().message << "\n";
                exit_code = 1;
                wait_group.done();
                return;
            }

            PostgresResultCursor cursor(*t->get_resp());
            std::vector<PostgresCellView> row;
            int passed = 0;
            bool ok = true;

            auto expect_value = [&](const char *label, const std::string& expected,
                                    bool contains) -> bool {
                std::string actual;
                if (cursor.fetch_row(row) != PostgresFetch::Row || row.empty() || !row[0].try_get(actual)) {
                    std::cerr << "FAILURE: " << label << " returned no row\n";
                    return false;
                }
                bool matched = contains ? actual.find(expected) != std::string::npos
                                        : actual == expected;
                if (!matched) {
                    std::cerr << "FAILURE: expected " << label << (contains ? " to contain " : "=")
                              << "'" << expected << "', got '" << actual << "'\n";
                    return false;
                }
                ++passed;
                return true;
            };

            ok = expect_value("application_name", "wfpg_test", false) && ok;
            if (!cursor.next_result_set()) {
                std::cerr << "FAILURE: missing client_encoding result set\n";
                ok = false;
            }
            ok = expect_value("client_encoding", "UTF8", false) && ok;
            if (!cursor.next_result_set()) {
                std::cerr << "FAILURE: missing TimeZone result set\n";
                ok = false;
            }
            ok = expect_value("TimeZone", "UTC", false) && ok;
            if (!cursor.next_result_set()) {
                std::cerr << "FAILURE: missing search_path result set\n";
                ok = false;
            }
            ok = expect_value("search_path", "wfpg_startup_path", false) && ok;

            if (ok && passed == 4) {
                std::cout << "SUCCESS: all startup params set correctly\n";
            } else {
                exit_code = 1;
            }
            wait_group.done();
        });

    task->set_receive_timeout(5000);
    task->start();
    wait_group.wait();
    conn.deinit();

    return exit_code.load();
}
