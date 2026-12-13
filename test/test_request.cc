#ifdef NDEBUG
#undef NDEBUG
#endif
#include "PostgresRequest.h"
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <string>
#include <vector>

using wfpg::protocol::PostgresParameter;
using wfpg::protocol::PostgresRequest;

class Request : public PostgresRequest
{
public:
    using PostgresRequest::encode;

    void startup(const std::string& user, const std::string& db,
                 const std::map<std::string, std::string>& params)
    {
        kind_ = Kind::Startup;
        user_ = user;
        db_ = db;
        startup_params_ = params;
    }
};

static uint32_t read32(const std::string& bytes, size_t offset)
{
    assert(offset + 4 <= bytes.size());
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i)
        value = (value << 8) | static_cast<unsigned char>(bytes[offset + i]);
    return value;
}

static std::string encode(Request& request)
{
    struct iovec vector;
    assert(request.encode(&vector, 1) == 1);
    return std::string(static_cast<const char *>(vector.iov_base), vector.iov_len);
}

static std::string message_types(const std::string& bytes)
{
    std::string types;
    for (size_t offset = 0; offset < bytes.size();) {
        types.push_back(bytes[offset]);
        uint32_t length = read32(bytes, offset + 1);
        assert(length >= 4 && length <= bytes.size() - offset - 1);
        offset += 1 + length;
    }
    return types;
}

static void expect_error(Request& request, int error)
{
    struct iovec vector;
    errno = 0;
    assert(request.encode(&vector, 1) == -1);
    assert(errno == error);
}

static void test_kind_transitions()
{
    Request request;
    request.set_query("SELECT $1", 7);
    assert(request.kind() == Request::Kind::Extended && request.has_params());
    assert(message_types(encode(request)) == "PBDES");
    request.set_query("SELECT 1");
    assert(request.kind() == Request::Kind::Query && !request.has_params());
    assert(request.get_params().empty());
    assert(message_types(encode(request)) == "Q");

    request.set_copy_fail("failed");
    assert(request.is_copy_fail());
    request.set_copy_data("payload", true);
    assert(request.is_copy_done() && !request.is_copy_fail());
    assert(message_types(encode(request)) == "dc");
    request.set_copy_data("next");
    assert(request.is_copy() && !request.is_copy_done() && !request.is_copy_fail());
    assert(message_types(encode(request)) == "d");
    request.set_copy_fail("again");
    assert(!request.is_copy_done() && message_types(encode(request)) == "f");
    request.set_wait_notification(true);
    assert(request.is_wait_notification() && !request.is_copy());
    assert(request.encode(nullptr, 0) == 0);
    request.set_query("SELECT 2", std::vector<std::string>());
    assert(request.has_params() && !request.is_wait_notification());
    assert(message_types(encode(request)) == "PBDES");
    request.set_wait_notification(false);
    assert(request.kind() == Request::Kind::Extended);
    request.set_wait_notification(true);
    request.set_wait_notification(false);
    assert(request.kind() == Request::Kind::Query);
    assert(request.get_query().empty() && request.get_params().empty());
    assert(encode(request) == std::string("Q\0\0\0\5\0", 6));
}

static void test_copy_payloads()
{
    Request request;
    request.set_copy_data("");
    assert(encode(request) == std::string("d\0\0\0\4", 5));
    request.set_copy_data("", true);
    assert(encode(request) == std::string("c\0\0\0\4", 5));
    const std::string binary("a\0b", 3);
    request.set_copy_data(binary, true);
    std::string bytes = encode(request);
    assert(message_types(bytes) == "dc");
    assert(read32(bytes, 1) == 7 && bytes.substr(5, 3) == binary);
    Request batch;
    assert(batch.append_copy_data(binary) && batch.append_copy_data("x") && batch.finish_copy());
    assert(!batch.finish_copy() && !batch.append_copy_data("extra"));
    assert(message_types(encode(batch)) == "ddc");
    Request limited;
    limited.set_size_limit(10);
    assert(limited.append_copy_data("x") && !limited.finish_copy());
    struct iovec out;
    assert(limited.encode(&out, 1) == -1 && errno == EOVERFLOW);
    request.set_copy_fail(binary);
    expect_error(request, EINVAL);
    request.set_copy_data(binary);
    assert(message_types(encode(request)) == "d");
}

