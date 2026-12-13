#include "PostgresFormat.h"
#include "PostgresResult.h"
#include "PostgresWireUtil.h"
#include <cstdio>
#include <limits>
#include <stdint.h>
#include <string.h>

namespace wfpg {
namespace protocol {
namespace {

const int64_t second_us = 1000000;
const int64_t day_seconds = 86400;
const int64_t day_us = day_seconds * second_us;
const int64_t pg_epoch_days = 10957;

bool textual_oid(int32_t oid)
{
    return oid == PostgresOid::TEXT || oid == PostgresOid::VARCHAR ||
           oid == PostgresOid::BPCHAR || oid == PostgresOid::CHAR ||
           oid == PostgresOid::NAME;
}

int64_t floor_div(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    return quotient - (value % divisor < 0);
}

int64_t civil_days(int64_t year, unsigned month, unsigned day)
{
    year -= month <= 2;
    int64_t era = floor_div(year, 400);
    unsigned yoe = static_cast<unsigned>(year - era * 400);
    unsigned doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void set_clock(int64_t seconds, struct tm& result)
{
    result.tm_hour = static_cast<int>(seconds / 3600);
    result.tm_min = static_cast<int>(seconds / 60 % 60);
    result.tm_sec = static_cast<int>(seconds % 60);
}

bool calendar_tm(int64_t seconds, struct tm& result)
{
    int64_t days = floor_div(seconds, day_seconds);
    int64_t z = days + 719468;
    int64_t era = floor_div(z, 146097);
    unsigned doe = static_cast<unsigned>(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t year = yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned day = doy - (153 * mp + 2) / 5 + 1;
    unsigned month = mp < 10 ? mp + 3 : mp - 9;
    year += month <= 2;
    if (year - 1900 < std::numeric_limits<int>::min() ||
        year - 1900 > std::numeric_limits<int>::max())
        return false;
    memset(&result, 0, sizeof(result));
    result.tm_year = static_cast<int>(year - 1900);
    result.tm_mon = month - 1;
    result.tm_mday = day;
    result.tm_yday = static_cast<int>(days - civil_days(year, 1, 1));
    result.tm_wday = static_cast<int>((days + 4) % 7);
    if (result.tm_wday < 0) result.tm_wday += 7;
    set_clock(seconds - days * day_seconds, result);
    return true;
}

struct Parser {
    const unsigned char *p;
    const unsigned char *end;

    explicit Parser(const PostgresCellView& cell)
        : p(static_cast<const unsigned char *>(cell.data())), end(p + cell.length()) {}

    bool take(unsigned char c)
    {
        if (p == end || *p != c) return false;
        ++p;
        return true;
    }

    bool digits(unsigned count, int& value)
    {
        if (static_cast<size_t>(end - p) < count) return false;
        value = 0;
        while (count--) {
            if (*p < '0' || *p > '9') return false;
            value = value * 10 + *p++ - '0';
        }
        return true;
    }

    bool date(int64_t& days)
    {
        int year = 0;
        unsigned count = 0;
        while (p != end && *p >= '0' && *p <= '9') {
            if (++count > 7) return false;
            year = year * 10 + *p++ - '0';
        }
        int month, day;
        if (count < 4 || year == 0 || year > 5874897 || !take('-') ||
            !digits(2, month) || !take('-') || !digits(2, day) ||
            month < 1 || month > 12 || day < 1)
            return false;
        static const int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int limit = lengths[month - 1];
        if (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ++limit;
        if (day > limit) return false;
        days = civil_days(year, month, day);
        return days < 2145031949LL + pg_epoch_days;
    }

    bool clock(int64_t& micros)
    {
        int hour, minute, second;
        if (!digits(2, hour) || !take(':') || !digits(2, minute) ||
            !take(':') || !digits(2, second) || hour > 24 || minute > 59 || second > 59)
            return false;
        int fraction = 0;
        if (take('.')) {
            int count = 0;
            int multiplier = 100000;
            while (p != end && *p >= '0' && *p <= '9') {
                if (++count > 6) return false;
                fraction += (*p++ - '0') * multiplier;
                multiplier /= 10;
            }
            if (count == 0) return false;
        }
        if (hour == 24 && (minute || second || fraction)) return false;
        micros = (hour * 3600LL + minute * 60 + second) * second_us + fraction;
        return true;
    }

    bool timezone(int& offset)
    {
        offset = 0;
        if (p == end) return true;
        if (take('Z') || take('z')) return p == end;
        bool negative = take('-');
        if (!negative && !take('+')) return false;
        int hour, minute = 0, second = 0;
        if (!digits(2, hour) || hour > 15) return false;
        if (take(':')) {
            if (!digits(2, minute)) return false;
            if (take(':') && !digits(2, second)) return false;
        } else if (p != end && !digits(2, minute)) {
            return false;
        }
        if (p != end || minute > 59 || second > 59) return false;
        offset = (hour * 3600 + minute * 60 + second) * (negative ? -1 : 1);
        return true;
    }
};

int64_t read_signed(const PostgresCellView& cell)
{
    const unsigned char *p = static_cast<const unsigned char *>(cell.data());
    return cell.length() == 4 ? PostgresWireUtil::read_int32(p) : PostgresWireUtil::read_int64(p);
}

bool binary_date_seconds(int64_t days, int64_t& seconds)
{
    if (days < -2451545 || days >= 2145031949LL) return false;
    seconds = (days + pg_epoch_days) * day_seconds;
    return true;
}

bool date_seconds(const PostgresCellView& cell, int64_t& seconds)
{
    if (cell.is_null()) return false;
    int64_t days;
    if (cell.format() == 1) {
        return cell.type_oid() == PostgresOid::DATE && cell.length() == 4 &&
               binary_date_seconds(read_signed(cell), seconds);
    } else if (cell.format() == 0 &&
               (cell.type_oid() == PostgresOid::DATE || textual_oid(cell.type_oid()))) {
        Parser parser(cell);
        if (!parser.date(days) || parser.p != parser.end) return false;
    } else return false;
    seconds = days * day_seconds;
    return true;
}

bool binary_datetime_parts(int64_t micros, int64_t& seconds, int& usec)
{
    if (micros < -211813488000000000LL || micros >= 9223371331200000000LL)
        return false;
    seconds = floor_div(micros, second_us) + pg_epoch_days * day_seconds;
    usec = static_cast<int>(micros % second_us);
    if (usec < 0) usec += second_us;
    return true;
}

bool datetime_parts(const PostgresCellView& cell, int64_t& seconds, int& usec)
{
    if (cell.is_null()) return false;
    bool timestamp = cell.type_oid() == PostgresOid::TIMESTAMP ||
                     cell.type_oid() == PostgresOid::TIMESTAMPTZ;
    if (cell.format() == 1) {
        return timestamp && cell.length() == 8 &&
               binary_datetime_parts(read_signed(cell), seconds, usec);
    }
    if (cell.format() != 0 || (!timestamp && !textual_oid(cell.type_oid()))) return false;
    Parser parser(cell);
    int64_t days, clock;
    int offset;
    if (!parser.date(days) || (!parser.take(' ') && !parser.take('T')) ||
        !parser.clock(clock) || !parser.timezone(offset)) return false;
    seconds = days * day_seconds + clock / second_us - offset;
    usec = static_cast<int>(clock % second_us);
    int64_t pg_seconds = seconds - pg_epoch_days * day_seconds;
    return pg_seconds >= -211813488000LL && pg_seconds < 9223371331200LL;
}

} // namespace

bool format_temporal(const PostgresCellView& cell, std::string& out)
{
    if (cell.is_null() || cell.format() != 1) return false;
    const int32_t oid = cell.type_oid();
    const bool date = oid == PostgresOid::DATE;
    const bool time = oid == PostgresOid::TIME;
    const bool with_zone = oid == PostgresOid::TIMESTAMPTZ;
    if (!date && !time && !with_zone && oid != PostgresOid::TIMESTAMP) return false;
    if (cell.length() != (date ? 4u : 8u)) return false;

    const int64_t wire = read_signed(cell);
    struct tm value;
    int fraction = 0;
    bool bc = false;
    if (time) {
        if (wire < 0 || wire > day_us) return false;
        set_clock(wire / second_us, value);
        fraction = static_cast<int>(wire % second_us);
    } else {
        if (wire == (date ? INT32_MIN : INT64_MIN)) {
            out = "-infinity";
            return true;
        }
        if (wire == (date ? INT32_MAX : INT64_MAX)) {
            out = "infinity";
            return true;
        }
        int64_t seconds;
        const bool valid = date ? binary_date_seconds(wire, seconds)
                                : binary_datetime_parts(wire, seconds, fraction);
        if (!valid || !calendar_tm(seconds, value)) return false;
        bc = value.tm_year <= -1900;
    }

    char text[40];
    size_t length = 0;
    if (!time) {
        const int year = value.tm_year + 1900;
        length = std::snprintf(text, sizeof(text), "%04d-%02d-%02d",
                               bc ? 1 - year : year, value.tm_mon + 1, value.tm_mday);
    }
    if (!date) {
        length += std::snprintf(text + length, sizeof(text) - length, "%s%02d:%02d:%02d",
                                time ? "" : " ", value.tm_hour, value.tm_min, value.tm_sec);
        if (fraction) {
            length += std::snprintf(text + length, sizeof(text) - length, ".%06d", fraction);
        }
    }
    if (with_zone) {
        memcpy(text + length, "+00", 3);
        length += 3;
    }
    if (bc) {
        memcpy(text + length, " BC", 3);
        length += 3;
    }
    out.assign(text, length);
    return true;
}

bool PostgresCellView::as_date(struct tm *out) const
{
    if (!out) return false;
    int64_t seconds;
    struct tm result;
    if (!date_seconds(*this, seconds) || !calendar_tm(seconds, result)) return false;
    *out = result;
    return true;
}

bool PostgresCellView::as_time(struct tm *out, int *usec) const
{
    if (!out || is_null()) return false;
    int64_t micros;
    if (format() == 1) {
        if (type_oid() != PostgresOid::TIME || length() != 8) return false;
        micros = read_signed(*this);
        if (micros < -day_us || micros > day_us) return false;
    } else if (format() == 0 && (type_oid() == PostgresOid::TIME || textual_oid(type_oid()))) {
        Parser parser(*this);
        bool negative = parser.take('-');
        if (!parser.clock(micros) || parser.p != parser.end) return false;
        if (negative) micros = -micros;
    } else return false;
    if (micros < 0) micros += day_us;
    struct tm result;
    memset(&result, 0, sizeof(result));
    set_clock(micros / second_us, result);
    *out = result;
    if (usec) *usec = static_cast<int>(micros % second_us);
    return true;
}

bool PostgresCellView::as_datetime(struct tm *out, int *usec) const
{
    if (!out) return false;
    int64_t seconds;
    int fraction;
    struct tm result;
    if (!datetime_parts(*this, seconds, fraction) || !calendar_tm(seconds, result)) return false;
    *out = result;
    if (usec) *usec = fraction;
    return true;
}

bool PostgresCellView::try_get(std::chrono::system_clock::time_point& out) const
{
    int64_t seconds;
    int fraction = 0;
    if (type_oid() == PostgresOid::DATE) {
        if (!date_seconds(*this, seconds)) return false;
    } else if (!datetime_parts(*this, seconds, fraction)) return false;
    if (seconds < INT64_MIN / second_us || seconds > INT64_MAX / second_us) return false;
    int64_t micros = seconds * second_us;
    if (micros > INT64_MAX - fraction) return false;
    micros += fraction;
    typedef std::chrono::system_clock::duration Duration;
    typedef std::chrono::microseconds Microseconds;
    const int64_t minimum = std::chrono::duration_cast<Microseconds>(Duration::min()).count();
    const int64_t maximum = std::chrono::duration_cast<Microseconds>(Duration::max()).count();
    if (micros < minimum || micros > maximum) return false;
    Duration duration = std::chrono::duration_cast<Duration>(Microseconds(micros));
    if (std::chrono::duration_cast<Microseconds>(duration).count() != micros) return false;
    out = std::chrono::system_clock::time_point(duration);
    return true;
}

} // namespace protocol
} // namespace wfpg
