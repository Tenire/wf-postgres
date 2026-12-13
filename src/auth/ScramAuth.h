#ifndef _WF_POSTGRES_SCRAM_AUTH_H_
#define _WF_POSTGRES_SCRAM_AUTH_H_

#include <cstddef>
#include <string>

namespace wfpg {
namespace protocol {

class ScramAuth {
public:
    ScramAuth() = default;
    ~ScramAuth();

    ScramAuth(const ScramAuth&) = delete;
    ScramAuth& operator=(const ScramAuth&) = delete;

    void init(const std::string& user, const std::string& pass);
    std::string generate_client_first_message();
    std::string generate_client_final_message(const std::string& server_first_message);
    bool verify_server_signature(const std::string& server_final_message);

    static void clear_cache();
    static size_t cache_size();

private:
    std::string user;
    std::string password;
    std::string client_nonce;
    std::string client_first_message_bare;
    std::string expected_server_signature;
};

} // namespace protocol
} // namespace wfpg

#endif // _WF_POSTGRES_SCRAM_AUTH_H_
