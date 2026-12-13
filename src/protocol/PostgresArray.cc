#include "PostgresResult.h"
#include "PostgresWireUtil.h"

#include <utility>

namespace wfpg {
namespace protocol {
namespace {

const size_t max_dimensions = 6;

int32_t array_element_oid(int32_t oid)
{
    switch (oid) {
    case PostgresOid::JSON_ARRAY: return PostgresOid::JSON;
    case PostgresOid::BOOL_ARRAY: return PostgresOid::BOOL;
    case PostgresOid::BYTEA_ARRAY: return PostgresOid::BYTEA;
    case PostgresOid::CHAR_ARRAY: return PostgresOid::CHAR;
    case PostgresOid::NAME_ARRAY: return PostgresOid::NAME;
    case PostgresOid::INT2_ARRAY: return PostgresOid::INT2;
    case PostgresOid::INT4_ARRAY: return PostgresOid::INT4;
    case PostgresOid::TEXT_ARRAY: return PostgresOid::TEXT;
    case PostgresOid::BPCHAR_ARRAY: return PostgresOid::BPCHAR;
    case PostgresOid::VARCHAR_ARRAY: return PostgresOid::VARCHAR;
    case PostgresOid::INT8_ARRAY: return PostgresOid::INT8;
    case PostgresOid::FLOAT4_ARRAY: return PostgresOid::FLOAT4;
    case PostgresOid::FLOAT8_ARRAY: return PostgresOid::FLOAT8;
    case PostgresOid::OID_ARRAY: return PostgresOid::OID;
    case PostgresOid::TIMESTAMP_ARRAY: return PostgresOid::TIMESTAMP;
    case PostgresOid::DATE_ARRAY: return PostgresOid::DATE;
    case PostgresOid::TIME_ARRAY: return PostgresOid::TIME;
    case PostgresOid::TIMESTAMPTZ_ARRAY: return PostgresOid::TIMESTAMPTZ;
    case PostgresOid::NUMERIC_ARRAY: return PostgresOid::NUMERIC;
    case PostgresOid::UUID_ARRAY: return PostgresOid::UUID;
    case PostgresOid::JSONB_ARRAY: return PostgresOid::JSONB;
    default: return 0;
    }
}

bool binary_array(const PostgresCellView& cell, PostgresArray& out)
{
    const unsigned char *data = static_cast<const unsigned char *>(cell.data());
    size_t length = cell.length();
    if (length < 12)
        return false;
    int32_t ndim = PostgresWireUtil::read_int32(data);
    int32_t flags = PostgresWireUtil::read_int32(data + 4);
    if (ndim < 0 || ndim > int32_t(max_dimensions) || (flags != 0 && flags != 1) ||
        PostgresWireUtil::read_int32(data + 8) != out.element_oid || length - 12 < size_t(ndim) * 8)
        return false;

    int32_t dimensions[max_dimensions], bounds[max_dimensions];
    size_t count = ndim ? 1 : 0;
    size_t offset = 12;
    for (int32_t i = 0; i < ndim; ++i, offset += 8) {
        int32_t dim = PostgresWireUtil::read_int32(data + offset);
        int32_t bound = PostgresWireUtil::read_int32(data + offset + 4);
        if (dim < 0 || int64_t(bound) + dim - 1 > INT32_MAX ||
            int64_t(bound) + dim - 1 < INT32_MIN)
            return false;
        dimensions[i] = dim;
        bounds[i] = bound;
        if (dim && count > size_t(INT32_MAX) / size_t(dim))
            return false;
        count *= size_t(dim);
    }
    if (count > (length - offset) / 4)
        return false;

    size_t elements_offset = offset;
    for (size_t i = 0; i < count; ++i) {
        if (length - offset < 4)
            return false;
        int32_t size = PostgresWireUtil::read_int32(data + offset);
        offset += 4;
        if (size == -1) {
            if (!flags)
                return false;
        } else {
            if (size < 0 || size_t(size) > length - offset)
                return false;
            offset += size_t(size);
        }
    }
    if (offset != length)
        return false;

    out.dimensions.assign(dimensions, dimensions + ndim);
    out.lower_bounds.assign(bounds, bounds + ndim);
    offset = elements_offset;
    for (size_t i = 0; i < count; ++i) {
        int32_t size = PostgresWireUtil::read_int32(data + offset);
        offset += 4;
        out.elements.append(PostgresCellView(size == -1 ? nullptr : data + offset,
                                            size == -1 ? 0 : size_t(size),
                                            out.element_oid, 1));
        if (size >= 0)
            offset += size_t(size);
    }
    return true;
}

bool space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

class TextArray {
public:
    TextArray(const PostgresCellView& cell, PostgresArray *output)
        : data_(static_cast<const char *>(cell.data())), length_(cell.length()),
          output_(output) {}

