#ifdef NDEBUG
#undef NDEBUG
#endif
#include "WFPostgresClient.h"
#include <arpa/inet.h>
#include <iostream>
#include <cassert>

using namespace wfpg;
using namespace wfpg::protocol;

template <typename T>
static void assert_parameter(const PostgresParameter& parameter, int32_t oid,
                             int format, const T& expected) {
    assert(!parameter.is_null && parameter.type_oid == oid && parameter.format == format);
    T decoded{};
    assert(PostgresCellView(parameter.data.data(), parameter.data.size(),
                            parameter.type_oid, parameter.format).try_get(decoded));
    assert(decoded == expected);
}

void test_owned_row() {
    PostgresRow row;
    {
        std::string text = "alice_in_wonderland";
        row.append({text.data(), text.size(), PostgresOid::TEXT, 0});
        row.append({"", 0, PostgresOid::TEXT, 0});
        row.append({nullptr, 0, PostgresOid::INT2, 1});
    }
    PostgresRow copy = row;
    row.clear();
    PostgresRow moved = std::move(copy);
    std::string value;
    assert(moved[0].try_get(value) && value == "alice_in_wonderland");
    assert(!moved[1].is_null() && moved[1].try_get(value) && value.empty());
    assert(moved[2].is_null() && moved[2].type_oid() == PostgresOid::INT2 && moved[2].format() == 1);
    int16_t sentinel = 52;
    assert(!moved[2].try_get(sentinel) && sentinel == 52);
    std::string bytea_hex = "\\xdeadbeef0102";
    PostgresCellView bytea_cell(bytea_hex.data(), bytea_hex.size(), PostgresOid::BYTEA, 0);
    std::vector<uint8_t> decoded_bytes;
    assert(bytea_cell.try_get(decoded_bytes));
    assert(decoded_bytes.size() == 6);
    assert(decoded_bytes[0] == 0xde && decoded_bytes[1] == 0xad && decoded_bytes[2] == 0xbe && decoded_bytes[3] == 0xef);
    assert(decoded_bytes[4] == 0x01 && decoded_bytes[5] == 0x02);


    std::cout << "  Passed owned row lifetime and BYTEA decoding\n";
}

void test_request_natural_binding() {
    std::cout << "[Test] PostgresRequest complete type matrix parameter binding...\n";

    // Basic numbers, strings, bool, nullptr
    PostgresRequest req1;
    req1.set_query("SELECT $1, $2, $3, $4, $5, $6, $7;",
                   (int16_t)12, 1001, (int64_t)999999999LL, 3.14f, 2.718281828, "bob", nullptr);

    assert(req1.has_params());
    const auto& p1 = req1.get_params();
    assert(p1.size() == 7);
    assert_parameter(p1[0], PostgresOid::INT2, 1, int16_t(12));
    assert_parameter(p1[1], PostgresOid::INT4, 1, int32_t(1001));
    assert_parameter(p1[2], PostgresOid::INT8, 1, int64_t(999999999));
    assert_parameter(p1[3], PostgresOid::FLOAT4, 1, 3.14f);
    assert_parameter(p1[4], PostgresOid::FLOAT8, 1, 2.718281828);
    assert(p1[5].data == "bob" && p1[5].type_oid == PostgresOid::TEXT);
    assert(p1[6].is_null && p1[6].type_oid == 0);

    // Binary (BYTEA), UUID, Numeric, JSON
    std::vector<uint8_t> bin_data = {0xde, 0xad, 0xbe, 0xef};
    PostgresRequest req2;
    req2.set_query("INSERT INTO t VALUES ($1, $2, $3, $4);",
                   bin_data,
                   PostgresValue::uuid("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"),
                   PostgresValue::numeric("1234567890.123456789"),
                   PostgresValue::json("{\"k\":\"v\"}"));

    const auto& p2 = req2.get_params();
    assert(p2.size() == 4);
    assert_parameter(p2[0], PostgresOid::BYTEA, 1, bin_data);
    assert(p2[1].data == "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11" && p2[1].type_oid == PostgresOid::UUID);
    assert(p2[2].data == "1234567890.123456789" && p2[2].type_oid == PostgresOid::NUMERIC);
    assert(p2[3].data == "{\"k\":\"v\"}" && p2[3].type_oid == PostgresOid::JSON);

    // 1D Arrays
    std::vector<int32_t> int_arr = {1, 2, 3};
    std::vector<std::string> str_arr = {"alice", "bob"};
    PostgresRequest req3;
    req3.set_query("SELECT $1, $2;", int_arr, str_arr);
    const auto& p3 = req3.get_params();
    assert(p3.size() == 2);
    assert(p3[0].data == "{1,2,3}" && p3[0].type_oid == PostgresOid::INT4_ARRAY);
    assert(p3[1].data == "{\"alice\",\"bob\"}" && p3[1].type_oid == PostgresOid::TEXT_ARRAY);

    // Explicit parameters retain their caller-selected wire format.
    std::vector<PostgresParameter> manual;
    manual.emplace_back("42", 0, PostgresOid::INT4);
    manual.push_back(PostgresValue(int32_t(-42)).to_parameter());
    PostgresRequest explicit_request;
    explicit_request.set_query("SELECT $1, $2", manual);
    assert_parameter(explicit_request.get_params()[0], PostgresOid::INT4, 0, int32_t(42));
    assert_parameter(explicit_request.get_params()[1], PostgresOid::INT4, 1, int32_t(-42));

    std::cout << "  Passed PostgresRequest complete type matrix parameter binding\n";
}

