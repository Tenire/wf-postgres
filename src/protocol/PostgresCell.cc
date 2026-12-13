#include "PostgresResult.h"
#include "PostgresFormat.h"
#include "PostgresWireUtil.h"
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <locale.h>

namespace wfpg {
namespace protocol {
namespace {

uint64_t read_unsigned(const void *data, size_t length)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i)
        value = (value << 8) | p[i];
    return value;
}

bool append_digit(uint64_t& value, unsigned base, unsigned digit, uint64_t limit)
{
    if (value > limit / base || (value == limit / base && digit > limit % base))
        return false;
    value = value * base + digit;
    return true;
}

bool read_decimal(const char *&p, const char *end, uint64_t limit, uint64_t& value)
{
    const char *begin = p;
    value = 0;
    while (p != end && *p >= '0' && *p <= '9') {
        if (!append_digit(value, 10, *p - '0', limit))
            return false;
        ++p;
    }
    return p != begin;
}

bool read_integer(const PostgresCellView& cell, int64_t& value)
{
    if (cell.is_null())
        return false;
    if (cell.format() == 1) {
        size_t width;
        switch (cell.type_oid()) {
        case PostgresOid::INT2: width = 2; break;
        case PostgresOid::INT4: width = 4; break;
        case PostgresOid::INT8: width = 8; break;
        case PostgresOid::OID: width = 4; break;
        default: return false;
        }
        if (cell.length() != width)
            return false;
        uint64_t bits = read_unsigned(cell.data(), width);
        if (cell.type_oid() == PostgresOid::OID ||
            !(bits & (uint64_t(1) << (width * 8 - 1)))) {
            value = static_cast<int64_t>(bits);
        } else {
            uint64_t mask = width == 8 ? UINT64_MAX : (uint64_t(1) << (width * 8)) - 1;
            value = -1 - static_cast<int64_t>((~bits) & mask);
        }
        return true;
    }
    if (cell.format() != 0 || cell.length() == 0)
        return false;
    const char *p = static_cast<const char *>(cell.data());
    const char *end = p + cell.length();
    bool negative = *p == '-';
    if (negative || *p == '+')
        ++p;
    uint64_t limit = static_cast<uint64_t>(INT64_MAX) + negative;
    uint64_t result;
    if (!read_decimal(p, end, limit, result) || p != end)
        return false;
    value = negative ? (result == 0 ? 0 : -1 - static_cast<int64_t>(result - 1))
                     : static_cast<int64_t>(result);
    return true;
}

template<class T>
bool get_integer(const PostgresCellView& cell, T& out)
{
    int64_t value;
    if (!read_integer(cell, value) || value < std::numeric_limits<T>::min() ||
        value > std::numeric_limits<T>::max())
        return false;
    out = static_cast<T>(value);
    return true;
}

enum NumericSign {
    numeric_positive = 0x0000,
    numeric_negative = 0x4000,
    numeric_nan = 0xc000,
    numeric_positive_infinity = 0xd000,
    numeric_negative_infinity = 0xf000
};

const unsigned numeric_base = 10000;
const int numeric_group_width = 4;

struct BinaryNumeric {
    const uint8_t *digits;
    int count;
    int weight;
    int scale;
    unsigned sign;

