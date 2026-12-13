#ifndef _WF_POSTGRES_VALUE_H_
#define _WF_POSTGRES_VALUE_H_

#include <string>
#include <vector>
#include <stdint.h>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdio>
#include <limits>
#include <locale>
#include <sstream>
#include <cstring>
#include <utility>
#include "PostgresTypes.h"

namespace wfpg {

namespace detail {
    template <typename T>
    inline void write_real(std::ostream& out, T value) {
        if (std::isnan(value)) out << "NaN";
        else if (std::isinf(value)) out << (value < 0 ? "-Infinity" : "Infinity");
        else out << value;
    }

    template <typename UInt>
    inline std::string binary_integer(UInt value) {
        char bytes[sizeof(UInt)];
        for (size_t i = sizeof(UInt); i > 0; --i) {
            bytes[i - 1] = static_cast<char>(value & 0xff);
            value >>= 8;
        }
        return std::string(bytes, sizeof(bytes));
    }

    template <typename UInt, typename Real>
    inline std::string binary_real(Real value) {
        static_assert(sizeof(UInt) == sizeof(Real) &&
                      std::numeric_limits<Real>::is_iec559,
                      "PostgreSQL binary reals require IEEE-754 representation");
        UInt bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return binary_integer(bits);
    }
} // namespace detail

class PostgresValue {
public:
    // Null value
    PostgresValue() : is_null_(true), type_oid_(0) {}
    PostgresValue(std::nullptr_t) : is_null_(true), type_oid_(0) {}

    // Boolean
    PostgresValue(bool v)
        : is_null_(false), type_oid_(protocol::PostgresOid::BOOL), format_(1), data_(1, v ? '\1' : '\0') {}

    // Integers
    PostgresValue(int16_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT2), format_(1), data_(detail::binary_integer(static_cast<uint16_t>(v))) {}
    PostgresValue(int32_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT4), format_(1), data_(detail::binary_integer(static_cast<uint32_t>(v))) {}
    PostgresValue(int64_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT8), format_(1), data_(detail::binary_integer(static_cast<uint64_t>(v))) {}
    PostgresValue(uint16_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT4), format_(1), data_(detail::binary_integer(static_cast<uint32_t>(v))) {}
    PostgresValue(uint32_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT8), format_(1), data_(detail::binary_integer(static_cast<uint64_t>(v))) {}
    PostgresValue(uint64_t v)
        : is_null_(false), type_oid_(protocol::PostgresOid::NUMERIC), data_(std::to_string(v)) {}

    // Floating point
    PostgresValue(float v)
        : is_null_(false), type_oid_(protocol::PostgresOid::FLOAT4), format_(1), data_(detail::binary_real<uint32_t>(v)) {}
    PostgresValue(double v)
        : is_null_(false), type_oid_(protocol::PostgresOid::FLOAT8), format_(1), data_(detail::binary_real<uint64_t>(v)) {}

    // String / Text
    PostgresValue(const char* s)
        : is_null_(s == nullptr), type_oid_(protocol::PostgresOid::TEXT), data_(s ? s : "") {}
    PostgresValue(const std::string& s)
        : is_null_(false), type_oid_(protocol::PostgresOid::TEXT), data_(s) {}
    PostgresValue(std::string&& s)
        : is_null_(false), type_oid_(protocol::PostgresOid::TEXT), data_(std::move(s)) {}

    // Bytea (Binary)
    PostgresValue(const std::vector<uint8_t>& bytes)
        : is_null_(false), type_oid_(protocol::PostgresOid::BYTEA), format_(1) {
        if (!bytes.empty())
            data_.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }

    static PostgresValue bytea(const void* data, size_t len) {
        PostgresValue v;
        v.is_null_ = (data == nullptr);
        v.type_oid_ = protocol::PostgresOid::BYTEA;
        v.format_ = 1;
        if (data) {
            v.data_.assign(static_cast<const char*>(data), len);
        }
        return v;
    }

