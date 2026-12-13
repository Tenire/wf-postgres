#include <arpa/inet.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#ifdef WFPG_RUNTIME_PROBE
#include <sys/epoll.h>
#endif
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "PostgresAuth.h"
#include "PostgresResponse.h"
#include "PostgresResult.h"
#include "PostgresTask.h"
#include "ScramAuth.h"
#include "WFPostgresConnection.h"
#include "WFPostgresError.h"
#include "workflow/WFFacilities.h"
#include "workflow/WFHttpServer.h"
#include "workflow/WFTaskFactory.h"

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "        \
                      << #cond << "\n";                                        \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

using namespace wfpg;
using namespace wfpg::protocol;

#ifdef WFPG_RUNTIME_PROBE
namespace {

thread_local bool is_poller = false;
std::atomic<int> g_observed_pollers{0};
std::atomic<int> g_pbkdf2_calls{0};
std::atomic<int> g_pbkdf2_on_poller{0};

} // namespace

extern "C" {

int __real_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);
int __wrap_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout) {
    if (!is_poller) {
        is_poller = true;
        ++g_observed_pollers;
    }
    return __real_epoll_wait(epfd, events, maxevents, timeout);
}

int __real_PKCS5_PBKDF2_HMAC(const char *pass, int passlen,
                             const unsigned char *salt, int saltlen,
                             int iter, const EVP_MD *digest,
                             int keylen, unsigned char *out);

int __wrap_PKCS5_PBKDF2_HMAC(const char *pass, int passlen,
                             const unsigned char *salt, int saltlen,
                             int iter, const EVP_MD *digest,
                             int keylen, unsigned char *out) {
    g_pbkdf2_calls.fetch_add(1);
    if (is_poller) ++g_pbkdf2_on_poller;
    return __real_PKCS5_PBKDF2_HMAC(pass, passlen, salt, saltlen, iter, digest, keylen, out);
}

} // extern "C"
#endif

namespace {

std::string b64_encode(const unsigned char *data, size_t len) {
    size_t out_len = 4 * ((len + 2) / 3);
    std::string out(out_len + 1, '\0');
    int ret = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[0]), data, len);
    out.resize(ret);
    return out;
}

std::string extract_nonce(const std::string& client_first_bare) {
    size_t pos = client_first_bare.find("r=");
    REQUIRE(pos != std::string::npos);
    return client_first_bare.substr(pos + 2);
}

std::string make_pg_frame(char type, const std::string& payload) {
    std::string frame;
    frame.push_back(type);
    uint32_t len = htonl(static_cast<uint32_t>(4 + payload.size()));
    frame.append(reinterpret_cast<const char *>(&len), 4);
    frame.append(payload);
    return frame;
}

std::string make_auth_frame(uint32_t auth_type, const std::string& body) {
    std::string payload;
    uint32_t t = htonl(auth_type);
    payload.append(reinterpret_cast<const char *>(&t), 4);
    payload.append(body);
    return make_pg_frame('R', payload);
}

void compute_expected_scram(const std::string& password,
                            const std::string& raw_salt,
                            int iterations,
                            const std::string& client_first_bare,
                            const std::string& server_first,
                            const std::string& client_final_without_proof,
                            std::string *expected_proof_b64,
                            std::string *expected_server_sig_b64) {
    unsigned char salted[32];
#ifdef WFPG_RUNTIME_PROBE
    const auto derive = __real_PKCS5_PBKDF2_HMAC;
#else
    const auto derive = PKCS5_PBKDF2_HMAC;
#endif
    int ok = derive(password.data(), static_cast<int>(password.size()),
                    reinterpret_cast<const unsigned char *>(raw_salt.data()),
                    static_cast<int>(raw_salt.size()), iterations, EVP_sha256(), 32, salted);
    REQUIRE(ok == 1);

    unsigned char client_key[32];
    unsigned int len = 0;
    HMAC(EVP_sha256(), salted, 32, reinterpret_cast<const unsigned char *>("Client Key"), 10, client_key, &len);
    unsigned char stored_key[32];
    SHA256(client_key, 32, stored_key);

    std::string auth_msg = client_first_bare + "," + server_first + "," + client_final_without_proof;
    unsigned char client_sig[32];
    HMAC(EVP_sha256(), stored_key, 32,
         reinterpret_cast<const unsigned char *>(auth_msg.data()), auth_msg.size(),
         client_sig, &len);

    unsigned char proof[32];
    for (int i = 0; i < 32; ++i) {
        proof[i] = client_key[i] ^ client_sig[i];
    }
    *expected_proof_b64 = b64_encode(proof, 32);

    unsigned char server_key[32];
    HMAC(EVP_sha256(), salted, 32, reinterpret_cast<const unsigned char *>("Server Key"), 10, server_key, &len);
    unsigned char server_sig[32];
    HMAC(EVP_sha256(), server_key, 32,
         reinterpret_cast<const unsigned char *>(auth_msg.data()), auth_msg.size(),
         server_sig, &len);
    *expected_server_sig_b64 = b64_encode(server_sig, 32);
}

