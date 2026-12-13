#ifdef NDEBUG
#undef NDEBUG
#endif
#include <iostream>
#include <string.h>
#include <arpa/inet.h>
#include <cassert>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "PostgresResult.h"
#include "PostgresResponse.h"
#include "WFPostgresError.h"


using namespace wfpg;
using namespace wfpg::protocol;

template<class Owner>
static auto can_borrow_cell(int) -> decltype(std::declval<Owner>()[0], std::true_type{});
template<class Owner>
static std::false_type can_borrow_cell(...);

static_assert(decltype(can_borrow_cell<const PostgresRow&>(0))::value, "named rows support views");
static_assert(!decltype(can_borrow_cell<PostgresRow>(0))::value, "temporary row would leave a dangling view");
static_assert(!decltype(can_borrow_cell<PostgresArray>(0))::value, "temporary array would leave a dangling view");
static_assert(!std::is_constructible<PostgresResultCursor, const PostgresResponse&&>::value,
              "temporary response would leave a dangling cursor");

std::string make_frame(char type, const std::string& payload) {
    std::string frame;
    frame.push_back(type);
    uint32_t len = htonl(payload.size() + 4);
    frame.append((char*)&len, 4);
    frame.append(payload);
    return frame;
}

class TestResponse : public PostgresResponse {
public:
    int append_public(const void *buf, size_t *size) {
        return this->append(buf, size);
    }
};

void test_parser() {
    TestResponse resp;
    
    std::string data;
    data += make_frame('R', std::string(4, '\0')); // AuthOk
    const char version[] = "server_version\0" "18.0\0";
    data += make_frame('S', std::string(version, sizeof(version) - 1));
    data += make_frame('Z', "I"); // Idle
    
    // Add some pipeline garbage that shouldn't be consumed
    data += "garbage";

    size_t size = data.size();
    
    int ret = resp.append_public(data.c_str(), &size);
    assert(ret == 1);
    assert(size == data.size() - 7);
    assert(resp.get_parameters().at("server_version") == "18.0");
              
    // Check over-read garbage truncation
    assert(resp.get_buf_size() == size);
}

void test_malformed_frame() {
    TestResponse resp;
    std::string data;
    data.push_back('R');
    uint32_t bad_len = htonl(2); // Length < 4
    data.append((char*)&bad_len, 4);
    
    size_t size = data.size();
    int ret = resp.append_public(data.c_str(), &size);
    assert(ret == 1);
    assert(resp.is_error());
    assert(resp.get_internal_error() == WFT_ERR_POSTGRES_BAD_RESPONSE);
}

void test_parameter_and_backend_key() {
    TestResponse resp;
    
    // Construct S (ParameterStatus) frame: "client_encoding" = "UTF8"
    std::string param_data;
    param_data.append("client_encoding");
    param_data.push_back('\0');
    param_data.append("UTF8");
    param_data.push_back('\0');
    std::string s_frame = make_frame('S', param_data);
    
    // Construct K (BackendKeyData) frame: PID 1234, Secret 5678
    std::string k_data;
    uint32_t pid = htonl(1234);
    uint32_t secret = htonl(5678);
    k_data.append((char*)&pid, 4);
    k_data.append((char*)&secret, 4);
    std::string k_frame = make_frame('K', k_data);
    
    std::string data = s_frame + k_frame;
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    
    // Verify results
    assert(resp.get_parameters().at("client_encoding") == "UTF8");
    assert(resp.get_backend_pid() == 1234);
    assert(resp.get_backend_secret_key() == 5678);
}

void test_invalid_startup_sequence() {
    TestResponse response;
    response.set_is_startup(true);
    std::string data = make_frame('R', std::string(4, '\0')) + make_frame('D', "") + make_frame('Z', "I");
    size_t size = data.size();
    assert(response.append_public(data.data(), &size) == 1);
    assert(response.get_internal_error() == WFT_ERR_POSTGRES_PROTOCOL_ERROR);
}

