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
#include <openssl/ssl.h>

using namespace wfpg;
using namespace wfpg::protocol;

struct SslOptions {
    std::string mode;
    std::string root_cert;
};

static std::string lower_copy(std::string value)
{
    for (size_t i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    return value;
}

static SslOptions parse_ssl_options(const std::string& url)
{
    SslOptions options;
    ParsedURI uri;
    if (URIParser::parse(url, uri) != 0)
        return options;

    std::map<std::string, std::string> params =
        URIParser::split_query(uri.query ? uri.query : "");

    for (std::map<std::string, std::string>::const_iterator it = params.begin();
         it != params.end(); ++it) {
        std::string key = lower_copy(it->first);
        std::string value = it->second;
        StringUtil::url_decode(value);
        if (key == "sslmode")
            options.mode = lower_copy(value);
        else if (key == "sslrootcert")
            options.root_cert = value;
    }
    return options;
}

static bool is_ssl_url(const std::string& url, const SslOptions& options)
{
    const std::string scheme = "postgresqls://";
    if (lower_copy(url.substr(0, scheme.size())) == scheme)
        return true;
    return options.mode == "require" || options.mode == "verify-ca" ||
           options.mode == "verify-full";
}

static bool configure_ssl_ctx(SSL_CTX *ctx, const SslOptions& options)
{
    bool verify_peer = options.mode == "verify-ca" || options.mode == "verify-full";
    if (!verify_peer) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
        return true;
    }

    if (!options.root_cert.empty()) {
        if (SSL_CTX_load_verify_locations(ctx, options.root_cert.c_str(), NULL) != 1)
            return false;
    } else if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
        return false;
    }

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    return true;
}

int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 3) {
        std::cerr << "USAGE: " << argv[0]
                  << " <postgresqls_url> [direct|default|connection|connection_disconnect]\n";
        return 1;
    }

    const std::string url = argv[1];
    const std::string mode = argc == 3 ? argv[2] : "default";
    if (mode != "direct" && mode != "default" && mode != "connection" &&
        mode != "connection_disconnect") {
        std::cerr << "FAILURE: unknown mode '" << mode << "'\n";
        return 1;
    }

    SslOptions options = parse_ssl_options(url);
    if (!is_ssl_url(url, options)) {
        std::cerr << "FAILURE: URL does not request SSL\n";
        return 1;
    }

    std::atomic<int> exit_code{0};
    WFFacilities::WaitGroup wait_group(1);
    WFPostgresConnection *conn = nullptr;
    WFPostgresTask *task = nullptr;
    SSL_CTX *ctx = nullptr;

    auto query_callback = [&](WFPostgresTask *t) {
        if (t->get_state() != WFT_STATE_SUCCESS) {
            std::cerr << "FAILURE: SSL query failed, state=" << t->get_state()
                      << " error=" << t->get_error() << "\n";
            exit_code = 1;
        } else if (t->get_resp()->is_error()) {
            std::cerr << "FAILURE: SSL query returned SQL error: "
                      << t->get_resp()->get_error().message << "\n";
            exit_code = 1;
        } else {
            PostgresResultCursor cursor(*t->get_resp());
            std::vector<PostgresCellView> row;
            bool active;
            if (cursor.fetch_row(row) != PostgresFetch::Row || row.size() != 1) {
                std::cerr << "FAILURE: SSL probe returned no row\n";
                exit_code = 1;
            } else if (!row[0].try_get(active) || !active) {
                std::cerr << "FAILURE: server reported SSL is not active\n";
                exit_code = 1;
            } else if (conn && conn->get_backend_pid() == 0) {
                std::cerr << "FAILURE: SSL startup did not establish a backend session\n";
                exit_code = 1;
            } else {
                std::cout << "SUCCESS: " << mode << " SSL connection verified\n";
            }
        }
        wait_group.done();
    };

    if (mode == "direct") {
        task = WFPostgresTaskFactory::create_postgres_task(
            url, 0, query_callback);
        if (task)
            task->get_req()->set_query(
                "SELECT ssl FROM pg_stat_ssl WHERE pid = pg_backend_pid();");
    } else {
        conn = new WFPostgresConnection(1);
        if (mode == "connection" || mode == "connection_disconnect") {
            ctx = SSL_CTX_new(TLS_client_method());
            if (!ctx) {
                std::cerr << "FAILURE: SSL_CTX_new failed\n";
                delete conn;
                return 1;
            }
            if (!configure_ssl_ctx(ctx, options)) {
                std::cerr << "FAILURE: could not configure trust from SSL URL\n";
                SSL_CTX_free(ctx);
                delete conn;
                return 1;
            }
            if (conn->init(url, ctx) != 0) {
                std::cerr << "FAILURE: connection init with SSL_CTX failed\n";
                SSL_CTX_free(ctx);
                delete conn;
                return 1;
            }
        } else if (conn->init(url) != 0) {
            std::cerr << "FAILURE: connection init failed\n";
            delete conn;
            return 1;
        }

        if (mode == "connection_disconnect") {
            task = conn->create_disconnect_task([&](WFPostgresTask *t) {
                if (t->get_state() != WFT_STATE_SUCCESS) {
                    std::cerr << "FAILURE: SSL disconnect failed, state="
                              << t->get_state() << " error=" << t->get_error() << "\n";
                    exit_code = 1;
                } else if (conn->get_backend_pid() != 0) {
                    std::cerr << "FAILURE: SSL disconnect did not reset the session\n";
                    exit_code = 1;
                } else {
                    std::cout << "SUCCESS: connection_disconnect SSL session reset\n";
                }
                wait_group.done();
            });
        } else {
            task = conn->create_query_task(
                "SELECT ssl FROM pg_stat_ssl WHERE pid = pg_backend_pid();",
                query_callback);
        }
    }

    if (!task) {
        std::cerr << "FAILURE: task creation failed\n";
        exit_code = 1;
    } else {
        task->set_receive_timeout(5000);
        task->start();
        wait_group.wait();
    }

    if (conn) {
        conn->deinit();
        delete conn;
    }
    if (ctx)
        SSL_CTX_free(ctx);

    return exit_code.load();
}