class MockFeedbackResponse : public PostgresResponse {
public:
    std::vector<std::string> sent_feedback;

    int append_public(const void *buf, size_t *size) {
        return this->append(buf, size);
    }

    using PostgresResponse::take_auth_continuation;
    using PostgresResponse::set_auth_continuation;

protected:
    virtual int feedback(const void *buf, size_t size) override {
        sent_feedback.emplace_back(static_cast<const char *>(buf), size);
        return static_cast<int>(size);
    }
};

void reset_cache() {
    ScramAuth::clear_cache();
#ifdef WFPG_RUNTIME_PROBE
    g_pbkdf2_calls = 0;
    g_pbkdf2_on_poller = 0;
#endif
}

void check_derivations(int expected) {
#ifdef WFPG_RUNTIME_PROBE
    REQUIRE(g_pbkdf2_calls.load() == expected);
    REQUIRE(g_pbkdf2_on_poller.load() == 0);
#else
    (void)expected;
#endif
}

void test_scram_cache_miss_and_hit() {
    reset_cache();
    REQUIRE(ScramAuth::cache_size() == 0);

    const std::string raw_salt = "saltsalt01234567";
    const std::string salt_b64 = b64_encode(reinterpret_cast<const unsigned char *>(raw_salt.data()), raw_salt.size());
    const int iterations = 4096;

    // 1. Cache miss
    ScramAuth a1;
    a1.init("alice", "s3cr3t_pw!");
    std::string cf1 = a1.generate_client_first_message();
    REQUIRE(cf1.rfind("n=alice,r=", 0) == 0);
    std::string cnonce1 = extract_nonce(cf1);
    std::string sf1 = "r=" + cnonce1 + "srvnonce1,s=" + salt_b64 + ",i=4096";
    std::string final1 = a1.generate_client_final_message(sf1);
    REQUIRE(!final1.empty());
    check_derivations(1);
    REQUIRE(ScramAuth::cache_size() == 1);

    std::string cf_no_proof1 = "c=biws,r=" + cnonce1 + "srvnonce1";
    std::string exp_proof1, exp_sig1;
    compute_expected_scram("s3cr3t_pw!", raw_salt, iterations, cf1, sf1, cf_no_proof1, &exp_proof1, &exp_sig1);
    REQUIRE(final1 == cf_no_proof1 + ",p=" + exp_proof1);
    REQUIRE(a1.verify_server_signature("v=" + exp_sig1));
    REQUIRE(!a1.verify_server_signature("v=" + std::string(43, 'A') + "="));

    // 2. Cache hit with fresh nonce
    ScramAuth a2;
    a2.init("alice", "s3cr3t_pw!");
    std::string cf2 = a2.generate_client_first_message();
    std::string cnonce2 = extract_nonce(cf2);
    REQUIRE(cnonce2 != cnonce1);
    std::string sf2 = "r=" + cnonce2 + "srvnonce2,s=" + salt_b64 + ",i=4096";
    std::string final2 = a2.generate_client_final_message(sf2);
    REQUIRE(!final2.empty());
    check_derivations(1);
    REQUIRE(ScramAuth::cache_size() == 1);

    std::string cf_no_proof2 = "c=biws,r=" + cnonce2 + "srvnonce2";
    std::string exp_proof2, exp_sig2;
    compute_expected_scram("s3cr3t_pw!", raw_salt, iterations, cf2, sf2, cf_no_proof2, &exp_proof2, &exp_sig2);
    REQUIRE(final2 == cf_no_proof2 + ",p=" + exp_proof2);
    REQUIRE(a2.verify_server_signature("v=" + exp_sig2));

    std::cout << "PASS test_scram_cache_miss_and_hit\n";
}