void test_startup_error_no_z() {
    TestResponse resp;
    resp.set_is_startup(true);
    const char payload[] = "SFATAL\0MInvalid password\0\0";
    std::string data = make_frame('E', std::string(payload, sizeof(payload) - 1));
    size_t size = data.size();
    int ret = resp.append_public(data.c_str(), &size);
    assert(ret == 1);
    assert(resp.is_error());
    assert(resp.get_error_msg() == "Invalid password");
}

void test_malformed_metadata_t() {
    TestResponse resp;
    std::string data;
    // RowDescription length 5 (no num_fields)
    data.push_back('T');
    uint32_t bad_len = htonl(5);
    data.append((char*)&bad_len, 4);
    data.push_back(0); // 1 byte garbage
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    PostgresResultCursor cursor(resp);
    assert(cursor.failed() && cursor.get_fields().empty());
}

void test_malformed_data_d() {
    TestResponse resp;
    std::string data;
    data += make_frame('T', std::string(2, '\0'));
    // DataRow length 5 (no num_cols)
    data.push_back('D');
    uint32_t bad_len = htonl(5);
    data.append((char*)&bad_len, 4);
    data.push_back(0);
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    PostgresResultCursor cursor(resp);
    std::vector<PostgresCellView> row;
    assert(cursor.fetch_row(row) == PostgresFetch::Error);
    assert(cursor.failed() && row.empty());
}

template<class Row>
void check_completed_rows(const std::string& frames, size_t valid, PostgresFetch terminal) {
    std::string desc("\0\2", 2);
    for (char name : {'a', 'b'}) {
        desc.push_back(name);
        desc.append(19, '\0'); // name terminator and fixed field metadata
    }
    std::string data = make_frame('T', desc) + frames + make_frame('C', std::string("SELECT 2\0", 9))
                     + make_frame('C', std::string("SELECT 0\0", 9)) + make_frame('Z', "I");
    TestResponse resp;
    size_t size = data.size();
    int ret = resp.append_public(data.data(), &size);
    assert(ret == 1 && size == data.size());
    PostgresResultCursor cursor(resp);
    Row row;
    for (size_t i = 0; i < valid; ++i) {
        assert(cursor.fetch_row(row) == PostgresFetch::Row);
        assert(!cursor.failed() && row.size() == 2);
    }
    assert(cursor.fetch_row(row) == terminal);
    assert(row.size() == 0 && cursor.failed() == (terminal == PostgresFetch::Error));
    assert(cursor.fetch_row(row) == terminal);
    assert(cursor.next_result_set() == (terminal == PostgresFetch::End));
    assert(cursor.failed() == (terminal == PostgresFetch::Error));
}

template<class Row>
void test_completed_rows() {
    const std::string value("\0\0\0\1A", 5);
    const std::string two("\0\2", 2);
    const auto good = make_frame('D', two + value + value);
    const auto wrong = make_frame('D', std::string("\0\1", 2) + value);
    check_completed_rows<Row>(good + wrong, 1, PostgresFetch::Error);
    check_completed_rows<Row>(wrong, 0, PostgresFetch::Error);
    check_completed_rows<Row>(wrong + good, 0, PostgresFetch::Error);
    check_completed_rows<Row>(make_frame('D', std::string(1, '\0')), 0, PostgresFetch::Error);
    const auto truncated = make_frame('D', two + value + value.substr(0, 4));
    check_completed_rows<Row>(truncated, 0, PostgresFetch::Error);
    check_completed_rows<Row>(good + truncated, 1, PostgresFetch::Error);
    check_completed_rows<Row>(good + make_frame('D', two + value + value + "X"), 1, PostgresFetch::Error);
    check_completed_rows<Row>(good + good, 2, PostgresFetch::End);
    check_completed_rows<Row>("", 0, PostgresFetch::End);
    check_completed_rows<Row>(make_frame('D', two + value + std::string(4, '\xff')), 1, PostgresFetch::End);
}