void test_status_unification() {
    std::cout << "[Test] PostgresStatus unified error handling...\n";

    PostgresStatus s_ok = PostgresStatus::success();
    assert(s_ok.ok());
    assert((bool)s_ok);

    PostgresStatus s_err = PostgresStatus::from_transport_error(WFT_STATE_SYS_ERROR, ECONNRESET);
    assert(!s_err.ok());
    assert(s_err.transport_state() == WFT_STATE_SYS_ERROR);
    assert(s_err.transport_error() == ECONNRESET);

    PostgresError pg_err;
    pg_err.severity = "ERROR";
    pg_err.sql_state = "23505";
    pg_err.message = "duplicate key value violates unique constraint";

    PostgresStatus s_sql = PostgresStatus::from_server_error(pg_err);
    assert(!s_sql.ok());
    assert(s_sql.sqlstate() == "23505");
    assert(s_sql.to_string().find("23505") != std::string::npos);

    // Test get_status(nullptr)
    PostgresStatus s_null = get_status(nullptr);
    assert(!s_null.ok());
    assert(s_null.message() == "Task is null");

    std::cout << "  Passed PostgresStatus unified error handling\n";
}
void test_cursor_ownership_transfer() {
    std::cout << "[Test] PostgresResult ownership after task destruction...\n";

    // Create a real WFPostgresTask via factory
    WFPostgresTask* task = WFPostgresTaskFactory::create_postgres_task("postgres://localhost:5432/test", 0, nullptr);
    assert(task != nullptr);

    // Build a result row so its cell view must remain valid after the task dies.
    std::string row_description;
    uint16_t field_count = htons(1);
    uint32_t zero32 = 0;
    uint16_t zero16 = 0;
    uint32_t int4_oid = htonl(PostgresOid::INT4);
    uint16_t int4_size = htons(4);
    row_description.append((const char *)&field_count, sizeof(field_count));
    row_description.append("answer\0", 7);
    row_description.append((const char *)&zero32, sizeof(zero32));
    row_description.append((const char *)&zero16, sizeof(zero16));
    row_description.append((const char *)&int4_oid, sizeof(int4_oid));
    row_description.append((const char *)&int4_size, sizeof(int4_size));
    row_description.append((const char *)&zero32, sizeof(zero32));
    row_description.append((const char *)&zero16, sizeof(zero16));

    std::string data_row;
    uint32_t value_length = htonl(2);
    data_row.append((const char *)&field_count, sizeof(field_count));
    data_row.append((const char *)&value_length, sizeof(value_length));
    data_row += "42";

    auto make_frame = [](char type, const std::string& payload) {
        std::string frame(1, type);
        uint32_t length = htonl(static_cast<uint32_t>(payload.size() + 4));
        frame.append((const char *)&length, sizeof(length));
        frame.append(payload);
        return frame;
    };
    std::string mock_packet = make_frame('T', row_description) + make_frame('D', data_row) +
                              make_frame('C', std::string("SELECT 1\0", 9)) + make_frame('Z', "I");
    size_t sz = mock_packet.size();
    assert(task->get_resp()->append_data(mock_packet.data(), &sz) == 1);
    assert(sz == mock_packet.size());

    PostgresRow owned;
    {
        PostgresResult result(*task);
        task->dismiss();
        PostgresResult moved = std::move(result);
        auto cursor = moved.cursor();
        assert(cursor.get_command_tag() == "SELECT 1");
        assert(cursor.get_affected_rows() == 1);
        assert(cursor.get_fields().size() == 1 && cursor.get_fields()[0].name == "answer");
        std::vector<PostgresCellView> row;
        assert(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 1);
        int32_t answer = 0;
        assert(row[0].try_get(answer) && answer == 42);
        auto owned_cursor = moved.cursor();
        assert(owned_cursor.fetch_row(owned) == PostgresFetch::Row);
        assert(cursor.fetch_row(row) == PostgresFetch::End && !cursor.failed());
    }
    int32_t answer = 0;
    assert(owned.size() == 1 && owned[0].try_get(answer) && answer == 42);
}
void test_timestamptz_and_time_point() {
    std::cout << "[Test] TIMESTAMPTZ, microsecond precision, and try_get(time_point)...\n";

    // 1. PostgresValue time_point serialization
    auto now = std::chrono::system_clock::now();
    PostgresValue val_now(now);
    assert(!val_now.is_null());
    assert(val_now.type_oid() == PostgresOid::TIMESTAMPTZ);
    // Verify ends with +00
    std::string s_now = val_now.data();
    assert(s_now.size() >= 23); // "YYYY-MM-DD HH:MM:SS.uuuuuu+00"
    assert(s_now.substr(s_now.size() - 3) == "+00");

    // Test epoch-exact time_point with microseconds
    int64_t expected_micros = 1790000000123456LL; // around 2026
    std::chrono::system_clock::time_point tp_exact{std::chrono::microseconds(expected_micros)};
    PostgresValue val_exact(tp_exact);
    std::string s_exact = val_exact.data();
    assert(s_exact.find(".123456+00") != std::string::npos);

    // Pre-epoch serialization must borrow one second and retain the positive fraction.
    std::chrono::system_clock::time_point before_epoch{std::chrono::microseconds(-1)};
    PostgresValue val_before_epoch(before_epoch);
    assert(val_before_epoch.data() == "1969-12-31 23:59:59.999999+00");
    PostgresCellView before_epoch_cell(val_before_epoch.data().data(), val_before_epoch.data().size(),
                                       PostgresOid::TIMESTAMPTZ, 0);
    std::chrono::system_clock::time_point parsed_before_epoch;
    assert(before_epoch_cell.try_get(parsed_before_epoch) && parsed_before_epoch == before_epoch);

    std::string text_utc = "2026-09-25 14:30:00.123456+00";
    PostgresCellView cell_utc(text_utc.data(), text_utc.size(), PostgresOid::TIMESTAMPTZ, 0);
    struct tm tm_utc;
    int usec_utc = 0;
    assert(cell_utc.as_datetime(&tm_utc, &usec_utc));
    assert(usec_utc == 123456);
    assert(tm_utc.tm_year == 2026 - 1900);
    assert(tm_utc.tm_mon == 8); // September = 8 (0-based)
    assert(tm_utc.tm_mday == 25);
    assert(tm_utc.tm_hour == 14);
    assert(tm_utc.tm_min == 30);
    assert(tm_utc.tm_sec == 0);

    std::chrono::system_clock::time_point parsed_tp_utc, parsed_tp_cst, tp_res, tp_bin;
    assert(cell_utc.try_get(parsed_tp_utc));
    auto actual_micros_utc = std::chrono::duration_cast<std::chrono::microseconds>(
        parsed_tp_utc.time_since_epoch()).count();

    // Case B: +08:00 (Asia/Shanghai) -> should normalize to UTC 14:30:00
    std::string text_cst = "2026-09-25 22:30:00.123456+08:00";
    PostgresCellView cell_cst(text_cst.data(), text_cst.size(), PostgresOid::TIMESTAMPTZ, 0);
    struct tm tm_cst;
    int usec_cst = 0;
    assert(cell_cst.as_datetime(&tm_cst, &usec_cst));
    assert(usec_cst == 123456);
    assert(tm_cst.tm_hour == 14); // 22:30 - 8 hours = 14:30 UTC
    assert(cell_cst.try_get(parsed_tp_cst));
    auto actual_micros_cst = std::chrono::duration_cast<std::chrono::microseconds>(
        parsed_tp_cst.time_since_epoch()).count();
    assert(actual_micros_utc == actual_micros_cst);

    // Case C: ISO 8601 with 'T' and 'Z'
    std::string text_iso = "2026-09-25T14:30:00.123456Z";
    PostgresCellView cell_iso(text_iso.data(), text_iso.size(), PostgresOid::TIMESTAMPTZ, 0);
    assert(cell_iso.try_get(tp_res) && tp_res == parsed_tp_utc);

    // Case D: Negative timezone offset (-05:00)
    std::string text_est = "2026-09-25 09:30:00.123456-05";
    PostgresCellView cell_est(text_est.data(), text_est.size(), PostgresOid::TIMESTAMPTZ, 0);
    assert(cell_est.try_get(tp_res) && tp_res == parsed_tp_utc);

    // Compact offsets with minutes must normalize across the date boundary.
    const std::string crossing_midnight = "1970-01-01T05:29:59.999999+0530";
    PostgresCellView compact_offset(crossing_midnight.data(), crossing_midnight.size(),
                                    PostgresOid::TIMESTAMPTZ, 0);
    struct tm normalized = {};
    int normalized_usec = 0;
    assert(compact_offset.as_datetime(&normalized, &normalized_usec));
    assert(normalized.tm_year == 69 && normalized.tm_mon == 11 && normalized.tm_mday == 31);
    assert(normalized.tm_hour == 23 && normalized.tm_min == 59 && normalized.tm_sec == 59 &&
           normalized_usec == 999999);
    assert(compact_offset.try_get(tp_res) && tp_res == before_epoch);

    // 3. Roundtrip consistency: time_point -> PostgresValue -> PostgresCellView -> time_point
    PostgresCellView cell_roundtrip(s_exact.data(), s_exact.size(), PostgresOid::TIMESTAMPTZ, 0);
    assert(cell_roundtrip.try_get(tp_res));
    int64_t res_micros = std::chrono::duration_cast<std::chrono::microseconds>(
        tp_res.time_since_epoch()).count();
    assert(res_micros == expected_micros);

    int64_t pg_micros = expected_micros - 946684800000000LL;
    const uint32_t parts[] = {htonl(static_cast<uint64_t>(pg_micros) >> 32), htonl(pg_micros)};
    PostgresCellView cell_bin(parts, sizeof(parts), PostgresOid::TIMESTAMPTZ, 1);
    assert(cell_bin.try_get(tp_bin));
    int64_t bin_micros = std::chrono::duration_cast<std::chrono::microseconds>(
        tp_bin.time_since_epoch()).count();
    assert(bin_micros == expected_micros);

    std::cout << "  Passed TIMESTAMPTZ, microsecond precision, and try_get(time_point)\n";
}

