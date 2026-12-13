#include "PostgresTask.h"
#include "PostgresSession.h"
#include <atomic>
#include <arpa/inet.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <openssl/err.h>
#include <errno.h>
#include "PostgresSSLMessage.h"
#include "PostgresWireUtil.h"
#include "PostgresAuth.h"
#include "workflow/WFTaskFactory.h"
#include "workflow/URIParser.h"
#include "workflow/WFTask.h"
#include "WFPostgresError.h"
#include "workflow/WFConnection.h"
#include "workflow/SSLWrapper.h"
#include <memory>

#define POSTGRES_KEEPALIVE_DEFAULT     (30 * 1000)
#define POSTGRES_KEEPALIVE_TRANSACTION (3600 * 1000)

namespace wfpg {
namespace protocol {
namespace {

enum PostgresConnectionState {
    PG_CONN_STATE_INIT = 0,
    PG_CONN_STATE_SSL_HANDSHAKE = 1,
    PG_CONN_STATE_STARTUP = 2,
    PG_CONN_STATE_READY = 3
};

using Continuity = SessionState::Continuity;

struct PostgresAuthResult {
    enum class Outcome { Continue, Failed };
    Outcome outcome = Outcome::Continue;
    int error = 0;

    void fail(int code) { outcome = Outcome::Failed; error = code; }
};

class PostgresSASLResponse : public ::protocol::ProtocolMessage {
public:
    void set_payload(const std::string& client_final_message) {
        buf_.clear();
        buf_.push_back('p');
        PostgresWireUtil::write_uint32(buf_, 4 + client_final_message.size());
        buf_ += client_final_message;
    }

protected:
    virtual int encode(struct iovec vectors[], int max) override {
        vectors[0].iov_base = (void *)buf_.data();
        vectors[0].iov_len = buf_.size();
        return 1;
    }

private:
    std::string buf_;
};

struct ConnectionState {
    explicit ConnectionState(SSL *transport) : ssl(transport) {
        static std::atomic<uint64_t> next{1};
        id = next.fetch_add(1, std::memory_order_relaxed);
    }
    ~ConnectionState() { SSL_free(ssl); }