    // Time & Date
    PostgresValue(const struct tm& tm_val, int32_t type_oid = protocol::PostgresOid::TIMESTAMP)
        : is_null_(false), type_oid_(type_oid) {
        char buf[64];
        if (type_oid == protocol::PostgresOid::DATE) {
            strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_val);
        } else if (type_oid == protocol::PostgresOid::TIME) {
            strftime(buf, sizeof(buf), "%H:%M:%S", &tm_val);
        } else {
            strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_val);
        }
        data_ = buf;
    }

    PostgresValue(const std::chrono::system_clock::time_point& tp)
        : is_null_(false), type_oid_(protocol::PostgresOid::TIMESTAMPTZ) {
        auto duration = tp.time_since_epoch();
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration);
        auto remainder = duration - seconds;
        if (remainder < decltype(remainder)::zero()) {
            seconds -= std::chrono::seconds(1);
            remainder += std::chrono::seconds(1);
        }
        auto micros = std::chrono::duration_cast<std::chrono::microseconds>(remainder);

        int64_t sec_count = seconds.count();
        int64_t usec_count = micros.count();

        std::time_t tt = (std::time_t)sec_count;
        struct tm tm_val;
        gmtime_r(&tt, &tm_val);

        char full_buf[128];
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_val);
        snprintf(full_buf, sizeof(full_buf), "%s.%06d+00", buf, (int)usec_count);
        data_ = full_buf;
    }

    // Numeric / High Precision
    static PostgresValue numeric(const std::string& num_str) {
        return PostgresValue(num_str, protocol::PostgresOid::NUMERIC);
    }

    // JSON / JSONB
    static PostgresValue json(const std::string& json_str) {
        return PostgresValue(json_str, protocol::PostgresOid::JSON);
    }

    static PostgresValue jsonb(const std::string& json_str) {
        return PostgresValue(json_str, protocol::PostgresOid::JSONB);
    }

    // UUID
    static PostgresValue uuid(const std::string& uuid_str) {
        return PostgresValue(uuid_str, protocol::PostgresOid::UUID);
    }

    // Custom OID constructor
    PostgresValue(const std::string& s, int32_t type_oid)
        : is_null_(false), type_oid_(type_oid), data_(s) {}

    // Array constructors for common types
    PostgresValue(const std::vector<int32_t>& vec)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT4_ARRAY) {
        data_ = format_array(vec);
    }

    PostgresValue(const std::vector<int64_t>& vec)
        : is_null_(false), type_oid_(protocol::PostgresOid::INT8_ARRAY) {
        data_ = format_array(vec);
    }

    PostgresValue(const std::vector<double>& vec)
        : is_null_(false), type_oid_(protocol::PostgresOid::FLOAT8_ARRAY) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out.precision(std::numeric_limits<double>::max_digits10);
        out << '{';
        for (size_t i = 0; i < vec.size(); ++i) {
            if (i > 0) out << ',';
            detail::write_real(out, vec[i]);
        }
        out << '}';
        data_ = out.str();
    }

    PostgresValue(const std::vector<std::string>& vec)
        : is_null_(false), type_oid_(protocol::PostgresOid::TEXT_ARRAY) {
        std::string s = "{";
        for (size_t i = 0; i < vec.size(); ++i) {
            if (i > 0) s.push_back(',');
            s.push_back('"');
            for (char c : vec[i]) {
                if (c == '"' || c == '\\') s.push_back('\\');
                s.push_back(c);
            }
            s.push_back('"');
        }
        s.push_back('}');
        data_ = std::move(s);
    }

    static PostgresValue null(int32_t type_oid = 0) {
        PostgresValue v;
        v.type_oid_ = type_oid;
        return v;
    }

    bool is_null() const { return is_null_; }
    int32_t type_oid() const { return type_oid_; }
    const std::string& data() const { return data_; }

    protocol::PostgresParameter to_parameter() const & {
        protocol::PostgresParameter p(data_, format_, type_oid_);
        p.is_null = is_null_;
        return p;
    }

    protocol::PostgresParameter to_parameter() && {
        protocol::PostgresParameter p(std::move(data_), format_, type_oid_);
        p.is_null = is_null_;
        return p;
    }

private:
    template <typename T>
    static std::string format_array(const std::vector<T>& vec) {
        std::string s = "{";
        for (size_t i = 0; i < vec.size(); ++i) {
            if (i > 0) s.push_back(',');
            s += std::to_string(vec[i]);
        }
        s.push_back('}');
        return s;
    }

    bool is_null_{true};
    int32_t type_oid_{0};
    int format_{0};
    std::string data_;
};

namespace detail {
    inline void collect_params(std::vector<protocol::PostgresParameter>&) {}

    template <typename T, typename... Args>
    inline void collect_params(std::vector<protocol::PostgresParameter>& out, const T& first, const Args&... rest) {
        out.push_back(PostgresValue(first).to_parameter());
        collect_params(out, rest...);
    }
} // namespace detail

template <typename... Args>
inline std::vector<protocol::PostgresParameter> bind_params(const Args&... args) {
    std::vector<protocol::PostgresParameter> params;
    params.reserve(sizeof...(args));
    detail::collect_params(params, args...);
    return params;
}

} // namespace wfpg

#endif // _WF_POSTGRES_VALUE_H_
