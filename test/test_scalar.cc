#ifdef NDEBUG
#undef NDEBUG
#endif
#include "PostgresResult.h"
#include "PostgresValue.h"
#include <cassert>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

using namespace wfpg;
using namespace wfpg::protocol;

static PostgresCellView text_cell(const std::string& text, int32_t oid = PostgresOid::TEXT)
{
    return PostgresCellView(text.data(), text.size(), oid, 0);
}

static void test_integer_conversions()
{
    int16_t small = 17;
    assert(text_cell("-32768", PostgresOid::INT2).try_get(small) && small == -32768);
    small = 91;
    assert(!text_cell("32768", PostgresOid::INT2).try_get(small) && small == 91);
    assert(!text_cell("12x", PostgresOid::INT4).try_get(small) && small == 91);
    assert(!text_cell("", PostgresOid::INT2).try_get(small) && small == 91);
    assert(text_cell("+12", PostgresOid::INT4).try_get(small) && small == 12);

    int32_t integer = -1;
    assert(text_cell("2147483647", PostgresOid::INT4).try_get(integer) && integer == INT32_MAX);
    integer = 42;
    assert(!text_cell("2147483648", PostgresOid::INT8).try_get(integer) && integer == 42);
    assert(!text_cell("-2147483649", PostgresOid::INT8).try_get(integer) && integer == 42);

    int64_t wide = 0;
    assert(text_cell("-9223372036854775808", PostgresOid::INT8).try_get(wide) && wide == INT64_MIN);
    assert(text_cell("9223372036854775807", PostgresOid::INT8).try_get(wide) && wide == INT64_MAX);
    wide = 123;
    assert(!text_cell("9223372036854775808", PostgresOid::INT8).try_get(wide) && wide == 123);
    assert(!text_cell("-9223372036854775809", PostgresOid::INT8).try_get(wide) && wide == 123);

    const unsigned char int2[] = {0x80, 0x00};
    const unsigned char int4[] = {0xff, 0xff, 0xff, 0xff};
    const unsigned char malformed[] = {0, 1, 2};
    assert(PostgresCellView(int2, sizeof(int2), PostgresOid::INT2, 1).try_get(small) && small == INT16_MIN);
    assert(PostgresCellView(int4, sizeof(int4), PostgresOid::INT4, 1).try_get(wide) && wide == -1);
    wide = 7;
    assert(!PostgresCellView(malformed, sizeof(malformed), PostgresOid::INT4, 1).try_get(wide) && wide == 7);

    int32_t null_value = 29;
    assert(!PostgresCellView(nullptr, 0, PostgresOid::INT4, 0).try_get(null_value));
    assert(null_value == 29);
}

static void test_unsigned_conversions()
{
    uint16_t small = 17;
    assert(text_cell("+65535", PostgresOid::INT4).try_get(small) && small == UINT16_MAX);
    assert(!text_cell("65536", PostgresOid::INT4).try_get(small) && small == UINT16_MAX);
    uint32_t integer = 23;
    assert(text_cell("4294967295", PostgresOid::OID).try_get(integer) && integer == UINT32_MAX);
    assert(!text_cell("4294967296", PostgresOid::INT8).try_get(integer) && integer == UINT32_MAX);
    uint64_t wide = 29;
    assert(text_cell("18446744073709551615.000", PostgresOid::NUMERIC).try_get(wide) && wide == UINT64_MAX);
    const char *invalid[] = {"18446744073709551616", "1.0001", "-1", "-0", "+", "", "12x", " 1"};
    for (const char *text : invalid)
        assert(!text_cell(text, PostgresOid::NUMERIC).try_get(wide) && wide == UINT64_MAX);
    assert(!text_cell("1.0", PostgresOid::TEXT).try_get(wide) && wide == UINT64_MAX);
    assert(!PostgresCellView(nullptr, 0, PostgresOid::NUMERIC, 0).try_get(wide) && wide == UINT64_MAX);

    const unsigned char int2[] = {0x7f, 0xff};
    const unsigned char high_bits[] = {0xff, 0xff, 0xff, 0xff};
    assert(PostgresCellView(int2, sizeof(int2), PostgresOid::INT2, 1).try_get(small) && small == INT16_MAX);
    const PostgresCellView oid(high_bits, sizeof(high_bits), PostgresOid::OID, 1);
    assert(oid.try_get(wide) && wide == UINT32_MAX);
    assert(oid.try_get(integer) && integer == UINT32_MAX);
    assert(!oid.try_get(small) && small == INT16_MAX);
    assert(!PostgresCellView(high_bits, sizeof(high_bits), PostgresOid::INT4, 1).try_get(wide) && wide == UINT32_MAX);
    assert(!PostgresCellView(high_bits, 3, PostgresOid::OID, 1).try_get(wide) && wide == UINT32_MAX);
    assert(!PostgresCellView(high_bits, sizeof(high_bits), PostgresOid::TEXT, 1).try_get(wide) && wide == UINT32_MAX);
}

