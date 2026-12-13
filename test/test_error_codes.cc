#include "workflow/WFFacilities.h"
#include "workflow/URIParser.h"
#include "workflow/StringUtil.h"
#include "WFPostgresError.h"
#include "PostgresTask.h"
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <stdlib.h>
#include <vector>
#include <unistd.h>

using namespace wfpg;
using namespace wfpg::protocol;

static std::string lower_copy(std::string value)
{
    for (size_t i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    return value;
}

static std::string set_query_param(const std::string& url, const std::string& key,
                                   const std::string& value)
{
    size_t fragment_pos = url.find('#');
    std::string base = fragment_pos == std::string::npos ? url : url.substr(0, fragment_pos);
    std::string fragment = fragment_pos == std::string::npos ? "" : url.substr(fragment_pos);

    size_t query_pos = base.find('?');
    std::string head = query_pos == std::string::npos ? base : base.substr(0, query_pos);
    std::string query = query_pos == std::string::npos ? "" : base.substr(query_pos + 1);

    std::map<std::string, std::string> params = URIParser::split_query(query);
    const std::string lower_key = lower_copy(key);
    std::string result;

    for (std::map<std::string, std::string>::const_iterator it = params.begin();
         it != params.end(); ++it) {
        if (lower_copy(it->first) == lower_key)
            continue;
        if (!result.empty())
            result += '&';
        result += it->first;
        result += '=';
        result += it->second;
    }

    if (!result.empty())
        result += '&';
    result += key;
    result += '=';
    result += StringUtil::url_encode_component(value);

    return head + "?" + result + fragment;
}

static std::string replace_userinfo(const std::string& url, const std::string& user,
                                    const std::string& password)
{
    size_t scheme_pos = url.find("://");
    size_t auth_start = scheme_pos == std::string::npos ? 0 : scheme_pos + 3;
    size_t auth_end = url.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos)
        auth_end = url.size();

    size_t at = url.rfind('@', auth_end);
    size_t host_start = (at != std::string::npos && at >= auth_start) ? at + 1 : auth_start;
    std::string host_part = url.substr(host_start, auth_end - host_start);

    return url.substr(0, auth_start) +
           StringUtil::url_encode_component(user) + ":" +
           StringUtil::url_encode_component(password) + "@" +
           host_part + url.substr(auth_end);
}

static std::string get_user(const std::string& url)
{
    ParsedURI uri;
    if (URIParser::parse(url, uri) != 0 || !uri.userinfo)
        return "wfpg_user";

    std::string info = uri.userinfo;
    size_t colon = info.find(':');
    std::string user = colon == std::string::npos ? info : info.substr(0, colon);
    StringUtil::url_decode(user);
    return user.empty() ? "wfpg_user" : user;
}

static std::string make_bad_ca_file()
{
    const char *tmpdir = std::getenv("TMPDIR");
    std::string directory = (tmpdir && *tmpdir) ? tmpdir : "/tmp";
    std::string pattern = directory + "/wfpg-bad-ca-XXXXXX";

    std::string path(pattern.begin(), pattern.end());
    std::vector<char> name(path.begin(), path.end());
    name.push_back('\0');

    int fd = mkstemp(name.data());
    if (fd < 0)
        return "";

    const char *pem = "-----BEGIN CERTIFICATE-----\nnot a certificate\n-----END CERTIFICATE-----\n";
    size_t length = std::strlen(pem);
    ssize_t written = ::write(fd, pem, length);
    ::close(fd);

    if (written != static_cast<ssize_t>(length)) {
        ::unlink(name.data());
        return "";
    }

    return std::string(name.data());
}

static int run_expect_error(const std::string& url, int expected_error, const std::string& test_name)
{
    WFFacilities::WaitGroup wait_group(1);
    std::atomic<bool> passed{false};

    auto *task = WFPostgresTaskFactory::create_postgres_task(
        url, 0, [&wait_group, expected_error, test_name, &passed](WFPostgresTask *t) {
            int state = t->get_state();
            int error = t->get_error();

            if (state == WFT_STATE_TASK_ERROR && error == expected_error) {
                std::cout << "SUCCESS [" << test_name << "]: intercepted error " << error << "\n";
                passed = true;
            } else {
                std::cerr << "FAILED [" << test_name << "]: expected TASK_ERROR with error "
                          << expected_error << ", got state=" << state << " error=" << error << "\n";
            }
            wait_group.done();
        });

    if (!task) {
        std::cerr << "FAILED [" << test_name << "]: task creation failed\n";
        return 1;
    }

    task->get_req()->set_query("SELECT 1;");
    task->set_receive_timeout(5000);
    task->start();
    wait_group.wait();
    return passed ? 0 : 1;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "USAGE: " << argv[0] << " <postgres_url>\n";
        return 1;
    }

    const std::string base_url = argv[1];
    int result = 0;

    const char *no_ssl_url = std::getenv("WFPG_TEST_NO_SSL_URL");
    if (no_ssl_url && *no_ssl_url) {
        std::string fixture = no_ssl_url;
        if (lower_copy(fixture).compare(0, 13, "postgresqls://") == 0) {
            std::cerr << "FAILED [SSL NOT_SUPPORTED]: WFPG_TEST_NO_SSL_URL must be a plain "
                         "postgres:// endpoint without TLS support\n";
            result = 1;
        } else {
            std::string url = set_query_param(fixture, "sslmode", "require");
            if (run_expect_error(url, WFT_ERR_POSTGRES_SSL_NOT_SUPPORTED,
                                 "SSL NOT_SUPPORTED") != 0)
                result = 1;
        }
    } else {
        std::cout << "SKIP [SSL NOT_SUPPORTED]: set WFPG_TEST_NO_SSL_URL to a non-TLS "
                     "postgres:// endpoint\n";
    }

    std::string bad_ca = make_bad_ca_file();
    if (bad_ca.empty()) {
        std::cerr << "FAILED [SSL CERT_FAILED]: could not create invalid CA fixture\n";
        result = 1;
    } else {
        std::string url = set_query_param(base_url, "sslmode", "verify-full");
        url = set_query_param(url, "sslrootcert", bad_ca);
        if (run_expect_error(url, WFT_ERR_POSTGRES_SSL_CERT_FAILED, "SSL CERT_FAILED") != 0)
            result = 1;
        ::unlink(bad_ca.c_str());
    }

    std::string auth_url = replace_userinfo(base_url, get_user(base_url) + "_wfpg_missing_role",
                                            "wfpg_wrong_password");
    if (run_expect_error(auth_url, WFT_ERR_POSTGRES_AUTH_FAILED, "AUTH_FAILED") != 0)
        result = 1;

    return result;
}