static void test_extended_names_and_values()
{
    Request request;
    const std::string binary("a\0b", 3);
    std::vector<PostgresParameter> params;
    params.push_back(PostgresParameter(binary, 1, 17));
    params.push_back(PostgresParameter());
    request.set_statement_name("stmt");
    request.set_portal_name("portal");
    request.set_result_format(1);
    request.set_query("SELECT $1, $2", params);
    std::string bytes = encode(request);
    assert(message_types(bytes) == "PBDES");
    size_t bind = 1 + read32(bytes, 1);
    size_t value = bind + 5 + 7 + 5 + 2 + 4 + 2;
    assert(read32(bytes, value) == 3 && bytes.substr(value + 4, 3) == binary);
    assert(read32(bytes, value + 7) == UINT32_MAX);
    request.set_skip_parse(true);
    assert(message_types(encode(request)) == "BDES");

    request.set_query("SELECT 1");
    request.set_copy_data("data");
    assert(request.get_query().empty() && request.get_portal_name().empty());
    assert(request.get_params().empty() && !request.skip_parse());
    assert(request.get_result_format() == 0);
    request.set_query("SELECT 3", params);
    bytes = encode(request);
    assert(message_types(bytes) == "PBDES" && bytes[5] == '\0');
}

static void test_invalid_cstrings_and_formats()
{
    Request request;
    const std::string invalid("a\0b", 3);
    request.set_query(invalid);
    expect_error(request, EINVAL);
    request.set_query(invalid, std::vector<PostgresParameter>());
    expect_error(request, EINVAL);
    request.set_query("SELECT 1", std::vector<PostgresParameter>());
    request.set_statement_name(invalid);
    expect_error(request, EINVAL);
    request.set_statement_name("statement");
    request.set_portal_name(invalid);
    expect_error(request, EINVAL);
    request.set_portal_name("portal");
    request.set_result_format(65536);
    expect_error(request, EINVAL);
    request.set_result_format(0);
    request.set_query("SELECT $1", std::vector<PostgresParameter>(1, PostgresParameter("x", 65536)));
    expect_error(request, EINVAL);
    request.set_query("SELECT 1");
    errno = 0;
    assert(request.encode(nullptr, 0) == -1 && errno == EINVAL);
}

static void test_parameter_count_limit()
{
    Request request;
    std::vector<PostgresParameter> params(UINT16_MAX);
    request.set_query("SELECT 1", params);
    std::string bytes = encode(request);
    assert(message_types(bytes) == "PBDES");
    size_t count = 5 + 1 + std::string("SELECT 1").size() + 1;
    assert(static_cast<unsigned char>(bytes[count]) == 255);
    assert(static_cast<unsigned char>(bytes[count + 1]) == 255);
    params.push_back(PostgresParameter());
    request.set_query("SELECT 1", params);
    expect_error(request, EOVERFLOW);
    request.set_skip_parse(true);
    expect_error(request, EOVERFLOW);
}

static void test_startup_fields()
{
    Request request;
    std::map<std::string, std::string> params;
    params["application_name"] = "offline";
    params["user"] = "ignored";
    request.startup("alice", "database", params);
    std::string bytes = encode(request);
    assert(read32(bytes, 0) == bytes.size());
    assert(read32(bytes, 4) == 196610);
    const char expected[] = "user\0alice\0database\0database\0application_name\0offline\0\0";
    assert(bytes.substr(8) == std::string(expected, sizeof(expected) - 1));
    const std::string invalid("a\0b", 3);
    request.startup(invalid, "", {});
    expect_error(request, EINVAL);
    request.startup("alice", invalid, {});
    expect_error(request, EINVAL);
    params.clear();
    params[invalid] = "value";
    request.startup("alice", "", params);
    expect_error(request, EINVAL);
    params.clear();
    params["key"] = invalid;
    request.startup("alice", "", params);
    expect_error(request, EINVAL);
    params.clear();
    params[""] = "value";
    request.startup("alice", "", params);
    expect_error(request, EINVAL);
    request.set_query("SELECT 1");
    assert(message_types(encode(request)) == "Q");
}

int main()
{
    test_kind_transitions();
    test_copy_payloads();
    test_extended_names_and_values();
    test_invalid_cstrings_and_formats();
    test_parameter_count_limit();
    test_startup_fields();
}
