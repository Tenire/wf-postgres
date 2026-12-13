#ifndef WFPG_POSTGRES_CONFIG_H
#define WFPG_POSTGRES_CONFIG_H

#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include <openssl/ssl.h>
#include "workflow/URIParser.h"

namespace wfpg {
namespace protocol {

class PostgresConfig
{
public:
    static std::shared_ptr<const PostgresConfig> create(const ::ParsedURI& uri,
                                                         SSL_CTX *custom,
                                                         int& error);

    std::string user;
    std::string pass;
    std::string db;
    std::string info;
    std::map<std::string, std::string> startup_params;
    bool ssl = false;
    bool verify_full = false;
    bool fixed = false;
    std::shared_ptr<SSL_CTX> ssl_ctx;
    uint32_t protocol_version = 196610;

private:
    PostgresConfig() = default;
};

} // namespace protocol
} // namespace wfpg

#endif
