/*
  SCRAM-SHA-256 Authentication implementation.
  References:
    - RFC 5802: Salted Challenge Response Authentication Mechanism (SCRAM)
                SASL and GSS-API Mechanisms
    - RFC 7677: SCRAM-SHA-256 and SCRAM-SHA-256-PLUS SASL Mechanisms
    - PostgreSQL Protocol Specification: SASL Authentication
      https://www.postgresql.org/docs/current/sasl-authentication.html
*/

#include "ScramAuth.h"
#include <openssl/sha.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <array>
#include <climits>
#include <iterator>
#include <list>
#include <mutex>
#include <string.h>
#include <unordered_map>

namespace wfpg {
namespace protocol {

namespace {

constexpr size_t kMaxSaltedPasswordCacheEntries = 256;
constexpr size_t kScramKeyLen = 32;

struct SaltedPasswordCacheKey {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> fingerprint;
    int iterations;

    ~SaltedPasswordCacheKey() {
        OPENSSL_cleanse(fingerprint.data(), fingerprint.size());
    }

    bool operator==(const SaltedPasswordCacheKey& other) const {
        return iterations == other.iterations && fingerprint == other.fingerprint;
    }
};

struct SaltedPasswordCacheKeyHash {
    size_t operator()(const SaltedPasswordCacheKey& key) const {
        size_t h;
        memcpy(&h, key.fingerprint.data(), sizeof(h));
        return h ^ static_cast<size_t>(key.iterations);
    }
};

struct ScramKey {
    unsigned char bytes[kScramKeyLen];

    ~ScramKey() { OPENSSL_cleanse(bytes, sizeof(bytes)); }
};

struct SaltedPasswordCacheEntry {
    SaltedPasswordCacheKey key;
    ScramKey salted_password;
};

class SaltedPasswordCache {
public:
    bool get(const SaltedPasswordCacheKey& key, unsigned char out[kScramKeyLen]) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = index_.find(key);
        if (it == index_.end()) {
            return false;
        }
        lru_.splice(lru_.begin(), lru_, it->second);
        memcpy(out, it->second->salted_password.bytes, kScramKeyLen);
        return true;
    }

    void put(const SaltedPasswordCacheKey& key, const unsigned char salted_password[kScramKeyLen]) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = index_.find(key);
        if (it != index_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return;
        }

        if (lru_.size() >= kMaxSaltedPasswordCacheEntries) {
            auto last = std::prev(lru_.end());
            index_.erase(last->key);
            lru_.pop_back();
        }

        lru_.emplace_front();
        lru_.front().key = key;
        memcpy(lru_.front().salted_password.bytes, salted_password, kScramKeyLen);
        index_.emplace(key, lru_.begin());
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        index_.clear();
        lru_.clear();
    }

    size_t size() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lru_.size();
    }

private:
    std::mutex mutex_;
    std::list<SaltedPasswordCacheEntry> lru_;
    std::unordered_map<SaltedPasswordCacheKey,
                       std::list<SaltedPasswordCacheEntry>::iterator,
                       SaltedPasswordCacheKeyHash> index_;
};

SaltedPasswordCache& get_salted_password_cache() {
    static SaltedPasswordCache cache;
    return cache;
}

bool sign(const ScramKey& key, const char *input, size_t size, ScramKey& output) {
    unsigned int length;
    return HMAC(EVP_sha256(), key.bytes, kScramKeyLen,
                reinterpret_cast<const unsigned char *>(input), size,
                output.bytes, &length) && length == kScramKeyLen;
}

void cleanse_string(std::string& s) {
    if (!s.empty()) {
        OPENSSL_cleanse(&s[0], s.size());
        s.clear();
    }
}

} // namespace

static std::string base64_encode(const unsigned char *buffer, size_t length) {
    size_t out_len = 4 * ((length + 2) / 3);
    std::string out(out_len + 1, '\0');
    int ret = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]), buffer, length);
    if (ret < 0) return {};
    out.resize(ret);
    return out;
}

static std::string base64_decode(const std::string& b64) {
    const size_t n = b64.size();
    if (!n || n % 4 || n > INT_MAX) return {};
    const size_t padding = (b64[n - 1] == '=') + (b64[n - 2] == '=');
    if (b64.find('=') < n - padding) return {};
    std::string out(n / 4 * 3, '\0');
    int len = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(&out[0]),
                              reinterpret_cast<const unsigned char *>(b64.data()), n);
    if (len < 0 || static_cast<size_t>(len) != out.size()) return {};
    out.resize(out.size() - padding);
    return out;
}