std::string make_cell_description(uint16_t fields) {
    const uint16_t count = htons(fields);
    const uint32_t oid = htonl(PostgresOid::BYTEA);
    const uint16_t format = htons(1);
    std::string desc(reinterpret_cast<const char *>(&count), sizeof(count));
    for (uint16_t i = 0; i < fields; ++i) {
        desc.append("value", 6); // Field name and terminator
        desc.append(6, '\0'); // Table OID and column number
        desc.append(reinterpret_cast<const char *>(&oid), sizeof(oid));
        desc.append(6, '\xff'); // Variable type size and no type modifier
        desc.append(reinterpret_cast<const char *>(&format), sizeof(format));
    }
    return make_frame('T', desc);
}

void check_same_cell(PostgresCellView actual, PostgresCellView expected) {
    assert(actual.type_oid() == expected.type_oid() && actual.format() == expected.format());
    assert(actual.is_null() == expected.is_null() && actual.length() == expected.length());
    if (actual.length()) assert(memcmp(actual.data(), expected.data(), actual.length()) == 0);
}

void test_fetch_row_view() {
    const std::string desc = make_cell_description(3);
    const std::string three("\0\3", 2);
    const std::string binary("\0\0\0\3A\0B", 7);
    const std::string null(4, '\xff');
    const std::string empty(4, '\0');
    const std::string select_one = make_frame('C', std::string("SELECT 1\0", 9));
    const std::string data = desc + make_frame('D', three + binary + null + empty)
                           + make_frame('D', three + empty + binary + null)
                           + make_frame('D', three + null + empty + binary)
                           + make_frame('C', std::string("SELECT 3\0", 9))
                           + make_cell_description(1) + make_frame('D', std::string("\0\1\0\0\0\1C", 7))
                           + make_frame('D', std::string("\0\1\0\0\0\1D", 7))
                           + make_frame('C', std::string("SELECT 2\0", 9))
                           + make_cell_description(0) + make_frame('D', std::string(2, '\0'))
                           + select_one + make_frame('Z', "I");
    TestResponse resp;
    size_t size = data.size();
    assert(resp.append_public(data.data(), &size) == 1 && size == data.size());

    PostgresRowView saved;
    assert(saved.empty() && saved.size() == 0);
    {
        PostgresResultCursor cursor(resp);
        PostgresRowView view;
        std::vector<PostgresCellView> cells;
        PostgresRow owned;
        assert(cursor.fetch_row(view) == PostgresFetch::Row && view.size() == 3 && !view.empty());
        const PostgresRowView first = view;
        assert(cursor.fetch_row(cells) == PostgresFetch::Row && cells.size() == 3);
        assert(cursor.fetch_row(owned) == PostgresFetch::Row && owned.size() == 3);
        for (size_t i = 0; i < first.size(); ++i) {
            check_same_cell(first[i], cells[(i + 1) % 3]);
            check_same_cell(first[i], owned[(i + 2) % 3]);
        }

        std::vector<PostgresCellView> exhausted;
        const auto capacity = exhausted.capacity();
        assert(cursor.fetch_row(exhausted) == PostgresFetch::End && exhausted.capacity() == capacity);
        assert(cursor.fetch_row(view) == PostgresFetch::End && view.empty() && !cursor.failed());
        assert(cursor.next_result_set());
        PostgresCellView cell;
        assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
        assert(cell.length() == 1 && memcmp(cell.data(), "C", 1) == 0);
        assert(cursor.fetch_row(view) == PostgresFetch::Row && view.size() == 1);
        assert(view[0].length() == 1 && memcmp(view[0].data(), "D", 1) == 0);
        assert(cursor.next_result_set());
        assert(cursor.fetch_row(view) == PostgresFetch::Row && view.empty() && view.size() == 0);
        assert(cursor.fetch_row(view) == PostgresFetch::End && !cursor.failed());
        saved = first;
    }

    const char *first_value = static_cast<const char *>(resp.get_buf()) + desc.size() + 5 + 2 + 4;
    assert(saved.size() == 3 && saved[0].data() == first_value);
    assert(saved[0].type_oid() == PostgresOid::BYTEA && saved[0].format() == 1);
    assert(saved[0].length() == 3 && memcmp(saved[0].data(), "A\0B", 3) == 0);
    assert(saved[1].is_null() && saved[1].length() == 0);
    assert(!saved[2].is_null() && saved[2].length() == 0);
    size_t column = 0;
    for (PostgresCellView cell : saved)
        check_same_cell(cell, saved.at(column++));
    assert(column == saved.size());
    try { (void)saved[saved.size()]; assert(false); }
    catch (const std::out_of_range&) {}
    try { (void)saved.at(saved.size()); assert(false); }
    catch (const std::out_of_range&) {}
}

