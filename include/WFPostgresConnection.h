#ifndef _WFPOSTGRESCONNECTION_H_
#define _WFPOSTGRESCONNECTION_H_

#include <string>
#include <memory>
#include <type_traits>
#include <openssl/ssl.h>
#include "workflow/URIParser.h"
#include "PostgresTask.h"
#include "PostgresValue.h"

namespace wfpg {

namespace protocol { struct PostgresConfig; struct SessionState; }

class WFPostgresConnection
{
public:
    int init(const std::string& url)
    {
        return this->init(url, NULL);
    }

    int init(const std::string& url, SSL_CTX *ssl_ctx);

    void deinit();
    WFPostgresTask *create_query_task(const std::string& query,
                                      postgres_callback_t callback);

    WFPostgresTask *create_query_task(const std::string& query,
                                      std::nullptr_t)
    {
        return this->create_query_task(query, postgres_callback_t(nullptr));
    }
    WFPostgresTask *create_query_task(const std::string& query,
                                      const std::vector<protocol::PostgresParameter>& params,
                                      postgres_callback_t callback);
    template <typename T, typename... Args,
              typename = typename std::enable_if<!std::is_convertible<T, postgres_callback_t>::value &&
                                                 !std::is_same<typename std::decay<T>::type, std::nullptr_t>::value>::type>
    WFPostgresTask *create_query_task(const std::string& query,
                                      const T& first,
                                      const Args&... rest)
    {
        return this->create_query_task(query, bind_params(first, rest...), nullptr);
    }

    template <typename T, typename... Args>
    WFPostgresTask *create_query_task(const std::string& query,
                                      postgres_callback_t callback,
                                      const T& first,
                                      const Args&... rest)
    {
        return this->create_query_task(query, bind_params(first, rest...), std::move(callback));
    }

    WFPostgresTask *create_disconnect_task(postgres_callback_t callback);
    WFPostgresTask *create_notify_task(int timeout_ms, postgres_callback_t callback);

    // Cancel running query on this connection without exposing raw pid/secret
    WFPostgresTask *create_cancel_task(postgres_callback_t callback);

    char get_last_transaction_state() const;
    bool in_transaction() const { return get_last_transaction_state() == 'T'; }
    bool is_transaction_failed() const { return get_last_transaction_state() == 'E'; }
    bool outcome_unknown() const;
    protocol::PostgresError get_transaction_error() const;
    int32_t get_backend_pid() const;
    std::string get_backend_secret_data() const;

    explicit WFPostgresConnection(int id) : id_(id) {}

private:
    int id_;
    ParsedURI uri_;
    std::shared_ptr<const protocol::PostgresConfig> config_;
    std::shared_ptr<protocol::SessionState> session_;
};

} // namespace wfpg

#endif