void test_scram_isolation_and_validation() {
    reset_cache();

    const std::string salt1 = "salt_aaaaaaaaaaa";
    const std::string salt2 = "salt_bbbbbbbbbbb";
    std::string salt1_b64 = b64_encode(reinterpret_cast<const unsigned char *>(salt1.data()), salt1.size());
    std::string salt2_b64 = b64_encode(reinterpret_cast<const unsigned char *>(salt2.data()), salt2.size());

    ScramAuth a;
    a.init("u", "pw1");
    std::string c1 = extract_nonce(a.generate_client_first_message());
    REQUIRE(!a.generate_client_final_message("r=" + c1 + "x,s=" + salt1_b64 + ",i=4096").empty());
    check_derivations(1);
    REQUIRE(ScramAuth::cache_size() == 1);

    // Different salt -> cache miss
    ScramAuth b;
    b.init("u", "pw1");
    std::string c2 = extract_nonce(b.generate_client_first_message());
    REQUIRE(!b.generate_client_final_message("r=" + c2 + "x,s=" + salt2_b64 + ",i=4096").empty());
    check_derivations(2);
    REQUIRE(ScramAuth::cache_size() == 2);

    // Different iterations -> cache miss
    ScramAuth c;
    c.init("u", "pw1");
    std::string c3 = extract_nonce(c.generate_client_first_message());
    REQUIRE(!c.generate_client_final_message("r=" + c3 + "x,s=" + salt1_b64 + ",i=4097").empty());
    check_derivations(3);
    REQUIRE(ScramAuth::cache_size() == 3);

    // Different password -> cache miss
    ScramAuth d;
    d.init("u", "pw2");
    std::string cf4 = d.generate_client_first_message();
    std::string nonce4 = extract_nonce(cf4);
    std::string sf4 = "r=" + nonce4 + "x,s=" + salt1_b64 + ",i=4096";
    std::string final4 = d.generate_client_final_message(sf4);
    REQUIRE(!final4.empty());
    check_derivations(4);
    REQUIRE(ScramAuth::cache_size() == 4);

    // Wrong password must not verify against pw1 server signature
    std::string unused_proof, pw1_sig;
    compute_expected_scram("pw1", salt1, 4096, cf4, sf4, "c=biws,r=" + nonce4 + "x", &unused_proof, &pw1_sig);
    REQUIRE(!d.verify_server_signature("v=" + pw1_sig));

    // Invalid parameter cases
    ScramAuth bad;
    bad.init("u", "pw1");
    // Before generate_client_first_message (empty client_nonce)
    REQUIRE(bad.generate_client_final_message("r=abc,s=" + salt1_b64 + ",i=4096").empty());
    std::string bad_cf = bad.generate_client_first_message();
    std::string bad_nonce = extract_nonce(bad_cf);
    REQUIRE(bad.generate_client_final_message("r=" + bad_nonce + ",s=" + salt1_b64 + ",i=4096").empty()); // not extended
    REQUIRE(bad.generate_client_final_message("r=wrongprefix" + bad_nonce + ",s=" + salt1_b64 + ",i=4096").empty());
    REQUIRE(bad.generate_client_final_message("r=" + bad_nonce + "x,s=" + salt1_b64 + ",i=0").empty());
    REQUIRE(bad.generate_client_final_message("r=" + bad_nonce + "x,s=" + salt1_b64 + ",i=4096abc").empty());
    REQUIRE(bad.generate_client_final_message("r=" + bad_nonce + "x,i=4096").empty());
    const std::string prefix = "r=" + bad_nonce + "x,s=" + salt1_b64 + ",i=";
    for (const char *suffix : {"", "-1", "+1", "01", " 1", "2147483648", "10,i=20", "10,s=abcd"}) {
        REQUIRE(bad.generate_client_final_message(prefix + suffix).empty());
    }
    REQUIRE(bad.generate_client_final_message("r=" + bad_nonce + "x,s=a=b=,i=10").empty());
    check_derivations(4);

    std::cout << "PASS test_scram_isolation_and_validation\n";
}

