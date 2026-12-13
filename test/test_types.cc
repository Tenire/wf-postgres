#ifdef NDEBUG
#undef NDEBUG
#endif
#include "workflow/WFFacilities.h"
#include "WFPostgresConnection.h"
#include "PostgresResult.h"
#include <iostream>
#include <atomic>
#include <cassert>
#include <stdint.h>
#include <cstring>
#include <cstdlib>
#include <ctime>

using namespace wfpg;
using namespace wfpg::protocol;

std::atomic<int> success_count{0};

static PostgresCellView text_cell(const char *text, int32_t oid)
{
    return PostgresCellView(text, strlen(text), oid, 0);
}

static void encode_integer(int64_t value, unsigned char *bytes, size_t size)
{
    uint64_t bits = static_cast<uint64_t>(value);
    for (size_t i = size; i != 0; --i) {
        bytes[i - 1] = static_cast<unsigned char>(bits);
        bits >>= 8;
    }
}

template<class T>
static void expect_conversion_failure(PostgresCellView cell, const T& fallback)
{
    bool threw = false;
    try {
        cell.as<T>();
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);

    threw = false;
    try {
        cell.value_or(fallback);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);
}

static void test_value_conversions()
{
    PostgresCellView null;
    bool threw = false;
    try {
        null.as<int32_t>();
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);
    assert(null.value_or(int32_t(7)) == 7);
    assert(null.value_or(true));
    assert(null.value_or<std::string>("fallback") == "fallback");
    assert(text_cell("0", PostgresOid::INT4).as<int32_t>() == 0);
    assert(text_cell("0", PostgresOid::INT4).value_or(int32_t(7)) == 0);
    assert(!text_cell("false", PostgresOid::BOOL).value_or(true));
    assert(text_cell("42", PostgresOid::INT8).as<int64_t>() == 42);
    assert(text_cell("1.5", PostgresOid::FLOAT4).as<float>() == 1.5f);
    assert(text_cell("2.5", PostgresOid::FLOAT8).value_or(9.0) == 2.5);
    assert(text_cell("", PostgresOid::TEXT).value_or<std::string>("fallback").empty());

    expect_conversion_failure(text_cell("invalid", PostgresOid::INT4), int32_t(7));
    expect_conversion_failure(text_cell("2147483648", PostgresOid::INT4), int32_t(7));
    expect_conversion_failure(text_cell("9223372036854775808", PostgresOid::INT8), int64_t(7));
    expect_conversion_failure(text_cell("32768", PostgresOid::INT2), int16_t(7));
    expect_conversion_failure(text_cell("1e1000", PostgresOid::FLOAT8), 7.0);
    expect_conversion_failure(text_cell("invalid", PostgresOid::BOOL), true);
    expect_conversion_failure(text_cell("{1,", PostgresOid::INT4_ARRAY), PostgresArray());

    unsigned char bytes[2];
    encode_integer(-32768, bytes, sizeof(bytes));
    PostgresCellView binary(bytes, sizeof(bytes), PostgresOid::INT2, 1);
    assert(binary.as<int16_t>() == -32768);
    assert(binary.value_or(int64_t(7)) == -32768);

    std::string text, defaulted_text;
    std::vector<uint8_t> bytea;
    PostgresArray array, defaulted_array;
    std::chrono::system_clock::time_point timestamp;
    {
        PostgresRow owner;
        owner.append(text_cell("owned value", PostgresOid::TEXT));
        owner.append(text_cell("\\x00ff", PostgresOid::BYTEA));
        owner.append(text_cell("{1,NULL,0}", PostgresOid::INT4_ARRAY));
        owner.append(text_cell("1970-01-01T00:00:01Z", PostgresOid::TIMESTAMPTZ));
        text = owner[0].as<std::string>();
        defaulted_text = owner[0].value_or(std::string("fallback"));
        bytea = owner[1].as<std::vector<uint8_t> >();
        array = owner[2].as<PostgresArray>();
        defaulted_array = owner[2].value_or(PostgresArray());
        timestamp = owner[3].as<std::chrono::system_clock::time_point>();
    }
    assert(text == "owned value" && defaulted_text == text);
    assert((bytea == std::vector<uint8_t>{0, 255}));
    assert(array.element_oid == PostgresOid::INT4);
    assert(array.dimensions == std::vector<int32_t>(1, 3));
    assert(array.lower_bounds == std::vector<int32_t>(1, 1));
    assert(array.size() == 3 && defaulted_array.size() == 3);
    assert(array[0].as<int32_t>() == 1 && defaulted_array[0].as<int32_t>() == 1);
    assert(array[1].is_null() && array[1].value_or(int32_t(7)) == 7);
    assert(array[2].value_or(int32_t(7)) == 0);
    assert(timestamp.time_since_epoch() == std::chrono::seconds(1));

    PostgresArray fallback = null.value_or(array);
    array.elements.clear();
    assert(fallback.size() == 3 && fallback[0].as<int32_t>() == 1);
}