ScramAuth::~ScramAuth() {
    cleanse_string(password);
    cleanse_string(expected_server_signature);
}

void ScramAuth::clear_cache() {
    get_salted_password_cache().clear();
}

size_t ScramAuth::cache_size() {
    return get_salted_password_cache().size();
}

void ScramAuth::init(const std::string& user, const std::string& pass) {
    cleanse_string(password);
    cleanse_string(expected_server_signature);
    client_nonce.clear();
    client_first_message_bare.clear();
    this->user = user;
    this->password = pass;
}

std::string ScramAuth::generate_client_first_message() {
    unsigned char rand_bytes[16];
    if (RAND_bytes(rand_bytes, sizeof(rand_bytes)) != 1) {
        return ""; // RNG failure
    }
    client_nonce = base64_encode(rand_bytes, sizeof(rand_bytes));
    client_first_message_bare = "n=" + user + ",r=" + client_nonce;
    return client_first_message_bare;
}

std::string ScramAuth::generate_client_final_message(const std::string& server_first_message) {
    cleanse_string(expected_server_signature);
    if (client_nonce.empty() || password.size() > INT_MAX) return {};
    const std::string& msg = server_first_message;
    const size_t salt_pos = msg.find(',');
    if (msg.compare(0, 2, "r=") || salt_pos == std::string::npos ||
        salt_pos <= 2 + client_nonce.size() || msg.compare(2, client_nonce.size(), client_nonce) ||
        msg.compare(salt_pos, 3, ",s=")) return {};
    const size_t iter_pos = msg.find(',', salt_pos + 3);
    if (iter_pos == std::string::npos || msg.compare(iter_pos, 3, ",i=")) return {};

    size_t pos = iter_pos + 3;
    if (pos == msg.size() || msg[pos] == '0') return {};
    int iterations = 0;
    for (; pos < msg.size() && msg[pos] != ','; ++pos) {
        const int digit = msg[pos] - '0';
        if (digit < 0 || digit > 9 || iterations > (INT_MAX - digit) / 10) return {};
        iterations = iterations * 10 + digit;
    }
    if (!iterations) return {};
    while (pos < msg.size()) {
        if (msg.size() - pos < 4 || msg[pos + 2] != '=' || strchr("rsim", msg[pos + 1])) return {};
        pos = msg.find(',', pos + 3);
    }

    const std::string salt = base64_decode(msg.substr(salt_pos + 3, iter_pos - salt_pos - 3));
    if (salt.empty()) return {};
    const auto *salt_bytes = reinterpret_cast<const unsigned char *>(salt.data());
    SaltedPasswordCacheKey key;
    key.iterations = iterations;
    unsigned int length;
    if (!HMAC(EVP_sha256(), password.data(), password.size(), salt_bytes, salt.size(),
              key.fingerprint.data(), &length) || length != key.fingerprint.size()) return {};
    ScramKey salted;
    auto& cache = get_salted_password_cache();
    if (!cache.get(key, salted.bytes)) {
        if (PKCS5_PBKDF2_HMAC(password.data(), password.size(),
                              salt_bytes, salt.size(),
                              iterations, EVP_sha256(), kScramKeyLen, salted.bytes) != 1) return {};
        cache.put(key, salted.bytes);
    }

    const std::string final = "c=biws," + msg.substr(0, salt_pos);
    const std::string auth = client_first_message_bare + "," + msg + "," + final;
    ScramKey client, stored, proof, server, signature;
    if (!sign(salted, "Client Key", 10, client) ||
        !SHA256(client.bytes, kScramKeyLen, stored.bytes) ||
        !sign(stored, auth.data(), auth.size(), proof) ||
        !sign(salted, "Server Key", 10, server) ||
        !sign(server, auth.data(), auth.size(), signature)) return {};
    for (size_t i = 0; i < kScramKeyLen; ++i) proof.bytes[i] ^= client.bytes[i];
    expected_server_signature.assign(reinterpret_cast<const char *>(signature.bytes), kScramKeyLen);
    return final + ",p=" + base64_encode(proof.bytes, kScramKeyLen);
}

bool ScramAuth::verify_server_signature(const std::string& message) {
    if (expected_server_signature.empty() || message.size() != 46 || message.compare(0, 2, "v=")) return false;
    const std::string signature = base64_decode(message.substr(2));
    return signature.size() == kScramKeyLen &&
           CRYPTO_memcmp(signature.data(), expected_server_signature.data(), kScramKeyLen) == 0;
}

} // namespace protocol
} // namespace wfpg