    unsigned digit_at(int group_weight) const
    {
        int index = weight - group_weight;
        return index >= 0 && index < count ? PostgresWireUtil::read_uint16(digits + index * 2) : 0;
    }
};

bool read_numeric(const PostgresCellView& cell, BinaryNumeric& numeric)
{
    const size_t header_size = 8;
    if (cell.length() < header_size)
        return false;
    const uint8_t *p = static_cast<const uint8_t *>(cell.data());
    int count = PostgresWireUtil::read_uint16(p);
    if (cell.length() != header_size + size_t(count) * 2)
        return false;
    int weight = PostgresWireUtil::read_uint16(p + 2);
    if (weight >= 0x8000)
        weight -= 0x10000;
    unsigned sign = PostgresWireUtil::read_uint16(p + 4);
    int scale = PostgresWireUtil::read_uint16(p + 6);
    if (scale > 0x3fff)
        return false;
    if (sign != numeric_positive && sign != numeric_negative) {
        if (sign != numeric_nan && sign != numeric_positive_infinity &&
            sign != numeric_negative_infinity)
            return false;
        if (count != 0)
            return false;
    }

    const uint8_t *digits = p + header_size;
    int first = count;
    int last = -1;
    unsigned last_digit = 0;
    for (int i = 0; i < count; ++i) {
        unsigned digit = PostgresWireUtil::read_uint16(digits + i * 2);
        if (digit >= numeric_base)
            return false;
        if (digit != 0) {
            if (first == count)
                first = i;
            last = i;
            last_digit = digit;
        }
    }
    if (last < 0) {
        numeric = {digits, 0, 0, scale, sign};
        return true;
    }

    // The declared display scale must preserve every nonzero decimal digit.
    int hidden_digits = (last - weight) * numeric_group_width - scale;
    static const unsigned powers_of_ten[] = {1, 10, 100, 1000};
    if (hidden_digits >= numeric_group_width ||
        (hidden_digits > 0 && last_digit % powers_of_ten[hidden_digits] != 0))
        return false;
    numeric = {digits + first * 2, last - first + 1, weight - first, scale, sign};
    return true;
}

void append_numeric_group(std::string& out, unsigned group, int width)
{
    char digits[numeric_group_width];
    for (int i = numeric_group_width; i > 0; --i) {
        digits[i - 1] = '0' + group % 10;
        group /= 10;
    }
    out.append(digits, width);
}

bool get_numeric_string(const PostgresCellView& cell, std::string& out)
{
    BinaryNumeric numeric;
    if (!read_numeric(cell, numeric))
        return false;
    switch (numeric.sign) {
    case numeric_nan: out = "NaN"; return true;
    case numeric_positive_infinity: out = "Infinity"; return true;
    case numeric_negative_infinity: out = "-Infinity"; return true;
    }

    std::string value;
    value.reserve((numeric.weight >= 0 ? (numeric.weight + 1) * numeric_group_width : 1) +
                  numeric.scale + 2);
    if (numeric.sign == numeric_negative && numeric.count != 0)
        value.push_back('-');
    if (numeric.weight < 0) {
        value.push_back('0');
    } else {
        value += std::to_string(numeric.digit_at(numeric.weight));
        for (int weight = numeric.weight - 1; weight >= 0; --weight)
            append_numeric_group(value, numeric.digit_at(weight), numeric_group_width);
    }
    if (numeric.scale != 0) {
        value.push_back('.');
        for (int weight = -1, remaining = numeric.scale; remaining > 0;
             --weight, remaining -= numeric_group_width) {
            int width = remaining < numeric_group_width ? remaining : numeric_group_width;
            append_numeric_group(value, numeric.digit_at(weight), width);
        }
    }
    out.swap(value);
    return true;
}

bool read_unsigned_integer(const PostgresCellView& cell, uint64_t limit, uint64_t& value)
{
    if (cell.is_null())
        return false;
    if (cell.format() == 1) {
        if (cell.type_oid() == PostgresOid::NUMERIC) {
            BinaryNumeric numeric;
            if (!read_numeric(cell, numeric) || numeric.sign != numeric_positive ||
                numeric.count > numeric.weight + 1)
                return false;
            value = 0;
            for (int weight = numeric.weight; weight >= 0; --weight) {
                if (!append_digit(value, numeric_base, numeric.digit_at(weight), limit))
                    return false;
            }
            return true;
        }
        int64_t integer;
        if (!read_integer(cell, integer) || integer < 0 || static_cast<uint64_t>(integer) > limit)
            return false;
        value = static_cast<uint64_t>(integer);
        return true;
    }
    if (cell.format() != 0 || cell.length() == 0)
        return false;
    const char *p = static_cast<const char *>(cell.data());
    const char *end = p + cell.length();
    if (*p == '+')
        ++p;
    if (!read_decimal(p, end, limit, value))
        return false;
    if (p == end)
        return true;
    // A text NUMERIC result can include a display scale for an integral value.
    if (cell.type_oid() != PostgresOid::NUMERIC || *p++ != '.' || p == end)
        return false;
    while (p != end && *p == '0')
        ++p;
    return p == end;
}

template<class T>
bool get_unsigned_integer(const PostgresCellView& cell, T& out)
{
    uint64_t value;
    if (!read_unsigned_integer(cell, std::numeric_limits<T>::max(), value))
        return false;
    out = static_cast<T>(value);
    return true;
}

bool equal_ascii(const char *data, size_t length, const char *word)
{
    for (size_t i = 0; i < length; ++i) {
        char c = data[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (word[i] == '\0' || c != word[i])
            return false;
    }
    return word[length] == '\0';
}

bool decimal_syntax(const char *data, size_t length)
{
    size_t i = 0;
    if (i < length && (data[i] == '+' || data[i] == '-'))
        ++i;
    size_t digits = 0;
    while (i < length && data[i] >= '0' && data[i] <= '9') {
        ++i;
        ++digits;
    }
    if (i < length && data[i] == '.') {
        ++i;
        while (i < length && data[i] >= '0' && data[i] <= '9') {
            ++i;
            ++digits;
        }
    }
    if (!digits)
        return false;
    if (i < length && (data[i] == 'e' || data[i] == 'E')) {
        ++i;
        if (i < length && (data[i] == '+' || data[i] == '-'))
            ++i;
        size_t begin = i;
        while (i < length && data[i] >= '0' && data[i] <= '9')
            ++i;
        if (i == begin)
            return false;
    }
    return i == length;
}

struct NumericLocale {
    NumericLocale() : value(newlocale(LC_NUMERIC_MASK, "C", nullptr)) {}
    ~NumericLocale() { if (value) freelocale(value); }
    locale_t value;
};

float parse_real(const char *text, char **end, locale_t locale, float *)
{
    return strtof_l(text, end, locale);
}

double parse_real(const char *text, char **end, locale_t locale, double *)
{
    return strtod_l(text, end, locale);
}

template<class T>
bool get_real(const PostgresCellView& cell, T& out)
{
    if (cell.is_null())
        return false;
    T value;
    if (cell.format() == 1) {
        double source;
        if (cell.type_oid() == PostgresOid::FLOAT4 && cell.length() == 4) {
            uint32_t bits = static_cast<uint32_t>(read_unsigned(cell.data(), 4));
            float real;
            std::memcpy(&real, &bits, sizeof(real));
            source = real;
        } else if (cell.type_oid() == PostgresOid::FLOAT8 && cell.length() == 8) {
            uint64_t bits = read_unsigned(cell.data(), 8);
            std::memcpy(&source, &bits, sizeof(source));
        } else {
            return false;
        }
        if (std::isfinite(source) &&
            (source > std::numeric_limits<T>::max() || source < -std::numeric_limits<T>::max()))
            return false;
        value = static_cast<T>(source);
        if (source != 0 && value == 0)
            return false;
    } else if (cell.format() == 0 && cell.length() != 0) {
        const char *data = static_cast<const char *>(cell.data());
        size_t length = cell.length();
        size_t sign = data[0] == '+' || data[0] == '-' ? 1 : 0;
        if (equal_ascii(data + sign, length - sign, "nan")) {
            value = std::numeric_limits<T>::quiet_NaN();
        } else if (equal_ascii(data + sign, length - sign, "infinity") ||
                   equal_ascii(data + sign, length - sign, "inf")) {
            value = data[0] == '-' ? -std::numeric_limits<T>::infinity()
                                   : std::numeric_limits<T>::infinity();
        } else {
            if (!decimal_syntax(data, length))
                return false;
            static const NumericLocale locale;
            if (!locale.value)
                return false;
            std::string text(data, length);
            char *end;
            int saved_errno = errno;
            errno = 0;
            value = parse_real(text.c_str(), &end, locale.value, static_cast<T *>(nullptr));
            int error = errno;
            errno = saved_errno;
            if (end != text.c_str() + length || !std::isfinite(value) ||
                (error == ERANGE && value == 0))
                return false;
        }
    } else {
        return false;
    }
    out = value;
    return true;
}

int hex_digit(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

bool PostgresCellView::try_get(int16_t& out) const { return get_integer(*this, out); }
bool PostgresCellView::try_get(int32_t& out) const { return get_integer(*this, out); }
bool PostgresCellView::try_get(int64_t& out) const { return get_integer(*this, out); }
bool PostgresCellView::try_get(uint16_t& out) const { return get_unsigned_integer(*this, out); }
bool PostgresCellView::try_get(uint32_t& out) const { return get_unsigned_integer(*this, out); }
bool PostgresCellView::try_get(uint64_t& out) const { return get_unsigned_integer(*this, out); }
bool PostgresCellView::try_get(float& out) const { return get_real(*this, out); }
bool PostgresCellView::try_get(double& out) const { return get_real(*this, out); }

bool PostgresCellView::try_get(bool& out) const
{
    if (is_null())
        return false;
    const char *p = static_cast<const char *>(data());
    bool value;
    if (format() == 1) {
        if (type_oid() != PostgresOid::BOOL || length() != 1 || (p[0] != 0 && p[0] != 1))
            return false;
        value = p[0] != 0;
    } else if (format() == 0) {
        if (equal_ascii(p, length(), "t") || equal_ascii(p, length(), "true") ||
            equal_ascii(p, length(), "1"))
            value = true;
        else if (equal_ascii(p, length(), "f") || equal_ascii(p, length(), "false") ||
                 equal_ascii(p, length(), "0"))
            value = false;
        else
            return false;
    } else {
        return false;
    }
    out = value;
    return true;
}

bool PostgresCellView::try_get(std::string& out) const
{
    if (is_null())
        return false;
    const char *p = static_cast<const char *>(data());
    size_t size = length();
    if (format() == 1) {
        if (type_oid() == PostgresOid::UUID) {
            if (size != 16)
                return false;
            static const char hex[] = "0123456789abcdef";
            std::string value;
            value.reserve(36);
            for (size_t i = 0; i < 16; ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                    value.push_back('-');
                uint8_t byte = static_cast<uint8_t>(p[i]);
                value.push_back(hex[byte >> 4]);
                value.push_back(hex[byte & 15]);
            }
            out.swap(value);
            return true;
        }
        if (type_oid() == PostgresOid::JSONB) {
            if (size < 2 || p[0] != 1)
                return false;
            ++p;
            --size;
        } else {
            switch (type_oid()) {
            case PostgresOid::CHAR:
            case PostgresOid::NAME:
            case PostgresOid::TEXT:
            case PostgresOid::BPCHAR:
            case PostgresOid::VARCHAR:
            case PostgresOid::JSON:
                break;
            case PostgresOid::NUMERIC:
                return get_numeric_string(*this, out);
            case PostgresOid::DATE:
            case PostgresOid::TIME:
            case PostgresOid::TIMESTAMP:
            case PostgresOid::TIMESTAMPTZ:
                return format_temporal(*this, out);
            default: return false;
            }
        }
    } else if (format() != 0) {
        return false;
    }
    out.assign(p, size);
    return true;
}

bool PostgresCellView::try_get(std::vector<uint8_t>& out) const
{
    if (is_null() || type_oid() != PostgresOid::BYTEA || (format() != 0 && format() != 1))
        return false;
    const uint8_t *p = static_cast<const uint8_t *>(data());
    if (format() == 1) {
        out.assign(p, p + length());
        return true;
    }
    std::vector<uint8_t> value;
    if (length() >= 2 && p[0] == '\\' && p[1] == 'x') {
        if ((length() - 2) % 2)
            return false;
        value.reserve((length() - 2) / 2);
        for (size_t i = 2; i < length(); i += 2) {
            int high = hex_digit(p[i]);
            int low = hex_digit(p[i + 1]);
            if (high < 0 || low < 0)
                return false;
            value.push_back(static_cast<uint8_t>((high << 4) | low));
        }
    } else {
        value.reserve(length());
        for (size_t i = 0; i < length(); ++i) {
            if (p[i] != '\\') {
                value.push_back(p[i]);
            } else if (i + 1 < length() && p[i + 1] == '\\') {
                value.push_back('\\');
                ++i;
            } else if (length() - i >= 4 && p[i + 1] >= '0' && p[i + 1] <= '3' &&
                       p[i + 2] >= '0' && p[i + 2] <= '7' && p[i + 3] >= '0' && p[i + 3] <= '7') {
                value.push_back(static_cast<uint8_t>((p[i + 1] - '0') * 64 +
                                                     (p[i + 2] - '0') * 8 + p[i + 3] - '0'));
                i += 3;
            } else {
                return false;
            }
        }
    }
    out.swap(value);
    return true;
}

} // namespace protocol
} // namespace wfpg