void test_scram_lru_eviction() {
    reset_cache();

    auto run_with_salt_id = [](int id) {
        std::string raw_salt = "salt_" + std::to_string(id) + "_pad";
        while (raw_salt.size() < 12) raw_salt.push_back('x');
        std::string salt_b64 = b64_encode(reinterpret_cast<const unsigned char *>(raw_salt.data()), raw_salt.size());
        ScramAuth s;
        s.init("u", "pw");
        std::string nonce = extract_nonce(s.generate_client_first_message());
        std::string res = s.generate_client_final_message("r=" + nonce + "srv,s=" + salt_b64 + ",i=10");
        REQUIRE(!res.empty());
    };

    for (int i = 0; i < 256; ++i) {
        run_with_salt_id(i);
    }
    REQUIRE(ScramAuth::cache_size() == 256);
    check_derivations(256);

    // Promote entry 0 to MRU
    run_with_salt_id(0);
    check_derivations(256);

    // Insert 256th+1 entry -> should evict entry 1 (LRU), keeping entry 0
    run_with_salt_id(256);
    REQUIRE(ScramAuth::cache_size() == 256);
    check_derivations(257);

    // Entry 0 must still hit
    run_with_salt_id(0);
    check_derivations(257);

    // Entry 1 must miss
    run_with_salt_id(1);
    check_derivations(258);

    std::cout << "PASS test_scram_lru_eviction\n";
}

void test_response_defers_pbkdf2(const std::string& invalid_final) {
    reset_cache();

    const std::string user = "pguser";
    const std::string pass = "pgpass";
    const std::string raw_salt = "0123456789abcdef";
    const std::string salt_b64 = b64_encode(reinterpret_cast<const unsigned char *>(raw_salt.data()), raw_salt.size());

    // Round 1: AuthenticationSASL -> feedback(client-first) -> AuthenticationSASLContinue
    MockFeedbackResponse r1;
    r1.set_is_startup(true);
    r1.set_auth(user, pass);

    std::string sasl_mechs = "SCRAM-SHA-256";
    sasl_mechs.push_back('\0');
    sasl_mechs.push_back('\0');
    std::string f10 = make_auth_frame(10, sasl_mechs);

    size_t sz1 = f10.size();
    REQUIRE(r1.append_public(f10.data(), &sz1) == 0);
    REQUIRE(r1.sent_feedback.size() == 1);
    check_derivations(0);

    // Extract client_first_message_bare from feedback 'p' frame
    const std::string& fb = r1.sent_feedback[0];
    REQUIRE(fb.size() > 5 && fb[0] == 'p');
    const char *p = fb.data() + 5;
    size_t mech_len = strlen(p);
    REQUIRE(std::string(p, mech_len) == "SCRAM-SHA-256");
    uint32_t cf_len = 0;
    memcpy(&cf_len, p + mech_len + 1, 4);
    cf_len = ntohl(cf_len);
    std::string cf_full(p + mech_len + 1 + 4, cf_len);
    REQUIRE(cf_full.rfind("n,,", 0) == 0);
    std::string cf_bare = cf_full.substr(3);
    std::string cnonce = extract_nonce(cf_bare);

    std::string sf = "r=" + cnonce + "srv,s=" + salt_b64 + ",i=4096";
    std::string f11 = make_auth_frame(11, sf);
    std::string stream1 = f11 + "OVERREAD";
    size_t sz2 = stream1.size();
    int ret = r1.append_public(stream1.data(), &sz2);
    REQUIRE(ret == 1);
    REQUIRE(sz2 == f11.size());
    REQUIRE(!r1.is_error());
    auto exchange = r1.take_auth_continuation();
    REQUIRE(exchange && exchange->outcome() == PostgresAuth::Outcome::Continue);
    REQUIRE(!r1.take_auth_continuation());
    check_derivations(0);
    REQUIRE(ScramAuth::cache_size() == 0);

    std::string client_final = exchange->prepare_client_final();
    REQUIRE(!client_final.empty());
    check_derivations(1);

    std::string exp_proof, exp_sig;
    compute_expected_scram(pass, raw_salt, 4096, cf_bare, sf, "c=biws,r=" + cnonce + "srv", &exp_proof, &exp_sig);
    REQUIRE(client_final == "c=biws,r=" + cnonce + "srv,p=" + exp_proof);

    // Round 2: AuthenticationSASLFinal + AuthenticationOk + K + Z
    MockFeedbackResponse r2;
    r2.set_is_startup(true);
    r2.set_auth_continuation(std::move(exchange));
    if (!invalid_final.empty()) {
        size_t n = invalid_final.size();
        REQUIRE(r2.append_public(invalid_final.data(), &n) == 1);
        REQUIRE(r2.is_error());
        REQUIRE(r2.get_internal_error() == WFT_ERR_POSTGRES_AUTH_FAILED);
        return;
    }

    std::string k_payload;
    uint32_t pid = htonl(4242);
    uint32_t secret = htonl(9999);
    k_payload.append(reinterpret_cast<const char *>(&pid), 4);
    k_payload.append(reinterpret_cast<const char *>(&secret), 4);

    std::string round2_wire =
        make_auth_frame(12, "v=" + exp_sig) +
        make_auth_frame(0, "") +
        make_pg_frame('K', k_payload) +
        make_pg_frame('Z', "I");

    size_t sz3 = round2_wire.size();
    REQUIRE(r2.append_public(round2_wire.data(), &sz3) == 1);
    REQUIRE(sz3 == round2_wire.size());
    REQUIRE(!r2.is_error());
    exchange = r2.take_auth_continuation();
    REQUIRE(exchange && exchange->outcome() == PostgresAuth::Outcome::Complete);
    REQUIRE(r2.get_backend_pid() == 4242);

    std::cout << "PASS test_response_defers_pbkdf2\n";
}

