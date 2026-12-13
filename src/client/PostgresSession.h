#ifndef WFPG_POSTGRES_SESSION_H
#define WFPG_POSTGRES_SESSION_H

#include <memory>
#include <mutex>
#include <deque>
#include "PostgresConfig.h"
#include "PostgresTask.h"

namespace wfpg {
namespace protocol {

struct SessionState {
    enum class Continuity { New, Idle, Transaction, Failed, Unknown, Copy };
    std::mutex mutex;
    Continuity continuity = Continuity::New;
    bool busy = false;
    bool executing = false;
    uint64_t operation = 0;
    unsigned pending_cancels = 0;
    char transaction = 'I';
    uint64_t physical_id = 0;
    int32_t pid = 0;
    std::string secret;
    sockaddr_storage peer{};
    socklen_t peer_len = 0;
    PostgresError failure;
    std::unique_ptr<std::deque<PostgresNotification>> pending;

    static std::shared_ptr<SessionState> acquire(const std::string& key);
    void reset();
};

WFPostgresTask *make_task(const ParsedURI& uri, std::shared_ptr<const PostgresConfig> config,
                          std::shared_ptr<SessionState> session, int retry_max,
                          postgres_callback_t callback, bool cancel = false);

} // namespace protocol
} // namespace wfpg
#endif
