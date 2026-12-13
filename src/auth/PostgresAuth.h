#ifndef _WF_POSTGRES_AUTH_H_
#define _WF_POSTGRES_AUTH_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace wfpg {
namespace protocol {

class PostgresResponse;
class ScramAuth;

class PostgresAuth {
public:
    enum class Outcome { Receive, Continue, Complete, Failed };

    PostgresAuth();
    ~PostgresAuth();
    PostgresAuth(const PostgresAuth&) = delete;
    PostgresAuth& operator=(const PostgresAuth&) = delete;

    Outcome outcome() const;
    std::string prepare_client_final();
    Outcome process_auth_request(const uint8_t *payload, size_t payload_size, PostgresResponse *resp);
    bool finish(PostgresResponse *resp);

private:
    enum class State {
        Initial, PasswordSent, ScramFirstSent, ScramContinue,
        ScramFinalSent, ScramVerified, Authenticated, Complete, Failed
    };

    Outcome fail(PostgresResponse *resp, const std::string& message, int error);
    State state_;
    std::unique_ptr<ScramAuth> scram_;
    std::string server_first_message_;
};

} // namespace protocol
} // namespace wfpg

#endif