void check_cleared_cell(const PostgresCellView& cell) {
    assert(cell.is_null() && cell.length() == 0 && cell.type_oid() == 0 && cell.format() == 0);
}

void test_fetch_cell() {
    const std::string one("\0\1", 2);
    const std::string desc = make_cell_description(1);
    const std::string data = desc
                           + make_frame('D', one + std::string("\0\0\0\3A\0B", 7))
                           + make_frame('D', one + std::string("\0\0\0\1C", 5))
                           + make_frame('D', one + std::string(4, '\xff'))
                           + make_frame('D', one + std::string(4, '\0'))
                           + make_frame('C', std::string("SELECT 4\0", 9)) + make_frame('Z', "I");
    TestResponse resp;
    size_t size = data.size();
    assert(resp.append_public(data.data(), &size) == 1 && size == data.size());

    PostgresResultCursor cursor(resp);
    PostgresCellView cell;
    assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
    assert(cell.type_oid() == PostgresOid::BYTEA && cell.format() == 1);
    const char *first_value = static_cast<const char *>(resp.get_buf()) + desc.size() + 5 + 2 + 4;
    assert(cell.data() == first_value && cell.length() == 3 && memcmp(cell.data(), "A\0B", 3) == 0);
    const PostgresCellView first = cell;

    std::vector<PostgresCellView> row;
    assert(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1);
    assert(row[0].length() == 1 && memcmp(row[0].data(), "C", 1) == 0);
    assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
    assert(cell.is_null() && cell.length() == 0 && cell.type_oid() == PostgresOid::BYTEA && cell.format() == 1);
    assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
    assert(!cell.is_null() && cell.length() == 0);

    assert(cursor.fetch_cell(cell) == PostgresFetch::End && !cursor.failed());
    check_cleared_cell(cell);
    assert(cursor.fetch_cell(cell) == PostgresFetch::End);
    assert(cursor.fetch_row(row) == PostgresFetch::End && row.empty());
    assert(memcmp(first.data(), "A\0B", 3) == 0);
}

void check_fetch_cell_error(PostgresResultCursor& cursor, PostgresCellView& cell) {
    assert(!cursor.failed());
    assert(cursor.fetch_cell(cell) == PostgresFetch::Error && cursor.failed());
    check_cleared_cell(cell);

    const PostgresCellView stale("stale", 5, PostgresOid::BYTEA, 1);
    cell = stale;
    assert(cursor.fetch_cell(cell) == PostgresFetch::Error);
    check_cleared_cell(cell);
    std::vector<PostgresCellView> row(1, stale);
    assert(cursor.fetch_row(row) == PostgresFetch::Error && row.empty());
    assert(!cursor.next_result_set() && cursor.failed());
}

void test_fetch_cell_invalid_width() {
    for (uint16_t fields : {0, 2}) {
        const std::string desc = make_cell_description(fields);
        const uint16_t count = htons(fields);
        std::string payload(reinterpret_cast<const char *>(&count), sizeof(count));
        for (uint16_t i = 0; i < fields; ++i)
            payload.append("\0\0\0\1A", 5);
        const std::string empty = make_frame('C', std::string("SELECT 0\0", 9));
        const std::string data = desc + empty
                               + desc + make_frame('D', payload) + make_frame('C', std::string("SELECT 1\0", 9))
                               + empty + make_frame('Z', "I");
        TestResponse resp;
        size_t size = data.size();
        assert(resp.append_public(data.data(), &size) == 1 && size == data.size());

        PostgresResultCursor cursor(resp);
        const PostgresCellView stale("stale", 5, PostgresOid::BYTEA, 1);
        PostgresCellView cell = stale;
        assert(cursor.fetch_cell(cell) == PostgresFetch::End && !cursor.failed());
        check_cleared_cell(cell);
        assert(cursor.next_result_set());
        cell = stale;
        check_fetch_cell_error(cursor, cell);
    }
}

