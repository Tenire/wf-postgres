#include "WFPostgresConnection.h"
#include "PostgresSession.h"
#include <cerrno>
#include <cstring>
#include <unordered_map>

namespace wfpg {
namespace protocol {

std::shared_ptr<SessionState> SessionState::acquire(const std::string& key) {
    static std::mutex mutex;
    static std::unordered_map<std::string, std::shared_ptr<SessionState>> sessions;
    static size_t next_sweep = 64;
    std::lock_guard<std::mutex> guard(mutex);
    if (sessions.size() >= next_sweep) {
        for (auto it = sessions.begin(); it != sessions.end();) {
            const auto& session = it->second;
            bool unused = false;
            if (session.use_count() == 1) {
                std::lock_guard<std::mutex> state_lock(session->mutex);
                unused = session->continuity == Continuity::New || session->continuity == Continuity::Idle;
            }
            if (unused) it = sessions.erase(it);
            else ++it;
        }
        next_sweep = sessions.size() + 64;
    }
    auto& ptr = sessions[key];
    if (!ptr) ptr = std::make_shared<SessionState>();
    return ptr;
}

void SessionState::reset() {
    continuity = Continuity::New;
    transaction = 'I';
    physical_id = 0;
    pid = 0;
    peer_len = 0;
    secret.clear();
    pending.reset();
    failure = PostgresError();
}

} // namespace protocol

int WFPostgresConnection::init(const std::string& url, SSL_CTX *custom) {
    ParsedURI uri;
    if (URIParser::parse(url, uri) < 0) {
        errno = EINVAL;
        return -1;
    }
    std::string query = uri.query ? uri.query : "";
    if (!query.empty()) query += '&';
    query += "transaction=INTERNAL_CONN_ID_" + std::to_string(id_);
    free(uri.query);
    uri.query = strdup(query.c_str());
    if (!uri.query) return -1;
    int error = 0;
    auto config = protocol::PostgresConfig::create(uri, custom, error);
    if (!config) {
        errno = EINVAL;
        return -1;
    }
    session_ = protocol::SessionState::acquire(config->info);
    config_ = std::move(config);
    uri_ = std::move(uri);
    return 0;
}

void WFPostgresConnection::deinit() {
    session_.reset();
    config_.reset();
    uri_ = ParsedURI();
}

WFPostgresTask *WFPostgresConnection::create_query_task(const std::string& query, postgres_callback_t cb) {
    auto *task = protocol::make_task(uri_, config_, session_, 0, std::move(cb));
    task->get_req()->set_query(query);
    return task;
}

WFPostgresTask *WFPostgresConnection::create_query_task(const std::string& query,
        const std::vector<protocol::PostgresParameter>& params, postgres_callback_t cb) {
    auto *task = protocol::make_task(uri_, config_, session_, 0, std::move(cb));
    task->get_req()->set_query(query, params);
    return task;
}

WFPostgresTask *WFPostgresConnection::create_notify_task(int timeout_ms, postgres_callback_t cb) {
    auto *task = protocol::make_task(uri_, config_, session_, 0, std::move(cb));
    task->get_req()->set_wait_notification(true);
    task->set_receive_timeout(timeout_ms);
    task->set_watch_timeout(timeout_ms);
    return task;
}

WFPostgresTask *WFPostgresConnection::create_disconnect_task(postgres_callback_t cb) {
    auto *task = protocol::make_task(uri_, config_, session_, 0, std::move(cb));
    task->get_req()->set_disconnect();
    task->set_keep_alive(0);
    return task;
}

WFPostgresTask *WFPostgresConnection::create_cancel_task(postgres_callback_t cb) {
    return protocol::make_task(uri_, config_, session_, 0, std::move(cb), true);
}

char WFPostgresConnection::get_last_transaction_state() const {
    if (!session_) return 'I';
    std::lock_guard<std::mutex> guard(session_->mutex);
    return session_->transaction;
}

bool WFPostgresConnection::outcome_unknown() const {
    if (!session_) return false;
    std::lock_guard<std::mutex> guard(session_->mutex);
    return session_->continuity == protocol::SessionState::Continuity::Unknown;
}

protocol::PostgresError WFPostgresConnection::get_transaction_error() const {
    if (!session_) return {};
    std::lock_guard<std::mutex> guard(session_->mutex);
    return session_->failure;
}

int32_t WFPostgresConnection::get_backend_pid() const {
    if (!session_) return 0;
    std::lock_guard<std::mutex> guard(session_->mutex);
    return session_->pid;
}

std::string WFPostgresConnection::get_backend_secret_data() const {
    if (!session_) return {};
    std::lock_guard<std::mutex> guard(session_->mutex);
    return session_->secret;
}

} // namespace wfpg
