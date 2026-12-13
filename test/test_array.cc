#include "PostgresResult.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace wfpg::protocol;

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n"; \
    std::abort(); \
} } while (0)

namespace {

void word(std::string& bytes, int32_t value)
{
    uint32_t u = static_cast<uint32_t>(value);
    bytes.push_back(static_cast<char>(u >> 24));
    bytes.push_back(static_cast<char>(u >> 16));
    bytes.push_back(static_cast<char>(u >> 8));
    bytes.push_back(static_cast<char>(u));
}

void replace_word(std::string& bytes, size_t offset, int32_t value)
{
    std::string encoded;
    word(encoded, value);
    bytes.replace(offset, 4, encoded);
}

std::string header(int32_t dims, int32_t flags, int32_t oid)
{
    std::string bytes;
    word(bytes, dims);
    word(bytes, flags);
    word(bytes, oid);
    return bytes;
}

bool decode(const std::string& bytes, int32_t oid, int16_t format, PostgresArray& out)
{
    return PostgresCellView(bytes.c_str(), bytes.size(), oid, format).try_get(out);
}

void check_text(const PostgresCellView& cell, const std::string& expected)
{
    CHECK(!cell.is_null());
    CHECK(cell.length() == expected.size());
    CHECK(std::string(static_cast<const char *>(cell.data()), cell.length()) == expected);
}

PostgresArray sentinel()
{
    PostgresArray out;
    out.element_oid = PostgresOid::TEXT;
    out.dimensions.push_back(1);
    out.lower_bounds.push_back(-9);
    out.elements.append(PostgresCellView("sentinel", 8, PostgresOid::TEXT, 0));
    return out;
}

void unchanged(const PostgresArray& out)
{
    CHECK(out.element_oid == PostgresOid::TEXT);
    CHECK(out.dimensions == std::vector<int32_t>(1, 1));
    CHECK(out.lower_bounds == std::vector<int32_t>(1, -9));
    CHECK(out.size() == 1);
    check_text(out[0], "sentinel");
}

void reject(const std::string& bytes, int16_t format = 0,
            int32_t oid = PostgresOid::INT4_ARRAY)
{
    PostgresArray out = sentinel();
    CHECK(!decode(bytes, oid, format, out));
    unchanged(out);
}

void text_arrays()
{
    PostgresArray out;
    CHECK(decode(" \t[-2:-1][4:5] = {{1,2},{3,4}}\n", PostgresOid::INT4_ARRAY, 0, out));
    CHECK(out.element_oid == PostgresOid::INT4);
    CHECK(out.dimensions == (std::vector<int32_t>{2, 2}));
    CHECK(out.lower_bounds == (std::vector<int32_t>{-2, 4}));
    CHECK(out.size() == 4);
    for (size_t i = 0; i < out.size(); ++i) {
        CHECK(out[i].type_oid() == PostgresOid::INT4);
        CHECK(out[i].format() == 0);
        check_text(out[i], std::to_string(i + 1));
    }
    CHECK(decode("{NULL,\"\",\"NULL\",nUlL,N\\ULL,\"a\\\"b\\\\c\",a\\,b, a b ,\\ }",
                 PostgresOid::TEXT_ARRAY, 0, out));
    CHECK(out.size() == 9);
    CHECK(out[0].is_null());
    check_text(out[1], "");
    check_text(out[2], "NULL");
    CHECK(out[3].is_null());
    check_text(out[4], "NULL");
    check_text(out[5], "a\"b\\c");
    check_text(out[6], "a,b");
    check_text(out[7], "a b");
    check_text(out[8], " ");

    CHECK(decode("{}", PostgresOid::TEXT_ARRAY, 0, out));
    CHECK(out.size() == 0);
    CHECK(out.dimensions.empty());
    CHECK(out.lower_bounds.empty());
    CHECK(out.element_oid == PostgresOid::TEXT);
    CHECK(decode("{\"{}\",a\\}b,a\\{b}", PostgresOid::TEXT_ARRAY, 0, out));
    check_text(out[0], "{}");
    check_text(out[1], "a}b");
    check_text(out[2], "a{b");

    CHECK(decode("[-2147483648:-2147483648]={1}", PostgresOid::INT4_ARRAY, 0, out));
    CHECK(out.lower_bounds[0] == INT32_MIN);
    CHECK(decode("[2147483647:2147483647]={1}", PostgresOid::INT4_ARRAY, 0, out));
    CHECK(out.lower_bounds[0] == INT32_MAX);
    CHECK(decode("{{{{{{1}}}}}}", PostgresOid::INT4_ARRAY, 0, out));
    CHECK(out.dimensions == std::vector<int32_t>(6, 1));
    CHECK(out.lower_bounds == std::vector<int32_t>(6, 1));
    std::string source = "{\"owned\\\\value\",\"\",NULL}";
    CHECK(decode(source, PostgresOid::TEXT_ARRAY, 0, out));
    source.assign(source.size(), '!');
    PostgresArray copy = out;
    out = PostgresArray();
    check_text(copy[0], "owned\\value");
    check_text(copy[1], "");
    CHECK(copy[2].is_null());
}

void bad_text_arrays()
{
    const char *bad[] = {
        "", "NULL", "{", "}", "{1", "{1,}", "{,1}", "{1,,2}",
        "{ }junk", "{1}junk", "{1}{2}", "{{1,2},{3}}", "{{1},2}",
        "{1,{2}}", "{{}, {}}", "{{1},{}}", "{{1},{{2}}}",
        "{\"unterminated}", "{\"a\"b}", "{a\"b}", "{a\\", "{\"a\\",
        "{a{b}", "{   ,1}", "{{{{{{{1}}}}}}}",
        "[1:2]={1}", "[1:1][1:1]={1}", "[1:1]{{1}}", "[1:0]={}",
        "[2:1]={}", "[1:1]= {{1}}", "[:1]={1}", "[1:]={1}",
        "[--1:1]={1}", "[2147483648:2147483648]={1}",
        "[-2147483649:-2147483649]={1}", "[-2147483648:2147483647]={1}",
        "[1:2147483647][1:2147483647]={{1}}",
        "[1:1][1:1][1:1][1:1][1:1][1:1][1:1]={{{{{{{1}}}}}}}",
        "[1:1]= {1} trailing"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        reject(bad[i]);
    reject(std::string("{a\0b}", 5));
    reject(std::string("{\"a\0b\"}", 7));
    reject(std::string("{a} \0", 6));
}

std::string binary_example()
{
    std::string bytes = header(2, 1, PostgresOid::TEXT);
    word(bytes, 2); word(bytes, -3);
    word(bytes, 2); word(bytes, 8);
    word(bytes, 1); bytes += 'a';
    word(bytes, -1);
    word(bytes, 0);
    word(bytes, 3); bytes.append("x\0y", 3);
    return bytes;
}

void binary_arrays()
{
    std::string bytes = binary_example();
    PostgresArray out;
    CHECK(decode(bytes, PostgresOid::TEXT_ARRAY, 1, out));
    CHECK(out.element_oid == PostgresOid::TEXT);
    CHECK(out.dimensions == (std::vector<int32_t>{2, 2}));
    CHECK(out.lower_bounds == (std::vector<int32_t>{-3, 8}));
    CHECK(out.size() == 4);
    check_text(out[0], "a");
    CHECK(out[1].is_null());
    check_text(out[2], "");
    check_text(out[3], std::string("x\0y", 3));
    for (size_t i = 0; i < out.size(); ++i) {
        CHECK(out[i].type_oid() == PostgresOid::TEXT);
        CHECK(out[i].format() == 1);
    }
    bytes.assign(bytes.size(), '!');
    check_text(out[0], "a");
    check_text(out[3], std::string("x\0y", 3));
    PostgresArray copied = out;
    out = PostgresArray();
    check_text(copied[0], "a");
    PostgresArray moved = std::move(copied);
    CHECK(moved[1].is_null());
    check_text(moved[2], "");
    check_text(moved[3], std::string("x\0y", 3));

    CHECK(decode(header(0, 0, PostgresOid::INT4), PostgresOid::INT4_ARRAY, 1, out));
    CHECK(out.size() == 0);
    CHECK(out.dimensions.empty());
    CHECK(out.lower_bounds.empty());
    bytes = header(6, 0, PostgresOid::INT4);
    for (size_t i = 0; i < 6; ++i) { word(bytes, 1); word(bytes, 1); }
    word(bytes, 4); word(bytes, 42);
    CHECK(decode(bytes, PostgresOid::INT4_ARRAY, 1, out));
    CHECK(out.dimensions == std::vector<int32_t>(6, 1));
    CHECK(out.size() == 1);
    check_text(out[0], std::string("\0\0\0*", 4));
}

void bad_binary_arrays()
{
    std::string good = binary_example();
    for (size_t size = 0; size < good.size(); ++size)
        reject(good.substr(0, size), 1, PostgresOid::TEXT_ARRAY);
    reject(good + "!", 1, PostgresOid::TEXT_ARRAY);
    const int32_t dims[] = {-1, 7, INT32_MAX};
    for (size_t i = 0; i < sizeof(dims) / sizeof(dims[0]); ++i) {
        std::string bytes = good;
        replace_word(bytes, 0, dims[i]);
        reject(bytes, 1, PostgresOid::TEXT_ARRAY);
    }
    const size_t offsets[] = {4, 8, 12, 28};
    const int32_t values[] = {2, PostgresOid::INT4, -1, -2};
    for (size_t i = 0; i < 4; ++i) {
        std::string bytes = good;
        replace_word(bytes, offsets[i], values[i]);
        reject(bytes, 1, PostgresOid::TEXT_ARRAY);
    }
    std::string bytes = good;
    replace_word(bytes, 4, 0);
    reject(bytes, 1, PostgresOid::TEXT_ARRAY);
    bytes = good;
    replace_word(bytes, 28, INT32_MAX);
    reject(bytes, 1, PostgresOid::TEXT_ARRAY);
    bytes = good;
    replace_word(bytes, 16, INT32_MAX);
    reject(bytes, 1, PostgresOid::TEXT_ARRAY);
    bytes = header(2, 0, PostgresOid::INT4);
    word(bytes, INT32_MAX); word(bytes, 1);
    word(bytes, INT32_MAX); word(bytes, 1);
    reject(bytes, 1);
    bytes = header(1, 0, PostgresOid::INT4);
    word(bytes, INT32_MAX); word(bytes, 1);
    reject(bytes, 1);
    reject(header(0, 0, PostgresOid::INT4) + "junk", 1);
    reject(header(0, -1, PostgresOid::INT4), 1);
    bytes = header(1, 0, PostgresOid::INT4);
    word(bytes, 2); word(bytes, INT32_MAX);
    word(bytes, 0); word(bytes, 0);
    reject(bytes, 1);
}

std::string binary_element(int32_t oid, const std::string& payload)
{
    std::string bytes = header(1, 0, oid);
    word(bytes, 1);
    word(bytes, 1);
    word(bytes, static_cast<int32_t>(payload.size()));
    bytes += payload;
    return bytes;
}

template<class T>
void check_scalar_array(int32_t array_oid, int32_t element_oid,
                        const char *text, const std::string& binary, const T& expected)
{
    PostgresArray out;
    CHECK(decode(text, array_oid, 0, out));
    CHECK(out.element_oid == element_oid);
    CHECK(out.size() == 1 && out[0].type_oid() == element_oid && out[0].format() == 0);
    CHECK(out[0].as<T>() == expected);
    CHECK(decode(binary_element(element_oid, binary), array_oid, 1, out));
    CHECK(out.element_oid == element_oid);
    CHECK(out.size() == 1 && out[0].type_oid() == element_oid && out[0].format() == 1);
    CHECK(out[0].as<T>() == expected);
}

void added_scalar_mappings()
{
    check_scalar_array(PostgresOid::CHAR_ARRAY, PostgresOid::CHAR, "{a}", "a", std::string("a"));
    check_scalar_array(PostgresOid::NAME_ARRAY, PostgresOid::NAME,
                       "{\"a,b\"}", "a,b", std::string("a,b"));
    check_scalar_array(PostgresOid::BPCHAR_ARRAY, PostgresOid::BPCHAR,
                       "{\"a  \"}", "a  ", std::string("a  "));
    check_scalar_array(PostgresOid::JSON_ARRAY, PostgresOid::JSON,
                       R"({"{\"x\":[1,2]}"})", R"({"x":[1,2]})", std::string(R"({"x":[1,2]})"));
    check_scalar_array(PostgresOid::OID_ARRAY, PostgresOid::OID,
                       "{4294967295}", std::string(4, '\xff'), uint32_t(UINT32_MAX));
    check_scalar_array(PostgresOid::DATE_ARRAY, PostgresOid::DATE,
                       "{1999-12-31}", std::string(4, '\xff'), std::string("1999-12-31"));
    const std::string one_microsecond("\0\0\0\0\0\0\0\1", 8);
    check_scalar_array(PostgresOid::TIME_ARRAY, PostgresOid::TIME,
                       "{00:00:00.000001}", one_microsecond, std::string("00:00:00.000001"));
    check_scalar_array(PostgresOid::TIMESTAMP_ARRAY, PostgresOid::TIMESTAMP,
                       "{\"2000-01-01 00:00:00.000001\"}", one_microsecond,
                       std::string("2000-01-01 00:00:00.000001"));
    check_scalar_array(PostgresOid::TIMESTAMPTZ_ARRAY, PostgresOid::TIMESTAMPTZ,
                       "{\"2000-01-01 00:00:00.000001+00\"}", one_microsecond,
                       std::string("2000-01-01 00:00:00.000001+00"));
    // Two base-10000 digits, weight zero and display scale four.
    const std::string numeric("\0\2\0\0\0\0\0\4\0\14\15\110", 12);
    check_scalar_array(PostgresOid::NUMERIC_ARRAY, PostgresOid::NUMERIC,
                       "{12.3400}", numeric, std::string("12.3400"));

    reject(binary_element(PostgresOid::TIMESTAMP, one_microsecond), 1, PostgresOid::TIMESTAMPTZ_ARRAY);
    std::string truncated = binary_element(PostgresOid::NUMERIC, numeric);
    truncated.pop_back();
    reject(truncated, 1, PostgresOid::NUMERIC_ARRAY);
    reject("{{12.3400},{1,2}}", 0, PostgresOid::NUMERIC_ARRAY);
}

void supported_types_and_null()
{
    const int32_t arrays[] = {
        PostgresOid::BOOL_ARRAY, PostgresOid::BYTEA_ARRAY, PostgresOid::INT2_ARRAY,
        PostgresOid::INT4_ARRAY, PostgresOid::TEXT_ARRAY, PostgresOid::VARCHAR_ARRAY,
        PostgresOid::INT8_ARRAY, PostgresOid::FLOAT4_ARRAY, PostgresOid::FLOAT8_ARRAY,
        PostgresOid::UUID_ARRAY, PostgresOid::JSONB_ARRAY
    };
    const int32_t elements[] = {
        PostgresOid::BOOL, PostgresOid::BYTEA, PostgresOid::INT2, PostgresOid::INT4,
        PostgresOid::TEXT, PostgresOid::VARCHAR, PostgresOid::INT8, PostgresOid::FLOAT4,
        PostgresOid::FLOAT8, PostgresOid::UUID, PostgresOid::JSONB
    };
    for (size_t i = 0; i < sizeof(arrays) / sizeof(arrays[0]); ++i) {
        PostgresArray out;
        CHECK(decode("{NULL}", arrays[i], 0, out));
        CHECK(out.element_oid == elements[i]);
        CHECK(out.size() == 1 && out[0].is_null());
        CHECK(out[0].type_oid() == elements[i]);
        std::string bytes = header(1, 1, elements[i]);
        word(bytes, 1); word(bytes, 0); word(bytes, -1);
        CHECK(decode(bytes, arrays[i], 1, out));
        CHECK(out.element_oid == elements[i]);
        CHECK(out.lower_bounds[0] == 0);
        CHECK(out.size() == 1 && out[0].is_null());
    }
    PostgresArray out = sentinel();
    CHECK(!PostgresCellView(nullptr, 0, PostgresOid::INT4_ARRAY, 0).try_get(out));
    unchanged(out);
    reject("{}", 2);
    reject("{}", -1);
    reject("{}", 0, PostgresOid::INT4);
    reject("{}", 0, 0);
    reject(header(0, 0, 12345), 1, 12346);
}

} // namespace

int main()
{
    text_arrays();
    bad_text_arrays();
    binary_arrays();
    bad_binary_arrays();
    supported_types_and_null();
    added_scalar_mappings();
    std::cout << "Array tests passed\n";
    return 0;
}