void test_fetch_cell_malformed_final_row() {
    const std::string one("\0\1", 2);
    const std::string value("\0\0\0\1A", 5);
    const std::string good = make_frame('D', one + value);
    const std::string prefix = make_cell_description(1) + good;
    const std::string suffix = make_frame('C', std::string("SELECT 2\0", 9)) + make_frame('Z', "I");
    const std::string malformed[] = {
        std::string(1, '\0'),                 // Partial column count
        one + value.substr(0, 3),             // Partial field length
        one + value.substr(0, 4),             // Missing field data
        one + std::string("\xff\xff\xff\xfe", 4), // Invalid negative field length
        one + value + "X",                  // Trailing data after the sole field
    };
    for (const auto& payload : malformed) {
        const std::string data = prefix + make_frame('D', payload) + suffix;
        TestResponse resp;
        size_t size = data.size();
        assert(resp.append_public(data.data(), &size) == 1 && size == data.size());
        PostgresResultCursor cursor(resp);
        PostgresCellView cell;
        assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
        assert(cell.length() == 1 && memcmp(cell.data(), "A", 1) == 0);
        check_fetch_cell_error(cursor, cell);
    }

    const std::string partial = prefix + good.substr(0, good.size() - 1);
    TestResponse resp;
    size_t size = partial.size();
    assert(resp.append_public(partial.data(), &size) == 0);
    PostgresResultCursor cursor(resp);
    PostgresCellView cell;
    assert(cursor.fetch_cell(cell) == PostgresFetch::Row);
    assert(cell.length() == 1 && memcmp(cell.data(), "A", 1) == 0);
    check_fetch_cell_error(cursor, cell);

    PostgresResultCursor view_cursor(resp);
    PostgresRowView view;
    assert(view_cursor.fetch_row(view) == PostgresFetch::Row && view.size() == 1);
    const PostgresRowView first = view;
    assert(view_cursor.fetch_row(view) == PostgresFetch::Error && view.empty() && view_cursor.failed());
    view = first;
    assert(view_cursor.fetch_row(view) == PostgresFetch::Error && view.empty());
    assert(view_cursor.fetch_cell(cell) == PostgresFetch::Error);
    check_cleared_cell(cell);
    assert(!view_cursor.next_result_set());
}

void test_malformed_command_c() {
    TestResponse resp;
    std::string data;
    data.push_back('C');
    uint32_t bad_len = htonl(4); // No payload
    data.append((char*)&bad_len, 4);
    data.push_back('Z');
    uint32_t z_len = htonl(5);
    data.append((char*)&z_len, 4);
    data.push_back('I');
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    PostgresResultCursor cursor(resp);
    std::vector<PostgresCellView> row;
    assert(cursor.fetch_row(row) == PostgresFetch::Error);
    assert(cursor.get_command_tag() == ""); // Should safely ignore tag if len=4
}

void test_malformed_sasl_mechanism_list() {
    TestResponse resp;
    std::string data;
    data.push_back('R');
    uint32_t len = htonl(21); // 4 (len) + 4 (auth_type) + 13 (string)
    data.append((char*)&len, 4);
    uint32_t auth_type = htonl(10); // SASL
    data.append((char*)&auth_type, 4);
    // mechanism list without terminating NUL
    data.append("SCRAM-SHA-256"); // No \0 at the end!
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    assert(resp.is_error());
    assert(resp.get_internal_error() == WFT_ERR_POSTGRES_PROTOCOL_ERROR);
}