    uint64_t id;
    SSL *ssl;
    PostgresConnectionState state = PG_CONN_STATE_INIT;
    std::unique_ptr<PostgresAuth> auth_continuation;
    int32_t backend_pid = 0;
    int32_t backend_secret = 0;
    std::string backend_secret_data;
};

static SSL* create_ssl(SSL_CTX *ssl_ctx)
{
    BIO *wbio;
    BIO *rbio;
    SSL *ssl;

    rbio = BIO_new(BIO_s_mem());
    if (rbio)
    {
        wbio = BIO_new(BIO_s_mem());
        if (wbio)
        {
            ssl = SSL_new(ssl_ctx);
            if (ssl)
            {
                SSL_set_bio(ssl, rbio, wbio);
                return ssl;
            }
            BIO_free(wbio);
        }
        BIO_free(rbio);
    }
    return NULL;
}

static bool handle_starttls_transition(
    SSL_CTX* task_ssl_ctx,
    PostgresSSLResponse* ssl_resp, 
    bool verify_full, 
    const ParsedURI& uri, 
    ConnectionState*& conn, 
    int& state, 
    int& error, 
    WFConnection* wf_conn) 
{
    if (ssl_resp->get_byte() == 'S') {
        SSL_CTX *ctx = task_ssl_ctx;
        if (!ctx) ctx = WFGlobal::get_ssl_client_ctx();
        SSL *ssl = create_ssl(ctx);
        if (!ssl) {
            state = WFT_STATE_TASK_ERROR;
            error = WFT_ERR_POSTGRES_SSL_INIT_FAILED;
            return true;
        }
        if (verify_full && uri.host) {
            X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
            X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            unsigned char address[16];
            bool numeric = inet_pton(AF_INET, uri.host, address) == 1 || inet_pton(AF_INET6, uri.host, address) == 1;
            int ok = numeric ? X509_VERIFY_PARAM_set1_ip_asc(param, uri.host)
                             : X509_VERIFY_PARAM_set1_host(param, uri.host, 0);
            if (!ok) {
                SSL_free(ssl);
                error = WFT_ERR_POSTGRES_SSL_CERT_FAILED;
                return true;
            }
        }
        SSL_set_connect_state(ssl);

        auto *my_conn = new ConnectionState(ssl);
        my_conn->state = PG_CONN_STATE_SSL_HANDSHAKE; // Handshake next
        wf_conn->set_context(my_conn, [](void *ctx) {
            delete (ConnectionState *)ctx;
        });
        conn = my_conn;
        return false; // Continue with seq=1
    } else {
        state = WFT_STATE_TASK_ERROR;
        error = WFT_ERR_POSTGRES_SSL_NOT_SUPPORTED;
        return true; // Abort
    }
}

static ::protocol::ProtocolMessage* wrap_ssl_slot(std::unique_ptr<::protocol::SSLWrapper>& slot, SSL* ssl, ::protocol::ProtocolMessage* msg) {
    if (!slot) {
        slot.reset(new ::protocol::SSLWrapper(msg, ssl));
    } else {
        *slot = ::protocol::SSLWrapper(msg, ssl);
    }
    return slot.get();
}

static ConnectionState* ensure_postgres_connection(ConnectionState*& conn, ::WFConnection* wf_conn) {
    if (!conn) {
        auto *my_conn = new ConnectionState(nullptr);
        wf_conn->set_context(my_conn, [](void *ctx) {
            delete (ConnectionState *)ctx;
        });
        conn = my_conn;
    }
    return conn;
}

} // anonymous namespace

class ComplexPostgresTask : public ::WFComplexClientTask<PostgresRequest, PostgresResponse>
{
public:
    ComplexPostgresTask(int retry_max, postgres_callback_t&& callback,
                        std::shared_ptr<const PostgresConfig> config,
                        std::shared_ptr<SessionState> session, bool cancel)
        : WFComplexClientTask(retry_max, std::move(callback)), config_(std::move(config)),
          session_(std::move(session)), cancel_(cancel) {}
    ~ComplexPostgresTask() override {
        release_operation();
        delete startup_req_;
        delete scram_req_;
        delete ssl_req_;
        delete ssl_handshaker_;
        delete startup_resp_;
        delete ssl_resp_;
    }

protected:
    virtual bool check_request() override;
    virtual ::CommMessageOut *message_out() override;
    virtual ::CommMessageIn *message_in() override;
    virtual int keep_alive_timeout() override;
    virtual int first_timeout() override;
    virtual bool init_success() override;
    virtual bool finish_once() override;
    virtual void handle(int state, int error) override;
public:
    void reject_uninitialized() {
        state = WFT_STATE_TASK_ERROR;
        error = WFT_ERR_URI_PARSE_FAILED;
    }
    void init_cancel(const ParsedURI& uri) {
        sockaddr_storage peer;
        socklen_t len;
        {
            if (!session_) {
                state = WFT_STATE_TASK_ERROR;
                error = WFT_ERR_POSTGRES_NO_ACTIVE_QUERY;
                return;
            }
            std::lock_guard<std::mutex> lock(session_->mutex);
            cancel_operation_ = session_->operation;
            if (!session_->executing || !session_->peer_len) {
                state = WFT_STATE_TASK_ERROR;
                error = WFT_ERR_POSTGRES_NO_ACTIVE_QUERY;
                return;
            }
            peer = session_->peer;
            len = session_->peer_len;
        }
        uri_ = uri;
        init(TT_TCP, reinterpret_cast<const sockaddr *>(&peer), len, config_->info + "|cancel");
    }
    void configure_keep_alive() {
        set_keep_alive(cancel_ ? 0 : is_fixed_conn() ? POSTGRES_KEEPALIVE_TRANSACTION : POSTGRES_KEEPALIVE_DEFAULT);
    }
    WFPostgresTask *cancel_task(postgres_callback_t cb) {
        return make_task(uri_, config_, session_, 0, std::move(cb), true);
    }

private:
    int handle_auth_keep_alive(::WFConnection *wf_conn, ConnectionState *conn);
    void release_operation();
    bool begin_request(ConnectionState *conn);
    std::shared_ptr<const PostgresConfig> config_;
    std::shared_ptr<SessionState> session_;
    bool cancel_;
    bool admitted_ = false;
    uint64_t cancel_operation_ = 0;
    bool is_user_request_ = true;
    bool user_request_started_ = false;
    PostgresAuthResult auth_result_;
    std::unique_ptr<::protocol::SSLWrapper> out_wrapper_;
    std::unique_ptr<::protocol::SSLWrapper> in_wrapper_;
    PostgresRequest *startup_req_{nullptr};
    PostgresSASLResponse *scram_req_{nullptr};
    PostgresSSLRequest *ssl_req_{nullptr};
    ::protocol::SSLHandshaker *ssl_handshaker_{nullptr};
    PostgresResponse *startup_resp_{nullptr};
    PostgresSSLResponse *ssl_resp_{nullptr};
};

bool ComplexPostgresTask::check_request()
{
    if (admitted_) return true;
    std::lock_guard<std::mutex> lock(session_->mutex);
    if (cancel_) {
        if (!session_->executing || cancel_operation_ != session_->operation || !session_->pid || session_->secret.empty()) {
            state = WFT_STATE_TASK_ERROR;
            error = WFT_ERR_POSTGRES_NO_ACTIVE_QUERY;
            return false;
        }
        req.set_cancel(session_->pid, session_->secret);
        ++session_->pending_cancels;
    } else {
        if (session_->busy || session_->pending_cancels) {
            state = WFT_STATE_TASK_ERROR;
            error = WFT_ERR_POSTGRES_BUSY;
            return false;
        }
        if (!req.is_disconnect() && (session_->continuity == Continuity::Unknown ||
                                     session_->continuity == Continuity::Failed)) {
            state = WFT_STATE_SYS_ERROR;
            error = ECONNRESET;
            disable_retry();
            return false;
        }
        if (req.kind() == PostgresRequest::Kind::CopyData) {
            state = WFT_STATE_SYS_ERROR;
            error = EINVAL;
            disable_retry();
            return false;
        }
        if (req.is_wait_notification() && session_->pending && !session_->pending->empty()) {
            resp.notifications_.push_back(std::move(session_->pending->front()));
            session_->pending->pop_front();
            resp.set_backend_pid(session_->pid);
            resp.transaction_state_ = session_->transaction;
            state = WFT_STATE_SUCCESS;
            return false;
        }
        session_->busy = true;
        ++session_->operation;
    }
    admitted_ = true;
    return true;
}

void ComplexPostgresTask::release_operation() {
    if (!admitted_) return;
    std::lock_guard<std::mutex> lock(session_->mutex);
    if (cancel_) --session_->pending_cancels;
    else {
        session_->executing = false;
        session_->busy = false;
    }
    admitted_ = false;
}

bool ComplexPostgresTask::begin_request(ConnectionState *conn) {
    std::lock_guard<std::mutex> lock(session_->mutex);
    if (cancel_) {
        if (!session_->executing || session_->operation != cancel_operation_) {
            auth_result_.fail(WFT_ERR_POSTGRES_NO_ACTIVE_QUERY);
            errno = ECANCELED;
            return false;
        }
        return true;
    }
    if (req.is_disconnect()) return true;
    const bool same = session_->physical_id == conn->id;
    const bool copy = session_->continuity == Continuity::Copy;
    if (!same && (copy || req.is_wait_notification() || req.is_copy() ||
                  session_->continuity == Continuity::Transaction)) {
        session_->continuity = Continuity::Unknown;
        errno = ECONNRESET;
        return false;
    }
    if (copy != req.is_copy()) {
        if (copy) session_->continuity = Continuity::Unknown;
        errno = EPROTO;
        return false;
    }
    session_->peer_len = sizeof(session_->peer);
    if (get_peer_addr(reinterpret_cast<sockaddr *>(&session_->peer), &session_->peer_len) < 0)
        session_->peer_len = 0;
    if (!same) session_->pending.reset();
    session_->physical_id = conn->id;
    session_->pid = conn->backend_pid;
    session_->secret = conn->backend_secret_data;
    session_->executing = true;
    return true;
}

CommMessageOut *ComplexPostgresTask::message_out()
{
    is_user_request_ = false;
    auth_result_ = PostgresAuthResult();
    auto *wf_conn = this->WFComplexClientTask::get_connection();
    auto *conn = static_cast<ConnectionState *>(wf_conn->get_context());
    if (!conn && config_->ssl) {
        if (!ssl_req_) ssl_req_ = new PostgresSSLRequest();
        return ssl_req_;
    }
    if (conn && conn->state == PG_CONN_STATE_SSL_HANDSHAKE) {
        delete ssl_handshaker_;
        ssl_handshaker_ = new ::protocol::SSLHandshaker(conn->ssl);
        return ssl_handshaker_;
    }
    if (!cancel_ && (!conn || (conn->state == PG_CONN_STATE_STARTUP && !conn->auth_continuation))) {
        if (!startup_req_) {
            startup_req_ = new PostgresRequest();
            startup_req_->set_startup(config_->user, config_->db, config_->protocol_version, config_->startup_params);
        }
        if (conn && conn->ssl) return wrap_ssl_slot(out_wrapper_, conn->ssl, startup_req_);
        return startup_req_;
    } else if (conn && conn->auth_continuation) {
        std::string client_final_message = conn->auth_continuation->prepare_client_final();
        if (client_final_message.empty()) {
            conn->auth_continuation.reset();
            auth_result_.fail(WFT_ERR_POSTGRES_AUTH_FAILED);
            errno = EACCES;
            return nullptr;
        }

        if (!scram_req_) scram_req_ = new PostgresSASLResponse();
        scram_req_->set_payload(client_final_message);
        if (conn->ssl) {
            return wrap_ssl_slot(out_wrapper_, conn->ssl, scram_req_);
        }
        return scram_req_;
    } else if (!cancel_ && conn && conn->state < PG_CONN_STATE_READY) {
        auth_result_.fail(WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        errno = EPROTO;
        return nullptr;
    }

    is_user_request_ = true;
    if (!cancel_ && !req.is_disconnect() && prepare) prepare(this);
    resp.notify_mode_ = req.is_wait_notification();
    disable_retry();
    if (!begin_request(conn)) return nullptr;
    user_request_started_ = true;
    if (conn && conn->ssl) return wrap_ssl_slot(out_wrapper_, conn->ssl, &req);
    return &req;
}

CommMessageIn *ComplexPostgresTask::message_in()
{
    auto *wf_conn = this->WFComplexClientTask::get_connection();
    auto *conn = (ConnectionState *)(wf_conn ? wf_conn->get_context() : nullptr);

    if (!is_user_request_) {
        if (config_->ssl && (!conn || conn->state == PG_CONN_STATE_INIT)) {
            if (!ssl_resp_) ssl_resp_ = new PostgresSSLResponse();
            return ssl_resp_;
        } else if (conn && conn->state == PG_CONN_STATE_SSL_HANDSHAKE) {
            return ssl_handshaker_;
        } else {
            if (!startup_resp_) {
                startup_resp_ = new PostgresResponse();
            }
            startup_resp_->clear_buffer();
            startup_resp_->set_auth(config_->user, config_->pass);
            startup_resp_->set_is_startup(true);
            startup_resp_->set_auth_continuation(conn && conn->auth_continuation ?
                std::move(conn->auth_continuation) : std::unique_ptr<PostgresAuth>(new PostgresAuth()));
            if (conn && conn->ssl) {
                return (CommMessageIn*)wrap_ssl_slot(in_wrapper_, conn->ssl, startup_resp_);
            }
            return startup_resp_;
        }
    }

    PostgresResponse *resp = this->get_resp();
    resp->clear_buffer();
    resp->set_is_startup(false);
    
    if (config_->ssl && conn && conn->ssl) {
        return (CommMessageIn*)wrap_ssl_slot(in_wrapper_, conn->ssl, resp);
    }
    return resp;
}

int ComplexPostgresTask::handle_auth_keep_alive(::WFConnection *wf_conn, ConnectionState *conn)
{
    if (this->get_seq() == 0 && config_->ssl) {
        int state = WFT_STATE_SUCCESS;
        int error = 0;
        if (handle_starttls_transition(config_->ssl_ctx.get(), ssl_resp_, config_->verify_full, uri_,
                                      conn, state, error, wf_conn)) {
            auth_result_.fail(error);
            return 0;
        }
        return POSTGRES_KEEPALIVE_DEFAULT;
    }

    if (config_->ssl && conn && conn->state == PG_CONN_STATE_SSL_HANDSHAKE) {
        conn->state = PG_CONN_STATE_STARTUP;
        return POSTGRES_KEEPALIVE_DEFAULT;
    }

    if (!startup_resp_) {
        auth_result_.fail(WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        return 0;
    }

    std::unique_ptr<PostgresAuth> continuation = startup_resp_->take_auth_continuation();
    if (startup_resp_->is_error()) {
        int error = startup_resp_->get_internal_error();
        if (!error) {
            const std::string& sql_state = startup_resp_->get_sql_state();
            error = sql_state == "28P01" || sql_state == "28000" ?
                WFT_ERR_POSTGRES_AUTH_FAILED : WFT_ERR_POSTGRES_PROTOCOL_ERROR;
        }
        auth_result_.fail(error);
        return 0;
    }

    if (startup_resp_->get_negotiated_protocol_version() != 0 &&
        (startup_resp_->get_negotiated_protocol_version() >> 16) != 3) {
        auth_result_.fail(WFT_ERR_POSTGRES_PROTOCOL_NOT_SUPPORTED);
        return 0;
    }

    if (!continuation) {
        auth_result_.fail(WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        return 0;
    }

    if (continuation->outcome() == PostgresAuth::Outcome::Continue) {
        ensure_postgres_connection(conn, wf_conn);
        conn->auth_continuation = std::move(continuation);
        conn->state = PG_CONN_STATE_STARTUP;
        return POSTGRES_KEEPALIVE_DEFAULT;
    }

    if (continuation->outcome() != PostgresAuth::Outcome::Complete || !startup_resp_->ready_for_query_) {
        auth_result_.fail(WFT_ERR_POSTGRES_AUTH_FAILED);
        return 0;
    }

    ensure_postgres_connection(conn, wf_conn);
    conn->backend_pid = startup_resp_->get_backend_pid();
    conn->backend_secret = startup_resp_->get_backend_secret_key();
    conn->backend_secret_data = startup_resp_->get_backend_secret_data();
    conn->state = PG_CONN_STATE_READY;
    return POSTGRES_KEEPALIVE_DEFAULT;
}

int ComplexPostgresTask::keep_alive_timeout()
{
    if (!is_user_request_) {
        auto *wf_conn = this->WFComplexClientTask::get_connection();
        auto *conn = (ConnectionState *)(wf_conn ? wf_conn->get_context() : nullptr);
        return handle_auth_keep_alive(wf_conn, conn);
    }

    if (cancel_ || req.is_disconnect()) return 0;
    auto *conn = static_cast<ConnectionState *>(WFComplexClientTask::get_connection()->get_context());
    resp.set_backend_pid(conn->backend_pid);
    resp.set_backend_secret_key(conn->backend_secret);
    resp.set_backend_secret_data(conn->backend_secret_data);
    std::lock_guard<std::mutex> lock(session_->mutex);
    session_->executing = false;
    if (resp.get_internal_error()) {
        session_->continuity = Continuity::Unknown;
        return 0;
    }
    if (resp.is_copy_in()) {
        session_->continuity = Continuity::Copy;
        return is_fixed_conn() ? keep_alive_timeo : 0;
    }
    if (is_fixed_conn() && !resp.notifications_.empty()) {
        const size_t delivered = req.is_wait_notification() ? 1 : 0;
        if (resp.notifications_.size() > delivered) {
            if (!session_->pending) session_->pending.reset(new std::deque<PostgresNotification>());
            auto& queue = *session_->pending;
            if (resp.notifications_.size() - delivered > 1024 - queue.size()) {
                resp.reject_stream(WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE, "Notification backlog exceeded");
                session_->continuity = Continuity::Unknown;
                return 0;
            }
            for (size_t i = delivered; i < resp.notifications_.size(); ++i)
                queue.emplace_back(std::move(resp.notifications_[i]));
            resp.notifications_.resize(delivered);
        }
        if (req.is_wait_notification()) {
            resp.transaction_state_ = session_->transaction;
            return keep_alive_timeo;
        }
    }
    if (!resp.ready_for_query_) {
        session_->continuity = Continuity::Unknown;
        return 0;
    }
    session_->transaction = resp.get_transaction_state();
    if (session_->transaction == 'E') {
        session_->continuity = Continuity::Failed;
        session_->failure = resp.get_error();
        return 0;
    }
    if (session_->transaction == 'T') {
        session_->continuity = Continuity::Transaction;
        return is_fixed_conn() ? keep_alive_timeo : 0;
    }
    session_->continuity = Continuity::Idle;
    return session_->pending_cancels && !is_fixed_conn() ? 0 : keep_alive_timeo;
}

int ComplexPostgresTask::first_timeout() { return watch_timeo; }

bool ComplexPostgresTask::init_success() {
    if (!config_) config_ = PostgresConfig::create(uri_, nullptr, error);
    if (!config_) {
        state = WFT_STATE_TASK_ERROR;
        return false;
    }
    if (!session_) session_ = config_->fixed ? SessionState::acquire(config_->info) : std::make_shared<SessionState>();
    if (!cancel_) {
        set_fixed_addr(config_->fixed);
        set_fixed_conn(config_->fixed);
        set_info(config_->info);
    }
    return true;
}

bool ComplexPostgresTask::finish_once() {
    if (auth_result_.outcome == PostgresAuthResult::Outcome::Failed) {
        state = WFT_STATE_TASK_ERROR;
        error = auth_result_.error;
        disable_retry();
        if (startup_resp_ && startup_resp_->is_error()) resp = std::move(*startup_resp_);
    }
    if (state == WFT_STATE_SUCCESS && !is_user_request_) return false;
    if (state == WFT_STATE_SYS_ERROR && error != ECONNRESET && error != ETIMEDOUT &&
        error != ECONNREFUSED && error != EPIPE && error != EHOSTUNREACH && error != ENETUNREACH)
        disable_retry();
    if (state != WFT_STATE_SYS_ERROR || retry_times_ >= retry_max_) release_operation();
    return true;
}

void ComplexPostgresTask::handle(int state, int error) {
    if (user_request_started_ && (cancel_ || req.is_disconnect()) && state == WFT_STATE_SYS_ERROR &&
        (error == ECONNRESET || error == 0 || error == -SSL_ERROR_ZERO_RETURN)) {
        state = WFT_STATE_SUCCESS;
        error = 0;
    }
    if (user_request_started_ && !cancel_) {
        std::lock_guard<std::mutex> lock(session_->mutex);
        if (req.is_disconnect() && state == WFT_STATE_SUCCESS) session_->reset();
        else if (state != WFT_STATE_SUCCESS && session_->executing) {
            session_->executing = false;
            session_->continuity = Continuity::Unknown;
            session_->pid = 0;
            session_->secret.clear();
        }
    }
    if (state == WFT_STATE_SUCCESS && resp.get_internal_error()) {
        state = WFT_STATE_TASK_ERROR;
        error = resp.get_internal_error();
    }
    WFComplexClientTask::handle(state, error);
}

WFPostgresTask *make_task(const ParsedURI& uri, std::shared_ptr<const PostgresConfig> config,
                          std::shared_ptr<SessionState> session, int retry_max,
                          postgres_callback_t callback, bool cancel) {
    auto *task = new ComplexPostgresTask(retry_max, std::move(callback), std::move(config),
                                         std::move(session), cancel);
    if (cancel) task->init_cancel(uri);
    else if (uri.state == URI_STATE_INIT) task->reject_uninitialized();
    else if (uri.state == URI_STATE_SUCCESS && !uri.port) {
        ParsedURI with_port(uri);
        with_port.port = strdup("5432");
        task->init(std::move(with_port));
    } else task->init(uri);
    task->configure_keep_alive();
    return task;
}

} // namespace protocol

WFPostgresTask *WFPostgresTaskFactory::create_postgres_task(const std::string& url, int retry_max, postgres_callback_t cb) {
    ParsedURI uri;
    URIParser::parse(url, uri);
    return create_postgres_task(uri, retry_max, std::move(cb));
}

WFPostgresTask *WFPostgresTaskFactory::create_postgres_task(const ParsedURI& uri, int retry_max, postgres_callback_t cb) {
    return protocol::make_task(uri, nullptr, nullptr, retry_max, std::move(cb));
}

WFPostgresTask *WFPostgresTaskFactory::create_cancel_task(WFPostgresTask *task, postgres_callback_t cb) {
    return task ? static_cast<protocol::ComplexPostgresTask *>(task)->cancel_task(std::move(cb)) : nullptr;
}

} // namespace wfpg