static void test_temporal_edges()
{
    struct tm result = {};
    int usec = 99;
    std::chrono::system_clock::time_point point;
    assert(text_cell("2024-02-29", PostgresOid::DATE).as_date(&result));
    assert(result.tm_year == 124 && result.tm_mon == 1 && result.tm_mday == 29);
    assert(result.tm_wday == 4 && result.tm_yday == 59);
    const char *bad_dates[] = {"2023-02-29", "1900-02-29", "2026-04-31", "2026-00-01",
                               "2026-01-00", "0000-01-01", "2026-06-20x", "infinity", "-infinity"};
    for (size_t i = 0; i < sizeof(bad_dates) / sizeof(*bad_dates); ++i)
        assert(!text_cell(bad_dates[i], PostgresOid::DATE).as_date(&result));
    assert(text_cell("2000-02-29", PostgresOid::DATE).as_date(&result));

    const char *equivalent[] = {"2026-09-25 14:30:00.123456+00",
        "2026-09-25 22:30:00.123456+08", "2026-09-25 22:30:00.123456+08:00",
        "2026-09-25T14:30:00.123456Z", "2026-09-25 09:30:00.123456-05",
        "2026-09-25 14:30:00.123456"};
    std::chrono::system_clock::time_point expected;
    assert(text_cell(equivalent[0], PostgresOid::TIMESTAMPTZ).try_get(expected));
    for (size_t i = 0; i < sizeof(equivalent) / sizeof(*equivalent); ++i) {
        PostgresCellView cell = text_cell(equivalent[i], PostgresOid::TIMESTAMPTZ);
        assert(cell.as_datetime(&result, &usec));
        assert(result.tm_year == 126 && result.tm_mon == 8 && result.tm_mday == 25);
        assert(result.tm_hour == 14 && result.tm_min == 30 && result.tm_sec == 0 && usec == 123456);
        assert(cell.try_get(point) && point == expected);
    }
    const char *previous_tz = getenv("TZ");
    const bool had_tz = previous_tz != nullptr;
    const std::string saved_tz = previous_tz ? previous_tz : "";
    const char *zones[] = {"UTC0", "EST5EDT", "JST-9"};
    for (size_t i = 0; i < sizeof(zones) / sizeof(*zones); ++i) {
        assert(setenv("TZ", zones[i], 1) == 0);
        tzset();
        assert(text_cell(equivalent[5], PostgresOid::TIMESTAMP).try_get(point) && point == expected);
        assert(text_cell(equivalent[2], PostgresOid::TIMESTAMPTZ).try_get(point) && point == expected);
    }
    if (had_tz) assert(setenv("TZ", saved_tz.c_str(), 1) == 0);
    else assert(unsetenv("TZ") == 0);
    tzset();
    assert(text_cell("1969-12-31T23:59:59Z", PostgresOid::TIMESTAMPTZ).try_get(point));
    assert(std::chrono::duration_cast<std::chrono::seconds>(point.time_since_epoch()).count() == -1);
    assert(text_cell("1969-12-31T23:59:59.999999Z", PostgresOid::TIMESTAMPTZ).try_get(point));
    assert(std::chrono::duration_cast<std::chrono::microseconds>(point.time_since_epoch()).count() == -1);
    assert(text_cell("1969-12-31 23:59:59+01", PostgresOid::TIMESTAMPTZ).as_datetime(&result));
    assert(result.tm_hour == 22 && result.tm_min == 59 && result.tm_sec == 59);

    const char *bad_timestamps[] = {"2026-02-30 12:00:00", "2026-06-20 12:00:00.",
        "2026-06-20 12:00:00.1234567", "2026-06-20 12:00:00.abc", "2026-06-20 12:00:00Zx",
        "2026-06-20 12:00:00+08:60", "2026-06-20 12:00:00+16", "2026-06-20 25:00:00",
        "2026-06-20 24:00:00.1", "2026-06-20 12:60:00", "infinity", "-infinity"};
    for (size_t i = 0; i < sizeof(bad_timestamps) / sizeof(*bad_timestamps); ++i) {
        PostgresCellView cell = text_cell(bad_timestamps[i], PostgresOid::TIMESTAMP);
        point = expected;
        result.tm_year = 42;
        usec = 77;
        assert(!cell.as_datetime(&result, &usec));
        assert(result.tm_year == 42 && usec == 77);
        assert(!cell.try_get(point) && point == expected);
    }
    assert(text_cell("-00:00:00.000001", PostgresOid::TIME).as_time(&result, &usec));
    assert(result.tm_hour == 23 && result.tm_min == 59 && result.tm_sec == 59 && usec == 999999);
    assert(text_cell("12:34:56.1", PostgresOid::TIME).as_time(&result, &usec) && usec == 100000);
    assert(!text_cell("12:34:56.1234567", PostgresOid::TIME).as_time(&result, &usec));
    assert(!text_cell("12:34:56x", PostgresOid::TIME).as_time(&result, &usec));

    unsigned char bytes[8];
    encode_integer(0, bytes, 4);
    PostgresCellView date(bytes, 4, PostgresOid::DATE, 1);
    assert(date.as_date(&result));
    assert(result.tm_year == 100 && result.tm_mon == 0 && result.tm_mday == 1);
    assert(date.try_get(point));
    assert(std::chrono::duration_cast<std::chrono::seconds>(point.time_since_epoch()).count() == 946684800);
    encode_integer(-1, bytes, 4);
    assert(date.as_date(&result) && result.tm_year == 99 && result.tm_mon == 11 && result.tm_mday == 31);
    encode_integer(INT32_MAX, bytes, 4);
    assert(!date.as_date(&result));
    encode_integer(INT32_MIN, bytes, 4);
    assert(!date.as_date(&result));

    PostgresCellView timestamp(bytes, 8, PostgresOid::TIMESTAMP, 1);
    encode_integer(0, bytes, 8);
    assert(timestamp.try_get(point));
    assert(std::chrono::duration_cast<std::chrono::microseconds>(point.time_since_epoch()).count() == 946684800000000LL);
    encode_integer(-1, bytes, 8);
    assert(timestamp.as_datetime(&result, &usec));
    assert(result.tm_year == 99 && result.tm_mon == 11 && result.tm_mday == 31);
    assert(result.tm_hour == 23 && result.tm_min == 59 && result.tm_sec == 59 && usec == 999999);
    assert(timestamp.try_get(point));
    assert(std::chrono::duration_cast<std::chrono::microseconds>(point.time_since_epoch()).count() == 946684799999999LL);
    encode_integer(-946684801000000LL, bytes, 8);
    assert(timestamp.try_get(point));
    assert(std::chrono::duration_cast<std::chrono::seconds>(point.time_since_epoch()).count() == -1);
    encode_integer(1790346600123456LL - 946684800000000LL, bytes, 8);
    assert(timestamp.try_get(point) && point == expected);
    encode_integer(-211813488000000001LL, bytes, 8);
    assert(!timestamp.as_datetime(&result) && !timestamp.try_get(point));
    encode_integer(9223371331200000000LL, bytes, 8);
    assert(!timestamp.as_datetime(&result) && !timestamp.try_get(point));
    encode_integer(INT64_MAX, bytes, 8);
    assert(!timestamp.as_datetime(&result) && !timestamp.try_get(point));
    encode_integer(INT64_MIN, bytes, 8);
    assert(!timestamp.as_datetime(&result) && !timestamp.try_get(point));
    encode_integer(-1, bytes, 8);
    assert(PostgresCellView(bytes, 8, PostgresOid::TIME, 1).as_time(&result, &usec));
    assert(result.tm_hour == 23 && result.tm_min == 59 && result.tm_sec == 59 && usec == 999999);
    encode_integer(86400000001LL, bytes, 8);
    assert(!PostgresCellView(bytes, 8, PostgresOid::TIME, 1).as_time(&result));
    assert(!PostgresCellView(bytes, 7, PostgresOid::TIMESTAMP, 1).as_datetime(&result));
    assert(!PostgresCellView(bytes, 8, PostgresOid::INT8, 1).as_datetime(&result));
    assert(!PostgresCellView(nullptr, 0, PostgresOid::DATE, 0).as_date(&result));
    assert(!text_cell("", PostgresOid::DATE).as_date(&result));
    assert(!text_cell("2026-06-20", PostgresOid::DATE).as_date(nullptr));
    point = expected;
    assert(!PostgresCellView(nullptr, 0, PostgresOid::TIMESTAMP, 0).try_get(point) && point == expected);
    assert(!text_cell("2026-06-20 12:00:00", PostgresOid::INT8).try_get(point) && point == expected);
    assert(text_cell("2026-06-20 12:00:00", PostgresOid::TEXT).as_datetime(&result));
    const char embedded_nul[] = "2026-06-20\0x";
    assert(!PostgresCellView(embedded_nul, sizeof(embedded_nul) - 1, PostgresOid::DATE, 0).as_date(&result));

    point = expected;
    const int64_t max_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::duration::max()).count();
    if (max_us < INT64_MAX - 946684800000000LL) {
        encode_integer(max_us + 1 - 946684800000000LL, bytes, 8);
        assert(!timestamp.try_get(point) && point == expected);
        encode_integer(max_us - 946684800000000LL, bytes, 8);
        assert(timestamp.try_get(point));
        assert(std::chrono::duration_cast<std::chrono::microseconds>(point.time_since_epoch()).count() == max_us);
    }
    const int64_t min_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::duration::min()).count();
    if (min_us > INT64_MIN + 946684800000001LL) {
        point = expected;
        encode_integer(min_us - 1 - 946684800000000LL, bytes, 8);
        assert(!timestamp.try_get(point) && point == expected);
        encode_integer(min_us - 946684800000000LL, bytes, 8);
        assert(timestamp.try_get(point));
        assert(std::chrono::duration_cast<std::chrono::microseconds>(point.time_since_epoch()).count() == min_us);
    }
}