void test_multi_result() {
    TestResponse resp;
    std::string data;
    // RowDescription: 1 field
    std::string rd;
    int16_t num_fields = htons(1);
    rd.append((char*)&num_fields, 2);
    rd += "col1"; rd.push_back('\0');
    uint32_t zero32 = 0; uint16_t zero16 = 0;
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    
    data += make_frame('T', rd);
    // DataRow: 1 col, len 1, "A"
    std::string dr;
    dr.append((char*)&num_fields, 2);
    uint32_t col_len = htonl(1);
    dr.append((char*)&col_len, 4);
    dr += "A";
    data += make_frame('D', dr);
    data += make_frame('C', std::string("SELECT 1\0", 9));
    
    // Result Set 2 (NoData)
    data += make_frame('n', "");
    data += make_frame('C', std::string("SELECT 0\0", 9));
    data += make_frame('Z', "I");
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    
    PostgresResultCursor cursor(resp);
    std::vector<PostgresCellView> row;
    assert(cursor.fetch_row(row) == PostgresFetch::Row);
    PostgresCellView first = row.at(0);
    assert(cursor.fetch_row(row) == PostgresFetch::End);
    assert(cursor.get_command_tag() == "SELECT 1");
    
    bool has_next1 = cursor.next_result_set();
    assert(has_next1 == true);
    assert(cursor.fetch_row(row) == PostgresFetch::End);
    std::string value;
    assert(first.try_get(value) && value == "A");
    assert(cursor.get_command_tag() == "SELECT 0");
    assert(!cursor.next_result_set());
    PostgresRow owned;
    {
        PostgresResult result(std::move(resp));
        auto read = result.cursor();
        assert(read.fetch_row(owned) == PostgresFetch::Row);
        assert(read.next_result_set());
    }
    assert(owned.size() == 1 && owned[0].try_get(value) && value == "A");
}

void test_map_fetch() {
    TestResponse resp;
    std::string data;
    // RowDescription: 2 fields (id, name)
    std::string rd;
    int16_t num_fields = htons(2);
    rd.append((char*)&num_fields, 2);
    rd += "id"; rd.push_back('\0');
    uint32_t zero32 = 0; uint16_t zero16 = 0;
    uint32_t oid = htonl(PostgresOid::INT4);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&oid, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    
    rd += "name"; rd.push_back('\0');
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    
    data += make_frame('T', rd);
    
    // DataRow: 2 cols
    std::string dr;
    dr.append((char*)&num_fields, 2);
    uint32_t col_len1 = htonl(1);
    dr.append((char*)&col_len1, 4);
    dr += "1";
    uint32_t col_len2 = htonl(3);
    dr.append((char*)&col_len2, 4);
    dr += "Bob";
    data += make_frame('D', dr);
    data += make_frame('C', std::string("SELECT 1\0", 9));
    data += make_frame('Z', "I");
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    
    PostgresResultCursor cursor(resp);
    std::map<std::string, PostgresCellView> row_map;
    assert(cursor.fetch_row(row_map) == PostgresFetch::Row);
    int32_t id;
    std::string name;
    assert(row_map.at("id").try_get(id) && id == 1);
    assert(row_map.at("name").try_get(name) && name == "Bob");
    assert(cursor.fetch_row(row_map) == PostgresFetch::End);
}