static void test_binary_temporal_strings() {
    const struct {
        int32_t oid;
        int64_t wire;
        const char *expected;
    } cases[] = {
        {PostgresOid::DATE, 59, "2000-02-29"},
        {PostgresOid::DATE, -2451545, "4714-11-24 BC"},
        {PostgresOid::DATE, 2145031948, "5874897-12-31"},
        {PostgresOid::DATE, INT32_MIN, "-infinity"},
        {PostgresOid::DATE, INT32_MAX, "infinity"},
        {PostgresOid::DATE, -2451546, nullptr},
        {PostgresOid::DATE, 2145031949, nullptr},
        {PostgresOid::TIME, 1, "00:00:00.000001"},
        {PostgresOid::TIME, 86400000000LL, "24:00:00"},
        {PostgresOid::TIME, -1, nullptr},
        {PostgresOid::TIME, 86400000001LL, nullptr},
        {PostgresOid::TIMESTAMP, -1, "1999-12-31 23:59:59.999999"},
        {PostgresOid::TIMESTAMP, 100000, "2000-01-01 00:00:00.100000"},
        {PostgresOid::TIMESTAMP, 9223371331199999999LL, "294276-12-31 23:59:59.999999"},
        {PostgresOid::TIMESTAMP, INT64_MIN, "-infinity"},
        {PostgresOid::TIMESTAMP, INT64_MAX, "infinity"},
        {PostgresOid::TIMESTAMP, 9223371331200000000LL, nullptr},
        {PostgresOid::TIMESTAMPTZ, 0, "2000-01-01 00:00:00+00"},
        {PostgresOid::TIMESTAMPTZ, -211813488000000000LL, "4714-11-24 00:00:00+00 BC"},
        {PostgresOid::TIMESTAMPTZ, -211813488000000001LL, nullptr},
        {PostgresOid::TIMESTAMPTZ, INT64_MIN, "-infinity"},
        {PostgresOid::TIMESTAMPTZ, INT64_MAX, "infinity"},
    };
    for (const auto& entry : cases) {
        const uint64_t bits = static_cast<uint64_t>(entry.wire);
        const uint32_t bytes[] = {htonl(static_cast<uint32_t>(bits >> 32)),
                                  htonl(static_cast<uint32_t>(bits))};
        const bool date = entry.oid == PostgresOid::DATE;
        const PostgresCellView cell(bytes + (date ? 1 : 0), date ? 4 : 8, entry.oid, 1);
        std::string out = "unchanged";
        assert(cell.try_get(out) == (entry.expected != nullptr));
        assert(out == (entry.expected ? entry.expected : "unchanged"));
    }

    const uint32_t short_payload = 0;
    std::string out = "unchanged";
    assert(!PostgresCellView(&short_payload, sizeof(short_payload), PostgresOid::TIMESTAMP, 1)
                .try_get(out));
    assert(out == "unchanged");
}