    bool parse()
    {
        skip_space();
        while (take('[')) {
            if (explicit_dims_ == max_dimensions)
                return false;
            int32_t lower, upper;
            if (!number(lower) || !take(':') || !number(upper) || !take(']'))
                return false;
            int64_t size = int64_t(upper) - lower + 1;
            if (size <= 0 || size > INT32_MAX)
                return false;
            bounds_[explicit_dims_] = lower;
            declared_[explicit_dims_++] = int32_t(size);
            skip_space();
        }
        if (explicit_dims_ && !take('='))
            return false;
        skip_space();
        if (!array(0))
            return false;
        skip_space();
        if (pos_ != length_)
            return false;
        if (dimensions_[0] == 0)
            depth_ = 0;
        if (explicit_dims_ && explicit_dims_ != depth_)
            return false;
        size_t product = depth_ ? 1 : 0;
        for (size_t i = 0; i < depth_; ++i) {
            if (explicit_dims_ && declared_[i] != dimensions_[i])
                return false;
            if (product > size_t(INT32_MAX) / size_t(dimensions_[i]))
                return false;
            product *= size_t(dimensions_[i]);
        }
        if (product != count_)
            return false;
        if (output_) {
            output_->dimensions.assign(dimensions_, dimensions_ + depth_);
            for (size_t i = 0; i < depth_; ++i)
                output_->lower_bounds.push_back(explicit_dims_ ? bounds_[i] : 1);
        }
        return true;
    }

private:
    void skip_space() { while (pos_ < length_ && space(data_[pos_])) ++pos_; }
    bool take(char c)
    {
        if (pos_ == length_ || data_[pos_] != c)
            return false;
        ++pos_;
        return true;
    }

    bool number(int32_t& out)
    {
        skip_space();
        bool negative = take('-');
        if (!negative)
            take('+');
        size_t start = pos_;
        uint32_t value = 0;
        uint32_t limit = negative ? uint32_t(INT32_MAX) + 1 : uint32_t(INT32_MAX);
        while (pos_ < length_ && data_[pos_] >= '0' && data_[pos_] <= '9') {
            unsigned digit = unsigned(data_[pos_++] - '0');
            if (value > (limit - digit) / 10)
                return false;
            value = value * 10 + digit;
        }
        if (pos_ == start)
            return false;
        out = int32_t(negative ? -int64_t(value) : int64_t(value));
        skip_space();
        return true;
    }

    bool array(size_t level)
    {
        if (level == max_dimensions || !take('{'))
            return false;
        skip_space();
        size_t size = 0;
        bool nested = pos_ < length_ && data_[pos_] == '{';
        if (!take('}')) {
            do {
                skip_space();
                if (nested) {
                    if (!array(level + 1))
                        return false;
                } else {
                    if (!element())
                        return false;
                    if (!leaf_depth_)
                        leaf_depth_ = level + 1;
                    if (leaf_depth_ != level + 1)
                        return false;
                }
                if (++size > size_t(INT32_MAX))
                    return false;
                skip_space();
                if (take('}'))
                    break;
                if (!take(','))
                    return false;
            } while (true);
        }
        if (!size && level != 0)
            return false;
        if (dimensions_[level] != -1 && dimensions_[level] != int32_t(size))
            return false;
        dimensions_[level] = int32_t(size);
        if (depth_ < level + 1)
            depth_ = level + 1;
        return true;
    }

    bool element()
    {
        bool quoted = take('"');
        bool escaped = false;
        size_t start = pos_, end = pos_;
        std::string decoded;
        if (quoted) {
            bool closed = false;
            while (pos_ < length_) {
                char c = data_[pos_++];
                if (!c)
                    return false;
                if (c == '"') {
                    closed = true;
                    break;
                }
                if (c == '\\') {
                    if (pos_ == length_ || !data_[pos_])
                        return false;
                    c = data_[pos_++];
                }
                if (output_)
                    decoded.push_back(c);
            }
            if (!closed)
                return false;
        } else {
            size_t trailing = 0;
            while (pos_ < length_ && data_[pos_] != ',' && data_[pos_] != '}') {
                char c = data_[pos_++];
                if (!c || c == '{' || c == '"')
                    return false;
                if (c == '\\') {
                    if (pos_ == length_ || !data_[pos_])
                        return false;
                    c = data_[pos_++];
                    escaped = true;
                    trailing = 0;
                } else if (space(c)) {
                    ++trailing;
                } else {
                    trailing = 0;
                }
                if (output_)
                    decoded.push_back(c);
                if (!trailing)
                    end = pos_;
            }
            if (end == start)
                return false;
            if (output_)
                decoded.resize(decoded.size() - trailing);
        }
        if (++count_ > size_t(INT32_MAX))
            return false;
        bool is_null = !quoted && !escaped && end - start == 4 &&
            (data_[start] == 'N' || data_[start] == 'n') &&
            (data_[start + 1] == 'U' || data_[start + 1] == 'u') &&
            (data_[start + 2] == 'L' || data_[start + 2] == 'l') &&
            (data_[start + 3] == 'L' || data_[start + 3] == 'l');
        if (output_)
            output_->elements.append(PostgresCellView(is_null ? nullptr : decoded.c_str(),
                                                      is_null ? 0 : decoded.size(),
                                                      output_->element_oid, 0));
        return true;
    }

    const char *data_;
    size_t length_;
    PostgresArray *output_;
    size_t pos_ = 0, count_ = 0, depth_ = 0, leaf_depth_ = 0, explicit_dims_ = 0;
    int32_t dimensions_[max_dimensions] = {-1, -1, -1, -1, -1, -1};
    int32_t bounds_[max_dimensions] = {};
    int32_t declared_[max_dimensions] = {};
};

} // namespace

bool PostgresCellView::try_get(PostgresArray& out) const
{
    if (is_null())
        return false;
    PostgresArray parsed;
    parsed.element_oid = array_element_oid(type_oid());
    if (!parsed.element_oid)
        return false;
    if (format() == 1) {
        if (!binary_array(*this, parsed))
            return false;
    } else if (format() == 0) {
        if (!TextArray(*this, nullptr).parse() || !TextArray(*this, &parsed).parse())
            return false;
    } else {
        return false;
    }
    out = std::move(parsed);
    return true;
}

} // namespace protocol
} // namespace wfpg