static std::string numeric_wire(std::initializer_list<uint16_t> words)
{
    std::string data;
    for (uint16_t word : words) {
        data.push_back(static_cast<char>(word >> 8));
        data.push_back(static_cast<char>(word & 0xff));
    }
    return data;
}

static PostgresCellView binary_numeric_cell(const std::string& data)
{
    return PostgresCellView(data.data(), data.size(), PostgresOid::NUMERIC, 1);
}

static void test_binary_numeric()
{
    const struct {
        std::string data;
        std::string text;
        int64_t integer; // Negative if unsigned conversion must fail.
    } values[] = {
        {numeric_wire({0, 0, 0, 0}), "0", 0},
        {numeric_wire({0, 0, 0, 5}), "0.00000", 0},
        {numeric_wire({2, 1, 0x4000, 3, 0, 0}), "0.000", -1},
        {numeric_wire({4, 1, 0, 5, 0, 7, 910, 0}), "7.09100", -1},
        {numeric_wire({3, 1, 0x4000, 3, 12, 3, 4560}), "-120003.456", -1},
        {numeric_wire({1, 2, 0, 2, 42}), "4200000000.00", 4200000000},
        {numeric_wire({1, 0xfffe, 0, 7, 1230}), "0.0000123", -1},
        {numeric_wire({1, 0xf000, 0, 0x3fff, 10}), "0." + std::string(16382, '0') + "1", -1},
        {numeric_wire({0, 0, 0xc000, 0}), "NaN", -1},
        {numeric_wire({0, 0, 0xd000, 0}), "Infinity", -1},
        {numeric_wire({0, 0, 0xf000, 0}), "-Infinity", -1}
    };
    std::string text;
    for (const auto& value : values) {
        const PostgresCellView cell = binary_numeric_cell(value.data);
        assert(cell.try_get(text) && text == value.text);
        uint64_t integer = 29;
        if (value.integer < 0)
            assert(!cell.try_get(integer) && integer == 29);
        else
            assert(cell.try_get(integer) && integer == static_cast<uint64_t>(value.integer));
    }

    uint64_t wide = 0;
    const std::string largest = numeric_wire({5, 4, 0, 6, 1844, 6744, 737, 955, 1615});
    assert(binary_numeric_cell(largest).try_get(text) && text == "18446744073709551615.000000");
    assert(binary_numeric_cell(largest).try_get(wide) && wide == UINT64_MAX);
    assert(text_cell(text, PostgresOid::NUMERIC).try_get(wide) && wide == UINT64_MAX);
    uint16_t small = 0;
    assert(binary_numeric_cell(numeric_wire({2, 1, 0, 3, 6, 5535})).try_get(small) && small == UINT16_MAX);
    assert(!binary_numeric_cell(numeric_wire({2, 1, 0, 0, 6, 5536})).try_get(small) && small == UINT16_MAX);
    assert(binary_numeric_cell(numeric_wire({1, 2, 0, 0, 1})).try_get(wide) && wide == 100000000);
    assert(binary_numeric_cell(numeric_wire({2, 0, 0, 4, 25, 0})).try_get(wide) && wide == 25);

    wide = 29;
    assert(!binary_numeric_cell(numeric_wire({5, 4, 0, 0, 1844, 6744, 737, 955, 1616})).try_get(wide) && wide == 29);

    const std::string malformed[] = {
        numeric_wire({0, 0, 0, 0}).substr(0, 7),
        numeric_wire({1, 0, 0, 0}),
        numeric_wire({0, 0, 0, 0, 1}),
        numeric_wire({1, 0, 0, 0, 1}).substr(0, 9),
        numeric_wire({0, 0, 0x8000, 0}),
        numeric_wire({1, 0, 0xc000, 0, 1}),
        numeric_wire({0, 0, 0, 0x4000}),
        numeric_wire({1, 0, 0, 0, 10000}),
        numeric_wire({1, 0, 0, 0, 0xffff}),
        numeric_wire({1, 0xffff, 0, 3, 1234}),
        numeric_wire({2, 0, 0, 0, 1, 1})
    };
    text = "unchanged";
    for (const auto& data : malformed) {
        const PostgresCellView cell = binary_numeric_cell(data);
        assert(!cell.try_get(text) && text == "unchanged");
        assert(!cell.try_get(wide) && wide == 29);
    }
}