void test_jsonb_and_array() {
    TestResponse resp;
    std::string data;
    // RowDescription: 2 fields (data_jsonb, ids_array)
    std::string rd;
    int16_t num_fields = htons(2);
    rd.append((char*)&num_fields, 2);
    
    // Format = 1 (Binary) for both to trigger our new parsers
    rd += "data_jsonb"; rd.push_back('\0');
    uint32_t zero32 = 0; uint16_t zero16 = 0;
    uint32_t json_oid = htonl(PostgresOid::JSONB);
    uint32_t array_oid = htonl(PostgresOid::INT4_ARRAY);
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&json_oid, 4); rd.append((char*)&zero16, 2);
    uint16_t format1 = htons(1);
    rd.append((char*)&zero32, 4); rd.append((char*)&format1, 2);
    
    rd += "ids_array"; rd.push_back('\0');
    rd.append((char*)&zero32, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&array_oid, 4); rd.append((char*)&zero16, 2);
    rd.append((char*)&zero32, 4); rd.append((char*)&format1, 2);
    
    data += make_frame('T', rd);
    
    // DataRow
    std::string dr;
    dr.append((char*)&num_fields, 2);
    
    // JSONB: \x01 + {"key": "val"}
    std::string jsonb_str = "{\"key\": \"val\"}";
    uint32_t col_len1 = htonl(1 + jsonb_str.size());
    dr.append((char*)&col_len1, 4);
    dr.push_back(1); // JSONB version
    dr += jsonb_str;
    
    // Array: {1, 2}
    std::string arr_data;
    uint32_t ndims = htonl(1); arr_data.append((char*)&ndims, 4);
    uint32_t has_nulls = htonl(0); arr_data.append((char*)&has_nulls, 4);
    uint32_t element_oid = htonl(23); arr_data.append((char*)&element_oid, 4); // INT4
    uint32_t dim_len = htonl(2); arr_data.append((char*)&dim_len, 4);
    uint32_t lbound = htonl(1); arr_data.append((char*)&lbound, 4);
    
    uint32_t elem_len = htonl(4);
    uint32_t val1 = htonl(1);
    arr_data.append((char*)&elem_len, 4); arr_data.append((char*)&val1, 4);
    uint32_t val2 = htonl(2);
    arr_data.append((char*)&elem_len, 4); arr_data.append((char*)&val2, 4);
    
    uint32_t col_len2 = htonl(arr_data.size());
    dr.append((char*)&col_len2, 4);
    dr += arr_data;
    
    data += make_frame('D', dr);
    data += make_frame('C', std::string("SELECT 1\0", 9));
    data += make_frame('Z', "I");
    
    size_t size = data.size();
    resp.append_public(data.c_str(), &size);
    
    PostgresResultCursor cursor(resp);
    std::map<std::string, PostgresCellView> row_map;
    assert(cursor.fetch_row(row_map) == PostgresFetch::Row);
    std::string json;
    assert(row_map.at("data_jsonb").try_get(json) && json == "{\"key\": \"val\"}");
    PostgresArray arr;
    assert(row_map.at("ids_array").try_get(arr) && arr.size() == 2);
    int32_t n;
    assert(arr[0].try_get(n) && n == 1);
    assert(arr[1].try_get(n) && n == 2);
}

void test_transaction_state() {
    TestResponse resp;
    size_t size;
    
    // Simulate 'Z' frame with 'T' (In Transaction)
    std::string packet = make_frame('Z', "T");
    size = packet.size();
    int ret = resp.append_public(packet.data(), &size);
    assert(ret == 1);
    assert(size == packet.size());
    assert(resp.get_transaction_state() == 'T');

    // Simulate 'Z' frame with 'E' (Failed Transaction)
    TestResponse resp2;
    packet = make_frame('Z', "E");
    size = packet.size();
    ret = resp2.append_public(packet.data(), &size);
    assert(ret == 1);
    assert(size == packet.size());
    assert(resp2.get_transaction_state() == 'E');
}

void test_notification() {
    TestResponse resp;
    size_t size;
    
    // NotificationResponse: 'A' + len + pid(4) + channel(\0) + payload(\0)
    std::string packet;
    uint32_t pid = htonl(9999);
    packet.append((char*)&pid, 4);
    packet.append("test_channel");
    packet.push_back('\0');
    packet.append("test_payload");
    packet.push_back('\0');
    
    std::string frame = make_frame('A', packet);
    frame += make_frame('Z', "I");
    size = frame.size();
    int ret = resp.append_public(frame.data(), &size);
    assert(ret == 1);
    
    const auto& notifs = resp.get_notifications();
    assert(notifs.size() == 1);
    assert(notifs[0].backend_pid == 9999);
    assert(notifs[0].channel == "test_channel");
    assert(notifs[0].payload == "test_payload");
}