static void test_time_wall_clock() {
    const char *texts[] = {"00:00:00", "23:59:59.999999", "24:00:00"};
    const int64_t micros[] = {0, 86399999999LL, 86400000000LL};
    const int hours[] = {0, 23, 24};
    const int minutes[] = {0, 59, 0};
    const int seconds[] = {0, 59, 0};
    const int fractions[] = {0, 999999, 0};
    for (size_t i = 0; i < sizeof(micros) / sizeof(*micros); ++i) {
        const std::string text = texts[i];
        const uint64_t bits = static_cast<uint64_t>(micros[i]);
        const uint32_t bytes[] = {htonl(static_cast<uint32_t>(bits >> 32)),
                                  htonl(static_cast<uint32_t>(bits))};
        const PostgresCellView cells[] = {
            PostgresCellView(text.data(), text.size(), PostgresOid::TIME, 0),
            PostgresCellView(bytes, sizeof(bytes), PostgresOid::TIME, 1)
        };
        for (size_t j = 0; j < sizeof(cells) / sizeof(*cells); ++j) {
            struct tm value = {};
            int usec = -1;
            assert(cells[j].as_time(&value, &usec));
            assert(value.tm_hour == hours[i] && value.tm_min == minutes[i] &&
                   value.tm_sec == seconds[i] && usec == fractions[i]);
            std::chrono::system_clock::time_point point{std::chrono::seconds(42)};
            assert(!cells[j].try_get(point));
            assert(point == std::chrono::system_clock::time_point(std::chrono::seconds(42)));
        }
    }
    const std::string invalid = "24:00:00.000001";
    struct tm unchanged = {};
    unchanged.tm_hour = 7;
    int usec = 123;
    assert(!PostgresCellView(invalid.data(), invalid.size(), PostgresOid::TIME, 0)
                .as_time(&unchanged, &usec));
    assert(unchanged.tm_hour == 7 && usec == 123);
}

int main() {
    test_owned_row();
    test_cursor_ownership_transfer();
    test_request_natural_binding();
    test_status_unification();
    test_timestamptz_and_time_point();
    test_binary_temporal_strings();
    test_time_wall_clock();
    std::cout << "All architectural remediation tests PASSED successfully!\n";
    return 0;
}