int main(int argc, char *argv[])
{
    test_temporal_edges();
    test_value_conversions();
    if (argc != 2) return 1;

    WFFacilities::WaitGroup wait_group(1);
    WFPostgresConnection conn(1);
    if (conn.init(argv[1]) != 0) return 1;

    auto* task = conn.create_query_task(
        "SELECT DATE '2026-06-20', TIME '12:34:56.123456', TIMESTAMP '2026-06-20 12:34:56.123456';",
        [&wait_group, &conn](WFPostgresTask *task) {
            if (task->get_state() != WFT_STATE_SUCCESS || task->get_resp()->is_error()) {
                std::cerr << "Task failed\n";
                wait_group.done();
                return;
            }

            PostgresResultCursor cursor(*task->get_resp());
            std::vector<PostgresCellView> row;
            if (cursor.fetch_row(row) == PostgresFetch::Row && row.size() == 3) {
                struct tm t;
                int usec;

                // Date
                if (row[0].as_date(&t)) {
                    if (t.tm_year + 1900 != 2026 || t.tm_mon + 1 != 6 || t.tm_mday != 20) {
                        std::cerr << "Date mismatch: " << t.tm_year + 1900 << "-" << t.tm_mon + 1 << "-" << t.tm_mday << "\n";
                    } else {
                        success_count++;
                    }
                } else { std::cerr << "Date format failed\n"; }

                // Time
                if (row[1].as_time(&t, &usec)) {
                    if (t.tm_hour != 12 || t.tm_min != 34 || t.tm_sec != 56 || usec != 123456) {
                        std::cerr << "Time mismatch\n";
                    } else {
                        success_count++;
                    }
                } else { std::cerr << "Time format failed\n"; }

                // Timestamp
                if (row[2].as_datetime(&t, &usec)) {
                    if (t.tm_year + 1900 != 2026 || t.tm_mon + 1 != 6 || t.tm_mday != 20 ||
                        t.tm_hour != 12 || t.tm_min != 34 || t.tm_sec != 56 || usec != 123456) {
                        std::cerr << "Datetime mismatch\n";
                    } else {
                        success_count++;
                    }
                } else { std::cerr << "Datetime format failed\n"; }
            }
            
            // Test invalid strings
            auto* t2 = conn.create_query_task(
                "SELECT '2026-06-20x'::text, '12:34:56.1234567'::text, '2026-06-20 12:34:56.abc'::text;",
                [&wait_group](WFPostgresTask *task2) {
                    if (task2->get_state() == WFT_STATE_SUCCESS && !task2->get_resp()->is_error()) {
                        PostgresResultCursor cursor2(*task2->get_resp());
                        std::vector<PostgresCellView> row2;
                        if (cursor2.fetch_row(row2) == PostgresFetch::Row && row2.size() == 3) {
                            struct tm t2;
                            int usec2;
                            if (!row2[0].as_date(&t2)) success_count++;
                            else std::cerr << "Date invalid passed\n";

                            if (!row2[1].as_time(&t2, &usec2)) success_count++;
                            else std::cerr << "Time invalid passed\n";

                            if (!row2[2].as_datetime(&t2, &usec2)) success_count++;
                            else std::cerr << "Datetime invalid passed\n";
                        }
                    } else {
                        std::cerr << "Task2 failed\n";
                    }
                    wait_group.done();
                }
            );
            t2->start();
        }
    );

    task->start();
    wait_group.wait();
    conn.deinit();

    if (success_count == 6) {
        std::cout << "All types correct\n";
        return 0;
    }
    return 1;
}