void test_copy() {
    TestResponse resp;
    size_t size;
    
    // Simulate 'H' (CopyOutResponse)
    std::string packet_H;
    packet_H.append("\0", 1); // text format
    uint16_t num_cols = htons(2);
    packet_H.append((char*)&num_cols, 2);
    uint16_t fmt = htons(0); // text
    packet_H.append((char*)&fmt, 2);
    packet_H.append((char*)&fmt, 2);
    std::string frame_H = make_frame('H', packet_H);
    
    // Simulate 'd' (CopyData)
    std::string frame_d = make_frame('d', "1\t2\n");
    
    // Simulate 'c' (CopyDone)
    std::string frame_c = make_frame('c', "");
    
    // Simulate 'C' (CommandComplete)
    std::string frame_C = make_frame('C', std::string("COPY 1\0", 7));
    
    // Simulate 'Z' (ReadyForQuery)
    std::string frame_Z = make_frame('Z', "I");
    
    // Combine them all
    std::string full_stream = frame_H + frame_d + frame_c + frame_C + frame_Z;
    
    size = full_stream.size();
    int ret = resp.append_public(full_stream.data(), &size);
    assert(ret == 1); // finishes on 'Z'
    
    PostgresResultCursor cursor(resp);
    std::vector<PostgresCellView> row;
    assert(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1);
    std::string text;
    assert(row[0].try_get(text) && text == "1\t2\n");

    PostgresResultCursor cell_cursor(resp);
    PostgresCellView cell;
    assert(cell_cursor.fetch_cell(cell) == PostgresFetch::Row);
    assert(cell.data() == row[0].data() && cell.try_get(text) && text == "1\t2\n");
    assert(cell.type_oid() == PostgresOid::TEXT && cell.format() == 0);
    assert(cell_cursor.fetch_cell(cell) == PostgresFetch::End && !cell_cursor.failed());
    check_cleared_cell(cell);

    PostgresResultCursor view_cursor(resp);
    PostgresRowView view;
    assert(view_cursor.fetch_row(view) == PostgresFetch::Row && view.size() == 1);
    check_same_cell(view[0], row[0]);
    assert(view[0].data() == row[0].data());
    assert(view_cursor.fetch_row(view) == PostgresFetch::End && view.empty() && !view_cursor.failed());
}

int main() {
    std::cout << "Running Workflow Postgres Plugin Tests..." << std::endl;
    std::cerr << "test_parser..." << std::endl;
    test_parser();
    std::cerr << "test_malformed..." << std::endl;
    test_malformed_frame();
    test_startup_error_no_z();
    test_invalid_startup_sequence();
    test_malformed_metadata_t();
    test_malformed_data_d();
    test_completed_rows<std::vector<PostgresCellView>>();
    test_completed_rows<PostgresRow>();
    test_completed_rows<std::map<std::string, PostgresCellView>>();
    test_completed_rows<std::unordered_map<std::string, PostgresCellView>>();
    test_completed_rows<PostgresRowView>();
    test_fetch_row_view();
    test_fetch_cell();
    test_fetch_cell_invalid_width();
    test_fetch_cell_malformed_final_row();
    test_malformed_command_c();
    test_malformed_sasl_mechanism_list();
    std::cerr << "test_multi_result..." << std::endl;
    test_multi_result();
    std::cerr << "test_parameter..." << std::endl;
    test_parameter_and_backend_key();
    std::cerr << "test_map_fetch..." << std::endl;
    test_map_fetch();
    std::cerr << "test_jsonb_and_array..." << std::endl;
    test_jsonb_and_array();
    std::cerr << "test_transaction_state..." << std::endl;
    test_transaction_state();
    std::cerr << "test_notification..." << std::endl;
    test_notification();
    std::cerr << "test_copy..." << std::endl;
    test_copy();
    std::cout << "All tests passed!" << std::endl;
    return 0;
}