static void test_boolean_and_real_conversions()
{
    bool boolean = false;
    assert(text_cell("TRUE", PostgresOid::BOOL).try_get(boolean) && boolean);
    assert(text_cell("0", PostgresOid::BOOL).try_get(boolean) && !boolean);
    boolean = true;
    assert(!text_cell("yes", PostgresOid::BOOL).try_get(boolean) && boolean);
    const unsigned char true_byte[] = {1};
    const unsigned char bad_bool[] = {2};
    assert(PostgresCellView(true_byte, 1, PostgresOid::BOOL, 1).try_get(boolean) && boolean);
    boolean = false;
    assert(!PostgresCellView(bad_bool, 1, PostgresOid::BOOL, 1).try_get(boolean) && !boolean);

    double real = 0;
    assert(text_cell("1.2345678901234567", PostgresOid::FLOAT8).try_get(real));
    assert(real == 1.2345678901234567);
    real = 23;
    assert(!text_cell("1.2tail", PostgresOid::FLOAT8).try_get(real) && real == 23);
    assert(!text_cell("1e9999", PostgresOid::FLOAT8).try_get(real) && real == 23);
    assert(text_cell("NaN", PostgresOid::FLOAT8).try_get(real) && std::isnan(real));
    assert(text_cell("-Infinity", PostgresOid::FLOAT8).try_get(real) && std::isinf(real) && real < 0);

    const unsigned char float4[] = {0x3f, 0x80, 0x00, 0x00};
    float single = 0;
    assert(PostgresCellView(float4, sizeof(float4), PostgresOid::FLOAT4, 1).try_get(single));
    assert(single == 1.0f);
    single = 12;
    assert(text_cell("3.5", PostgresOid::FLOAT4).try_get(single) && single == 3.5f);
    single = 12;
    assert(!text_cell("3.5x", PostgresOid::FLOAT4).try_get(single) && single == 12);
    assert(text_cell("1.40129846e-45", PostgresOid::FLOAT4).try_get(single) && single > 0);
}

static void test_strings_and_bytea()
{
    std::string string_value("old");
    assert(text_cell("", PostgresOid::TEXT).try_get(string_value) && string_value.empty());
    assert(!PostgresCellView(nullptr, 0, PostgresOid::TEXT, 0).try_get(string_value));
    assert(string_value.empty());

    const unsigned char uuid[] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                  0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    assert(PostgresCellView(uuid, sizeof(uuid), PostgresOid::UUID, 1).try_get(string_value));
    assert(string_value == "00112233-4455-6677-8899-aabbccddeeff");
    string_value = "preserved";
    assert(!PostgresCellView(uuid, 15, PostgresOid::UUID, 1).try_get(string_value));
    assert(string_value == "preserved");

    const unsigned char jsonb[] = {1, '{', '}'};
    assert(PostgresCellView(jsonb, sizeof(jsonb), PostgresOid::JSONB, 1).try_get(string_value));
    assert(string_value == "{}");
    string_value = "preserved";
    const unsigned char bad_jsonb[] = {2, '{', '}'};
    assert(!PostgresCellView(bad_jsonb, sizeof(bad_jsonb), PostgresOid::JSONB, 1).try_get(string_value));
    assert(string_value == "preserved");

    std::vector<uint8_t> bytes(1, 99);
    assert(text_cell("\\x00ff7A", PostgresOid::BYTEA).try_get(bytes));
    assert(bytes.size() == 3 && bytes[0] == 0 && bytes[1] == 255 && bytes[2] == 'z');
    assert(text_cell("a\\\\b\\001\\377", PostgresOid::BYTEA).try_get(bytes));
    assert(bytes.size() == 5 && bytes[0] == 'a' && bytes[1] == '\\' && bytes[2] == 'b' &&
           bytes[3] == 1 && bytes[4] == 255);
    const unsigned char binary[] = {0, 1, 255};
    assert(PostgresCellView(binary, sizeof(binary), PostgresOid::BYTEA, 1).try_get(bytes));
    assert(bytes.size() == 3 && bytes[0] == 0 && bytes[1] == 1 && bytes[2] == 255);
    bytes.assign(1, 42);
    assert(!text_cell("\\x0xz", PostgresOid::BYTEA).try_get(bytes) && bytes.size() == 1 && bytes[0] == 42);
    assert(!text_cell("\\x0", PostgresOid::BYTEA).try_get(bytes) && bytes[0] == 42);
    assert(!text_cell("\\12", PostgresOid::BYTEA).try_get(bytes) && bytes[0] == 42);
    assert(text_cell("\\x", PostgresOid::BYTEA).try_get(bytes) && bytes.empty());
}

