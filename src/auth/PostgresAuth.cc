/*
  PostgreSQL Startup & Authentication Dispatcher.
  References:
    - PostgreSQL Protocol Specification 3.0/3.2: Startup & Authentication Flow
      https://www.postgresql.org/docs/current/protocol-flow.html#PROTOCOL-FLOW-START-UP
    - MD5 Authentication: 'md5' + md5(md5(password + username) + salt)
    - SASL Authentication: RFC 5802 / RFC 7677 via ScramAuth
*/

#include "PostgresAuth.h"
#include "ScramAuth.h"
#include "PostgresResponse.h"
#include "PostgresWireUtil.h"
#include <openssl/evp.h>
#include "WFPostgresError.h"

namespace wfpg {
namespace protocol {

PostgresAuth::PostgresAuth() : state_(State::Initial) {}
PostgresAuth::~PostgresAuth() = default;

PostgresAuth::Outcome PostgresAuth::outcome() const {
    switch (state_) {
    case State::ScramContinue: return Outcome::Continue;
    case State::Complete: return Outcome::Complete;
    case State::Failed: return Outcome::Failed;
    default: return Outcome::Receive;
    }
}

PostgresAuth::Outcome PostgresAuth::fail(PostgresResponse *resp, const std::string& message, int error) {
    state_ = State::Failed;
    scram_.reset();
    server_first_message_.clear();
    resp->set_error_fatal(message);
    resp->set_internal_error(error);
    return Outcome::Failed;
}

std::string PostgresAuth::prepare_client_final() {
    if (state_ != State::ScramContinue) return std::string();
    std::string message = scram_->generate_client_final_message(server_first_message_);
    server_first_message_.clear();
    if (message.empty()) {
        state_ = State::Failed;
        scram_.reset();
    } else {
        state_ = State::ScramFinalSent;
    }
    return message;
}

bool PostgresAuth::finish(PostgresResponse *resp) {
    if (state_ != State::Authenticated) {
        fail(resp, "ReadyForQuery before authentication completed",
             scram_ ? WFT_ERR_POSTGRES_AUTH_FAILED : WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        return false;
    }
    state_ = State::Complete;
    scram_.reset();
    return true;
}

static std::string pg_md5_encrypt(const std::string& user, const std::string& pass, const std::string& salt)
{
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hash_len;
    char hex1[33];
    char hex2[33];
    
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    const EVP_MD* md = EVP_md5();
    
    std::string s1 = pass + user;
    EVP_DigestInit_ex(ctx, md, nullptr);
    EVP_DigestUpdate(ctx, s1.c_str(), s1.size());
    EVP_DigestFinal_ex(ctx, hash, &hash_len);
    for (unsigned int i = 0; i < hash_len && i < 16; i++) {
        sprintf(hex1 + i * 2, "%02x", hash[i]);
    }
    
    std::string s2 = std::string(hex1, 32) + salt;
    EVP_DigestInit_ex(ctx, md, nullptr);
    EVP_DigestUpdate(ctx, s2.c_str(), s2.size());
    EVP_DigestFinal_ex(ctx, hash, &hash_len);
    for (unsigned int i = 0; i < hash_len && i < 16; i++) {
        sprintf(hex2 + i * 2, "%02x", hash[i]);
    }
    
    EVP_MD_CTX_free(ctx);
    
    return std::string("md5") + std::string(hex2, 32);
}

PostgresAuth::Outcome PostgresAuth::process_auth_request(const uint8_t *payload, size_t payload_size, PostgresResponse *resp) {
    if (payload_size < 4) {
        return fail(resp, "Authentication frame too short", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
    }

    uint32_t auth_type = PostgresWireUtil::read_uint32(payload);
    const uint8_t *p = payload + 4;
    const uint8_t *end = payload + payload_size;
    std::string feedback_msg;

    if (auth_type == 0) {
        if (p != end || (state_ != State::Initial && state_ != State::PasswordSent &&
                         state_ != State::ScramVerified)) {
            return fail(resp, "Unexpected AuthenticationOk", WFT_ERR_POSTGRES_AUTH_FAILED);
        }
        state_ = State::Authenticated;
        return Outcome::Receive;
    }

    if (auth_type == 11) {
        if (state_ != State::ScramFirstSent) {
            return fail(resp, "Unexpected AuthenticationSASLContinue", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        }
        server_first_message_.assign(reinterpret_cast<const char *>(p), end - p);
        state_ = State::ScramContinue;
        return Outcome::Continue;
    }

    if (auth_type == 12) {
        if (state_ != State::ScramFinalSent) {
            return fail(resp, "Unexpected AuthenticationSASLFinal", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        }
        if (!scram_->verify_server_signature(std::string(reinterpret_cast<const char *>(p), end - p))) {
            return fail(resp, "SCRAM server signature verification failed", WFT_ERR_POSTGRES_AUTH_FAILED);
        }
        state_ = State::ScramVerified;
        return Outcome::Receive;
    }

    if (state_ != State::Initial) {
        return fail(resp, "Unexpected authentication request", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
    }

    if (auth_type == 3 || auth_type == 5) {
        if ((auth_type == 3 && p != end) || (auth_type == 5 && end - p != 4)) {
            return fail(resp, "Invalid password authentication frame", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        }
        std::string auth_payload = auth_type == 3 ? resp->get_pass() :
            pg_md5_encrypt(resp->get_user(), resp->get_pass(), std::string(reinterpret_cast<const char *>(p), 4));
        auth_payload.push_back('\0');
        feedback_msg.push_back('p');
        PostgresWireUtil::write_uint32(feedback_msg, 4 + auth_payload.size());
        feedback_msg += auth_payload;
        state_ = State::PasswordSent;
    } else if (auth_type == 10) {
        bool supports_scram_sha_256 = false;
        while (p < end && *p != '\0') {
            std::string mechanism;
            if (!PostgresWireUtil::read_cstring(p, end, &mechanism)) {
                return fail(resp, "Invalid AuthenticationSASL mechanisms", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
            }
            if (mechanism == "SCRAM-SHA-256") supports_scram_sha_256 = true;
        }
        if (p == end || p + 1 != end) {
            return fail(resp, "Invalid AuthenticationSASL mechanisms", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
        }
        if (!supports_scram_sha_256) {
            return fail(resp, "Server does not support SCRAM-SHA-256", WFT_ERR_POSTGRES_UNSUPPORTED_AUTH);
        }

        scram_.reset(new ScramAuth());
        scram_->init(resp->get_user(), resp->get_pass());
        std::string client_first = scram_->generate_client_first_message();
        if (client_first.empty()) {
            return fail(resp, "Failed to generate SCRAM client first message (RNG failure)", WFT_ERR_POSTGRES_AUTH_FAILED);
        }
        client_first.insert(0, "n,,");
        std::string auth_payload = "SCRAM-SHA-256";
        auth_payload.push_back('\0');
        PostgresWireUtil::write_uint32(auth_payload, client_first.size());
        auth_payload += client_first;
        feedback_msg.push_back('p');
        PostgresWireUtil::write_uint32(feedback_msg, 4 + auth_payload.size());
        feedback_msg += auth_payload;
        state_ = State::ScramFirstSent;
    } else {
        return fail(resp, "Unsupported authentication request type: " + std::to_string(auth_type),
                    WFT_ERR_POSTGRES_UNSUPPORTED_AUTH);
    }

    if (resp->feedback(feedback_msg.data(), feedback_msg.size()) != static_cast<int>(feedback_msg.size())) {
        return fail(resp, "Failed to send authentication response", WFT_ERR_POSTGRES_PROTOCOL_ERROR);
    }
    return Outcome::Receive;
}

} // namespace protocol
} // namespace wfpg
