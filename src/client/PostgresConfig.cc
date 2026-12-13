#include "PostgresConfig.h"

#include <openssl/x509.h>
#include <openssl/sha.h>

#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>

#include "WFPostgresError.h"
#include "workflow/WFTaskError.h"

namespace wfpg {
namespace protocol {
namespace {

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_component(const std::string& in, std::string& out)
{
    out.clear();
    out.reserve(in.size());
    for (std::string::size_type i = 0; i < in.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        if (c != '%') {
            if (c == '\0') return false;
            out.push_back(static_cast<char>(c));
            continue;
        }
        if (i + 2 >= in.size()) return false;
        int hi = hex_value(in[i + 1]);
        int lo = hex_value(in[i + 2]);
        if (hi < 0 || lo < 0) return false;
        c = static_cast<unsigned char>((hi << 4) | lo);
        if (c == '\0') return false;
        out.push_back(static_cast<char>(c));
        i += 2;
    }
    return true;
}

static bool decode_component(const char *value, std::string& out)
{
    return value ? decode_component(std::string(value), out) : (out.clear(), true);
}

static void lower_ascii(std::string& value)
{
    for (std::string::size_type i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
}

static bool parse_query(const char *query, std::map<std::string, std::string>& values)
{
    values.clear();
    if (!query) return true;

    std::string raw(query);
    std::string::size_type begin = 0;
    while (begin <= raw.size()) {
        std::string::size_type end = raw.find('&', begin);
        if (end == std::string::npos) end = raw.size();
        if (end != begin) {
            std::string part = raw.substr(begin, end - begin);
            std::string::size_type equal = part.find('=');
            std::string key_raw = equal == std::string::npos ? part : part.substr(0, equal);
            std::string value_raw = equal == std::string::npos ? std::string() : part.substr(equal + 1);
            std::string key;
            std::string value;
            if (!decode_component(key_raw, key) || !decode_component(value_raw, value))
                return false;
            lower_ascii(key);
            values[key] = value;
        }
        if (end == raw.size()) break;
        begin = end + 1;
    }
    return true;
}

static bool is_ssl_mode(const std::string& mode)
{
    return mode == "require" || mode == "verify-ca" || mode == "verify-full";
}

static bool parse_protocol_version(const std::string& value, uint32_t& version)
{
    if (value.empty()) return false;
    uint64_t result = 0;
    for (std::string::size_type i = 0; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') return false;
        result = result * 10 + static_cast<unsigned int>(value[i] - '0');
        if (result > std::numeric_limits<uint32_t>::max()) return false;
    }
    version = static_cast<uint32_t>(result);
    return true;
}

static std::string digest(const std::string& input)
{
    unsigned char bytes[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char *>(input.data()), input.size(), bytes);
    static const char hex[] = "0123456789abcdef";
    std::string result(2 * sizeof(bytes), '0');
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        result[i * 2] = hex[bytes[i] >> 4];
        result[i * 2 + 1] = hex[bytes[i] & 15];
    }
    return result;
}

static std::string pointer_identity(const SSL_CTX *ctx)
{
    std::ostringstream stream;
    stream << std::hex << reinterpret_cast<uintptr_t>(ctx);
    return stream.str();
}

static void append_field(std::string& info, const std::string& key, const std::string& value)
{
    // Length-prefixing makes the route key unambiguous for arbitrary values.
    info += std::to_string(key.size());
    info += ':';
    info += key;
    info += ':';
    info += std::to_string(value.size());
    info += ':';
    info += value;
    info += ';';
}

static std::shared_ptr<SSL_CTX> retain_context(SSL_CTX *ctx)
{
    if (!ctx || SSL_CTX_up_ref(ctx) != 1) return std::shared_ptr<SSL_CTX>();
    return std::shared_ptr<SSL_CTX>(ctx, [](SSL_CTX *value) { SSL_CTX_free(value); });
}

static std::shared_ptr<SSL_CTX> make_context()
{
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return std::shared_ptr<SSL_CTX>();
    return std::shared_ptr<SSL_CTX>(ctx, [](SSL_CTX *value) { SSL_CTX_free(value); });
}

static bool set_tls_policy(SSL_CTX *ctx,
                           const std::string& mode,
                           const std::map<std::string, std::string>& query)
{
    const bool verify_peer = mode == "verify-ca" || mode == "verify-full";
    if (!verify_peer) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
        return true;
    }

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    auto ca = query.find("sslrootcert");
    if (ca != query.end())
        return SSL_CTX_load_verify_locations(ctx, ca->second.c_str(), NULL) == 1;
    return SSL_CTX_set_default_verify_paths(ctx) == 1;
}

} // namespace

std::shared_ptr<const PostgresConfig> PostgresConfig::create(const ::ParsedURI& uri,
                                                              SSL_CTX *custom,
                                                              int& error)
{
    error = 0;
    if (uri.state != URI_STATE_SUCCESS) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }

    std::string scheme;
    if (!decode_component(uri.scheme, scheme)) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }
    lower_ascii(scheme);
    if (scheme != "postgres" && scheme != "postgresql" && scheme != "postgresqls") {
        error = WFT_ERR_URI_SCHEME_INVALID;
        return {};
    }

    std::map<std::string, std::string> query;
    if (!parse_query(uri.query, query)) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }

    std::string userinfo_raw = uri.userinfo ? std::string(uri.userinfo) : std::string();
    std::string host;
    std::string port;
    std::string path;
    std::string fragment;
    if (!decode_component(uri.host, host) ||
        !decode_component(uri.port, port) ||
        !decode_component(uri.path, path) ||
        !decode_component(uri.fragment, fragment)) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }

    std::shared_ptr<PostgresConfig> config(new PostgresConfig());
    std::string::size_type colon = userinfo_raw.find(':');
    if (colon == std::string::npos) {
        if (!decode_component(userinfo_raw, config->user)) {
            error = WFT_ERR_URI_PARSE_FAILED;
            return {};
        }
    } else {
        if (!decode_component(userinfo_raw.substr(0, colon), config->user) ||
            !decode_component(userinfo_raw.substr(colon + 1), config->pass)) {
            error = WFT_ERR_URI_PARSE_FAILED;
            return {};
        }
    }
    if (!path.empty() && path[0] == '/' && path.size() > 1)
        config->db.assign(path, 1, std::string::npos);

    std::string sslmode;
    auto sslmode_it = query.find("sslmode");
    if (sslmode_it != query.end()) {
        sslmode = sslmode_it->second;
        lower_ascii(sslmode);
    }
    if (!sslmode.empty() && sslmode != "disable" && !is_ssl_mode(sslmode)) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }
    config->ssl = scheme == "postgresqls" || is_ssl_mode(sslmode);
    if (config->ssl && !is_ssl_mode(sslmode)) sslmode = "require";
    if (!config->ssl) sslmode = "disable";
    lower_ascii(host);
    if (port.empty()) port = "5432";
    config->verify_full = sslmode == "verify-full" && !host.empty();

    auto protocol_it = query.find("protocol_version");
    if (protocol_it == query.end()) protocol_it = query.find("protocol-version");
    if (protocol_it != query.end() && !parse_protocol_version(protocol_it->second, config->protocol_version)) {
        error = WFT_ERR_URI_PARSE_FAILED;
        return {};
    }

    config->startup_params["client_encoding"] = "UTF8";
    for (auto it = query.begin(); it != query.end(); ++it) {
        if (it->first == "client_encoding")
            config->startup_params["client_encoding"] = it->second;
        else if (it->first == "application_name" || it->first == "options")
            config->startup_params[it->first] = it->second;
        else if (it->first == "timezone")
            config->startup_params["TimeZone"] = it->second;
        else if (it->first.size() > 8 && it->first.compare(0, 8, "pgparam.") == 0)
            config->startup_params[it->first.substr(8)] = it->second;
    }

    if (custom) {
        config->ssl_ctx = retain_context(custom);
        if (!config->ssl_ctx) {
            error = WFT_ERR_POSTGRES_SSL_INIT_FAILED;
            return {};
        }
    } else if (config->ssl) {
        config->ssl_ctx = make_context();
        if (!config->ssl_ctx) {
            error = WFT_ERR_POSTGRES_SSL_INIT_FAILED;
            return {};
        }
        if (!set_tls_policy(config->ssl_ctx.get(), sslmode, query)) {
            error = sslmode == "verify-ca" || sslmode == "verify-full" ?
                WFT_ERR_POSTGRES_SSL_CERT_FAILED : WFT_ERR_POSTGRES_SSL_INIT_FAILED;
            return {};
        }
    }

    const auto transaction = query.find("transaction");
    config->fixed = transaction != query.end();

    config->info = "wfpg1;";
    append_field(config->info, "scheme", config->ssl ? "postgresqls" : "postgres");
    append_field(config->info, "host", host);
    append_field(config->info, "port", port);
    append_field(config->info, "db", config->db);
    append_field(config->info, "user", config->user);
    append_field(config->info, "password", config->pass);
    append_field(config->info, "sslmode", sslmode);
    auto ca = query.find("sslrootcert");
    append_field(config->info, "ca", ca == query.end() ? std::string() : ca->second);
    append_field(config->info, "ctx", custom ? pointer_identity(custom) : std::string());
    append_field(config->info, "protocol", std::to_string(config->protocol_version));
    for (auto it = config->startup_params.begin();
         it != config->startup_params.end(); ++it) {
        append_field(config->info, "startup." + it->first, it->second);
    }
    if (config->fixed)
        append_field(config->info, "txn", transaction->second);

    config->info = "wfpg:" + digest(config->info);
    return config;
}

} // namespace protocol
} // namespace wfpg