static PostgresCellView parameter_cell(const PostgresParameter& parameter)
{
    return PostgresCellView(parameter.is_null ? nullptr : parameter.data.data(),
                            parameter.data.size(), parameter.type_oid, parameter.format);
}

template <typename T>
static void assert_binary_binding(T value, int32_t oid, size_t size)
{
    const PostgresParameter parameter = PostgresValue(value).to_parameter();
    assert(!parameter.is_null && parameter.format == 1 && parameter.type_oid == oid);
    assert(parameter.data.size() == size);
    T decoded{};
    assert(parameter_cell(parameter).try_get(decoded));
    assert(decoded == value);
}

static void test_value_binding()
{
    assert_binary_binding(int16_t(INT16_MIN), PostgresOid::INT2, 2);
    assert_binary_binding(int16_t(INT16_MAX), PostgresOid::INT2, 2);
    assert_binary_binding(int32_t(INT32_MIN), PostgresOid::INT4, 4);
    assert_binary_binding(int32_t(INT32_MAX), PostgresOid::INT4, 4);
    assert_binary_binding(int64_t(INT64_MIN), PostgresOid::INT8, 8);
    assert_binary_binding(int64_t(INT64_MAX), PostgresOid::INT8, 8);
    assert_binary_binding(false, PostgresOid::BOOL, 1);
    assert_binary_binding(true, PostgresOid::BOOL, 1);
    const PostgresParameter unsigned_values[] = {
        PostgresValue(uint16_t(UINT16_MAX)).to_parameter(),
        PostgresValue(uint32_t(UINT32_MAX)).to_parameter(),
        PostgresValue(uint64_t(UINT64_MAX)).to_parameter()
    };
    int32_t promoted_small = 0;
    int64_t promoted_wide = 0;
    assert(unsigned_values[0].format == 1 && unsigned_values[0].type_oid == PostgresOid::INT4);
    assert(unsigned_values[0].data.size() == 4);
    assert(parameter_cell(unsigned_values[0]).try_get(promoted_small) && promoted_small == UINT16_MAX);
    assert(unsigned_values[1].format == 1 && unsigned_values[1].type_oid == PostgresOid::INT8);
    assert(unsigned_values[1].data.size() == 8);
    assert(parameter_cell(unsigned_values[1]).try_get(promoted_wide) && promoted_wide == UINT32_MAX);
    assert(unsigned_values[2].format == 0 && unsigned_values[2].type_oid == PostgresOid::NUMERIC);
    std::string numeric;
    assert(parameter_cell(unsigned_values[2]).try_get(numeric) && numeric == "18446744073709551615");
    uint16_t decoded_small = 0;
    uint32_t decoded_integer = 0;
    uint64_t decoded_wide = 0;
    assert(parameter_cell(unsigned_values[0]).try_get(decoded_small) && decoded_small == UINT16_MAX);
    assert(parameter_cell(unsigned_values[1]).try_get(decoded_integer) && decoded_integer == UINT32_MAX);
    assert(parameter_cell(unsigned_values[2]).try_get(decoded_wide) && decoded_wide == UINT64_MAX);

    const float f = std::numeric_limits<float>::min();
    const double d = 1.0000000000000002;
    assert_binary_binding(f, PostgresOid::FLOAT4, 4);
    assert_binary_binding(d, PostgresOid::FLOAT8, 8);
    assert_binary_binding(std::numeric_limits<float>::denorm_min(), PostgresOid::FLOAT4, 4);
    assert_binary_binding(std::numeric_limits<double>::denorm_min(), PostgresOid::FLOAT8, 8);
    assert_binary_binding(std::numeric_limits<float>::max(), PostgresOid::FLOAT4, 4);
    assert_binary_binding(std::numeric_limits<double>::max(), PostgresOid::FLOAT8, 8);
    assert_binary_binding(std::numeric_limits<double>::infinity(), PostgresOid::FLOAT8, 8);
    assert_binary_binding(-std::numeric_limits<float>::infinity(), PostgresOid::FLOAT4, 4);
    const auto nan = PostgresValue(std::numeric_limits<double>::quiet_NaN()).to_parameter();
    double decoded = 0;
    assert(parameter_cell(nan).try_get(decoded) && std::isnan(decoded));
    const auto negative_zero = PostgresValue(-0.0).to_parameter();
    assert(parameter_cell(negative_zero).try_get(decoded) && decoded == 0 && std::signbit(decoded));

    const std::vector<uint8_t> bytes = {0, 0xff, '\\', 'x', 0};
    const auto bytea = PostgresValue(bytes).to_parameter();
    std::vector<uint8_t> decoded_bytes;
    assert(bytea.format == 1 && bytea.type_oid == PostgresOid::BYTEA);
    assert(parameter_cell(bytea).try_get(decoded_bytes) && decoded_bytes == bytes);
    const auto raw_bytea = PostgresValue::bytea(bytes.data(), bytes.size()).to_parameter();
    assert(parameter_cell(raw_bytea).try_get(decoded_bytes) && decoded_bytes == bytes);
    const auto empty_bytea = PostgresValue(std::vector<uint8_t>()).to_parameter();
    assert(!empty_bytea.is_null && empty_bytea.format == 1);
    assert(parameter_cell(empty_bytea).try_get(decoded_bytes) && decoded_bytes.empty());
    const auto null_bytea = PostgresValue::bytea(nullptr, 0).to_parameter();
    assert(null_bytea.is_null && null_bytea.type_oid == PostgresOid::BYTEA);
    decoded_bytes.assign(1, 42);
    assert(!parameter_cell(null_bytea).try_get(decoded_bytes) && decoded_bytes[0] == 42);

    // Reject wrong lengths and OIDs without replacing the caller's output.
    const auto integer = PostgresValue(int32_t(42)).to_parameter();
    int32_t sentinel = 19;
    assert(!PostgresCellView(integer.data.data(), 3, PostgresOid::INT4, 1).try_get(sentinel));
    assert(sentinel == 19);
    assert(!PostgresCellView(integer.data.data(), 4, PostgresOid::TEXT, 1).try_get(sentinel));
    assert(sentinel == 19);
    decoded = 23;
    assert(!PostgresCellView(negative_zero.data.data(), 7, PostgresOid::FLOAT8, 1).try_get(decoded));
    assert(decoded == 23);
    bool boolean = false;
    assert(!PostgresCellView(integer.data.data(), 4, PostgresOid::BOOL, 1).try_get(boolean) && !boolean);

    std::vector<double> values;
    values.push_back(d);
    values.push_back(std::numeric_limits<double>::denorm_min());
    values.push_back(-0.0);
    PostgresValue array_value(values);
    assert(array_value.type_oid() == PostgresOid::FLOAT8_ARRAY);
    assert(array_value.data().find("1.0000000000000002") != std::string::npos);
    assert(array_value.data().find("4.9406564584124654e-324") != std::string::npos);

    std::chrono::system_clock::time_point before_epoch(std::chrono::microseconds(-1));
    PostgresValue timestamp(before_epoch);
    assert(timestamp.data() == "1969-12-31 23:59:59.999999+00");
}

int main()
{
    test_integer_conversions();
    test_unsigned_conversions();
    test_binary_numeric();
    test_boolean_and_real_conversions();
    test_strings_and_bytea();
    test_value_binding();
    return 0;
}