void run_live_tests(const std::string& url, const std::string& ssl_url) {
    reset_cache();
    for (int expected : {123, 456}) {
        WFFacilities::WaitGroup wg(1);
        int64_t value = -1;
        auto *task = WFPostgresTaskFactory::create_postgres_task(url, 0, [&](WFPostgresTask *t) {
            if (t->get_state() == WFT_STATE_SUCCESS && !t->get_resp()->is_error()) {
                PostgresResultCursor cursor(*t->get_resp());
                std::vector<PostgresCellView> row;
                REQUIRE(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 && row[0].try_get(value));
            }
            wg.done();
        });
        task->set_keep_alive(0);
        task->get_req()->set_query("SELECT " + std::to_string(expected));
        task->start();
        wg.wait();
        REQUIRE(value == expected);
        REQUIRE(ScramAuth::cache_size() == 1);
        check_derivations(1);
    }
#ifdef WFPG_RUNTIME_PROBE
    REQUIRE(g_observed_pollers.load() > 0);
    std::cout << "PASS cold and cached SCRAM: pollers=" << g_observed_pollers.load()
              << ", derivations=1, on_poller=0\n";
#else
    std::cout << "PASS cold and cached SCRAM (without runtime probe)\n";
#endif

    {
        reset_cache();

        WFHttpServer http_server([](WFHttpTask *http_task) {
            http_task->get_resp()->append_output_body("ok", 2);
        });
        REQUIRE(http_server.start("127.0.0.1", 0) == 0);
        struct sockaddr_in addr;
        socklen_t addrlen = sizeof(addr);
        REQUIRE(http_server.get_listen_addr(reinterpret_cast<struct sockaddr *>(&addr), &addrlen) == 0);
        unsigned short http_port = ntohs(addr.sin_port);
        std::string http_url = "http://127.0.0.1:" + std::to_string(http_port) + "/";

        constexpr int kNumPg = 32;
        constexpr int kNumHttp = 32;
        WFFacilities::WaitGroup wg(kNumPg + kNumHttp);
        std::atomic<int> pg_ok{0};
        std::atomic<int> http_ok{0};

        for (int i = 0; i < kNumPg; ++i) {
            auto *pg = WFPostgresTaskFactory::create_postgres_task(url, 0, [&, i](WFPostgresTask *t) {
                if (t->get_state() == WFT_STATE_SUCCESS && !t->get_resp()->is_error()) {
                    PostgresResultCursor cursor(*t->get_resp());
                    std::vector<PostgresCellView> row;
                    int32_t value;
                    if (cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 && row[0].try_get(value) && value == i) {
                        pg_ok.fetch_add(1);
                    }
                }
                wg.done();
            });
            pg->set_keep_alive(0);
            pg->get_req()->set_query("SELECT " + std::to_string(i) + ";");
            pg->start();
        }

        for (int i = 0; i < kNumHttp; ++i) {
            auto *http = WFTaskFactory::create_http_task(http_url, 0, 0, [&](WFHttpTask *t) {
                if (t->get_state() == WFT_STATE_SUCCESS) {
                    http_ok.fetch_add(1);
                }
                wg.done();
            });
            http->start();
        }

        wg.wait();
        http_server.stop();
        REQUIRE(pg_ok.load() == kNumPg);
        REQUIRE(http_ok.load() == kNumHttp);
        REQUIRE(ScramAuth::cache_size() == 1);
#ifdef WFPG_RUNTIME_PROBE
        REQUIRE(g_pbkdf2_calls.load() >= 1);
        REQUIRE(g_pbkdf2_on_poller.load() == 0);
        std::cout << "PBKDF2 calls: " << g_pbkdf2_calls.load() << '\n';
#endif
        std::cout << "PASS live concurrent SCRAM + HTTP burst\n";
    }

    {
        ParsedURI parsed;
        REQUIRE(URIParser::parse(url, parsed) == 0);
        std::string user = "postgres";
        if (parsed.userinfo) {
            const char *colon = strchr(parsed.userinfo, ':');
            user = colon ? std::string(parsed.userinfo, colon - parsed.userinfo) : std::string(parsed.userinfo);
        }
        std::string bad_url = std::string(parsed.scheme ? parsed.scheme : "postgres") + "://" +
                              user + ":wrong_password_123@" +
                              (parsed.host ? parsed.host : "127.0.0.1") + ":" +
                              (parsed.port ? parsed.port : "5432") +
                              (parsed.path ? parsed.path : "/postgres");
        if (parsed.query) bad_url += std::string("?") + parsed.query;

        reset_cache();
        WFFacilities::WaitGroup wg(1);
        int state = -1, err = 0;
        auto *task = WFPostgresTaskFactory::create_postgres_task(bad_url, 1, [&](WFPostgresTask *t) {
            state = t->get_state();
            err = t->get_error();
            wg.done();
        });
        task->get_req()->set_query("SELECT 1;");
        task->start();
        wg.wait();
        REQUIRE(state == WFT_STATE_TASK_ERROR && err == WFT_ERR_POSTGRES_AUTH_FAILED);
        check_derivations(1);
        std::cout << "PASS live auth failure\n";
    }

    {
        reset_cache();
        WFPostgresConnection conn(91001);
        REQUIRE(conn.init(url) == 0);

        int pid = 0;
        auto exec_sync = [&](const std::string& sql) {
            WFFacilities::WaitGroup wg(1);
            int state = -1;
            bool sql_err = false;
            auto *t = conn.create_query_task(sql, [&](WFPostgresTask *task) {
                state = task->get_state();
                sql_err = task->get_resp()->is_error();
                if (!pid) pid = task->get_resp()->get_backend_pid();
                REQUIRE(pid > 0 && pid == task->get_resp()->get_backend_pid());
                wg.done();
            });
            t->start();
            wg.wait();
            REQUIRE(state == WFT_STATE_SUCCESS && !sql_err);
        };

        exec_sync("SELECT 10;");
        exec_sync("BEGIN;");
        exec_sync("SELECT 20;");
        exec_sync("COMMIT;");

        WFFacilities::WaitGroup disc_wg(1);
        auto *disc = conn.create_disconnect_task([&](WFPostgresTask *t) {
            REQUIRE(t->get_state() == WFT_STATE_SUCCESS);
            disc_wg.done();
        });
        disc->start();
        disc_wg.wait();
        conn.deinit();
        check_derivations(1);
        std::cout << "PASS live fixed connection reuse\n";
    }

    if (!ssl_url.empty()) {
        reset_cache();
        WFFacilities::WaitGroup wg(1);
        int state = -1;
        bool sql_err = false;
        std::string ssl_active;
        auto *task = WFPostgresTaskFactory::create_postgres_task(ssl_url, 0, [&](WFPostgresTask *t) {
            state = t->get_state();
            sql_err = t->get_resp()->is_error();
            if (state == WFT_STATE_SUCCESS && !sql_err) {
                PostgresResultCursor cursor(*t->get_resp());
                std::vector<PostgresCellView> row;
                REQUIRE(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1 && row[0].try_get(ssl_active));
            }
            wg.done();
        });
        task->set_keep_alive(0);
        task->get_req()->set_query("SELECT ssl FROM pg_stat_ssl WHERE pid = pg_backend_pid();");
        task->start();
        wg.wait();
        REQUIRE(state == WFT_STATE_SUCCESS && !sql_err && ssl_active == "t");
        check_derivations(1);
        std::cout << "PASS live SSL + SCRAM\n";
    }
}

} // namespace

int main(int argc, char *argv[]) {
    test_scram_cache_miss_and_hit();
    test_scram_isolation_and_validation();
    test_scram_lru_eviction();
    test_response_defers_pbkdf2(make_auth_frame(12, "v=" + std::string(43, 'B') + "="));
    test_response_defers_pbkdf2(make_auth_frame(0, ""));
    test_response_defers_pbkdf2(make_pg_frame('Z', "I"));
    test_response_defers_pbkdf2("");

    if (argc > 1) {
        std::string url = argv[1];
        std::string ssl_url = (argc > 2) ? argv[2] : "";
        run_live_tests(url, ssl_url);
    }

    std::cout << "All SCRAM tests passed!\n";
    return 0;
}
