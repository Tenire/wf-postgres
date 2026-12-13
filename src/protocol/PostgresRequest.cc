#include "PostgresRequest.h"
#include "PostgresWireUtil.h"
#include <errno.h>
#include <stdint.h>
#include "PostgresSSLMessage.h"

namespace wfpg {
namespace protocol {

namespace {

int encode_error(int error)
{
    errno = error;
    return -1;
}

bool add_wire_size(size_t& size, size_t count)
{
    if (count > static_cast<size_t>(INT32_MAX) - size)
        return false;
    size += count;
    return true;
}

bool add_buffer_size(size_t& size, size_t count)
{
    if (count > static_cast<size_t>(-1) - size)
        return false;
    size += count;
    return true;
}

bool has_nul(const std::string& value)
{
    return value.find('\0') != std::string::npos;
}

} // namespace

void PostgresRequest::set_kind(Kind kind)
{
    if (kind != Kind::Query && kind != Kind::Extended) {
        query_.clear();
        params_.clear();
        statement_name_.clear();
        portal_name_.clear();
        skip_parse_ = false;
        result_format_ = 0;
    }
    if (kind != Kind::Startup) {
        user_.clear();
        db_.clear();
        startup_params_.clear();
        protocol_version_ = 196610;
    }
    if (kind != Kind::Cancel) {
        cancel_pid_ = 0;
        cancel_secret_data_.clear();
    }
    copy_data_.clear();
    copy_overflow_ = false;
    buf_.clear();
    kind_ = kind;
}

int PostgresRequest::encode(struct iovec vectors[], int max)
{
    if (kind_ == Kind::WaitNotification) return 0;
    if (max < 1) return encode_error(EINVAL);
    switch (kind_) {
    case Kind::Query: return encode_simple_query(vectors);
    case Kind::Extended: return encode_extended_query(vectors);
    case Kind::Startup: return encode_startup(vectors);
    case Kind::Disconnect: return encode_terminate(vectors);
    case Kind::Cancel: return encode_cancel(vectors);
    case Kind::CopyData:
    case Kind::CopyDone:
    case Kind::CopyFail: return encode_copy(vectors);
    case Kind::WaitNotification: return 0;
    }
    return encode_error(EINVAL);
}

int PostgresRequest::encode_terminate(struct iovec vectors[]) {
    buf_.clear();
    buf_.reserve(5);
    buf_.push_back('X');
    PostgresWireUtil::write_uint32(buf_, 4);
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

int PostgresRequest::encode_cancel(struct iovec vectors[]) {
    size_t length = 12;
    if (!add_wire_size(length, cancel_secret_data_.size()))
        return encode_error(EOVERFLOW);
    buf_.clear();
    buf_.reserve(length);
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(length));
    PostgresWireUtil::write_uint32(buf_, 80877102);
    PostgresWireUtil::write_uint32(buf_, cancel_pid_);
    buf_.append(cancel_secret_data_);
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

bool PostgresRequest::append_copy_data(const std::string& data) {
    if (kind_ == Kind::CopyDone || kind_ == Kind::CopyFail) return false;
    if (kind_ != Kind::CopyData) set_kind(Kind::CopyData);
    size_t length = 4;
    if (copy_overflow_ || !add_wire_size(length, data.size()) ||
        length + 1 > size_limit - std::min(size_limit, buf_.size())) {
        copy_overflow_ = true;
        return false;
    }
    buf_.push_back('d');
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(length));
    buf_.append(data);
    return true;
}

bool PostgresRequest::finish_copy() {
    if (kind_ == Kind::CopyDone || kind_ == Kind::CopyFail) return false;
    if (kind_ != Kind::CopyData) set_kind(Kind::CopyData);
    kind_ = Kind::CopyDone;
    if (copy_overflow_ || 5 > size_limit - std::min(size_limit, buf_.size())) {
        copy_overflow_ = true;
        return false;
    }
    buf_.push_back('c');
    PostgresWireUtil::write_uint32(buf_, 4);
    return true;
}

int PostgresRequest::encode_copy(struct iovec vectors[]) {
    if (copy_overflow_) return encode_error(EOVERFLOW);
    if (is_copy_fail()) {
        if (has_nul(copy_data_)) return encode_error(EINVAL);
        size_t length = 5;
        if (!add_wire_size(length, copy_data_.size())) return encode_error(EOVERFLOW);
        buf_.assign(1, 'f');
        PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(length));
        buf_.append(copy_data_);
        buf_.push_back('\0');
    }
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

int PostgresRequest::encode_startup(struct iovec vectors[]) {
    if (has_nul(user_) || has_nul(db_)) return encode_error(EINVAL);
    size_t length = 15; // length, version, user key, user terminator, final terminator
    if (!add_wire_size(length, user_.size())) return encode_error(EOVERFLOW);
    if (!db_.empty() &&
        (!add_wire_size(length, 10) || !add_wire_size(length, db_.size())))
        return encode_error(EOVERFLOW);
    for (const auto& kv : startup_params_) {
        if (kv.first.empty() || has_nul(kv.first) || has_nul(kv.second))
            return encode_error(EINVAL);
        if (kv.first != "user" && kv.first != "database" &&
            (!add_wire_size(length, kv.first.size()) ||
             !add_wire_size(length, kv.second.size()) || !add_wire_size(length, 2)))
            return encode_error(EOVERFLOW);
    }
    buf_.clear();
    buf_.reserve(length);
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(length));
    PostgresWireUtil::write_uint32(buf_, protocol_version_);
    buf_.append("user", 5);
    buf_.append(user_);
    buf_.push_back('\0');

    if (!db_.empty()) {
        buf_.append("database", 9);
        buf_.append(db_);
        buf_.push_back('\0');
    }

    for (const auto& kv : startup_params_) {
        if (kv.first != "user" && kv.first != "database") {
            buf_.append(kv.first);
            buf_.push_back('\0');
            buf_.append(kv.second);
            buf_.push_back('\0');
        }
    }
    buf_.push_back('\0');
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

int PostgresRequest::encode_simple_query(struct iovec vectors[]) {
    if (has_nul(query_)) return encode_error(EINVAL);
    size_t length = 5;
    if (!add_wire_size(length, query_.size())) return encode_error(EOVERFLOW);
    buf_.clear();
    buf_.reserve(length + 1);
    buf_.push_back('Q');
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(length));
    buf_.append(query_);
    buf_.push_back('\0');
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

int PostgresRequest::encode_extended_query(struct iovec vectors[]) {
    if (has_nul(statement_name_) || has_nul(portal_name_) ||
        (!skip_parse_ && has_nul(query_)) || (result_format_ != 0 && result_format_ != 1))
        return encode_error(EINVAL);
    if (params_.size() > UINT16_MAX) return encode_error(EOVERFLOW);

    size_t parse_length = 8;
    if (!skip_parse_ &&
        (!add_wire_size(parse_length, statement_name_.size()) ||
         !add_wire_size(parse_length, query_.size()) ||
         !add_wire_size(parse_length, params_.size() * 4)))
        return encode_error(EOVERFLOW);
    size_t bind_length = 14;
    size_t desc_length = 6;
    size_t exec_length = 9;
    if (!add_wire_size(bind_length, portal_name_.size()) ||
        !add_wire_size(bind_length, statement_name_.size()) ||
        !add_wire_size(bind_length, params_.size() * 6) ||
        !add_wire_size(desc_length, portal_name_.size()) ||
        !add_wire_size(exec_length, portal_name_.size()))
        return encode_error(EOVERFLOW);
    for (const auto& param : params_) {
        if (param.format != 0 && param.format != 1) return encode_error(EINVAL);
        if (!param.is_null && !add_wire_size(bind_length, param.data.size()))
            return encode_error(EOVERFLOW);
    }
    // Three message tags and Sync, plus the optional Parse message.
    size_t total = 8;
    if (!add_buffer_size(total, bind_length) ||
        !add_buffer_size(total, desc_length) ||
        !add_buffer_size(total, exec_length) ||
        (!skip_parse_ && (!add_buffer_size(total, parse_length) ||
                         !add_buffer_size(total, 1))))
        return encode_error(EOVERFLOW);

    const uint16_t count = static_cast<uint16_t>(params_.size());
    buf_.clear();
    buf_.reserve(total);
    // 1. Parse 'P'
    if (!skip_parse_) {
        buf_.push_back('P');
        PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(parse_length));
        buf_.append(statement_name_);
        buf_.push_back('\0');
        buf_.append(query_);
        buf_.push_back('\0');
        PostgresWireUtil::write_uint16(buf_, count);
        for (const auto& param : params_)
            PostgresWireUtil::write_uint32(buf_, param.type_oid);
    }

    // 2. Bind 'B'
    buf_.push_back('B');
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(bind_length));
    buf_.append(portal_name_);
    buf_.push_back('\0');
    buf_.append(statement_name_);
    buf_.push_back('\0');

    // parameter_format_codes
    PostgresWireUtil::write_uint16(buf_, count);
    for (const auto& param : params_)
        PostgresWireUtil::write_uint16(buf_, static_cast<uint16_t>(param.format));

    // parameters
    PostgresWireUtil::write_uint16(buf_, count);
    for (const auto& param : params_) {
        if (param.is_null) {
            PostgresWireUtil::write_int32(buf_, -1);
        } else {
            PostgresWireUtil::write_int32(buf_, static_cast<int32_t>(param.data.size()));
            buf_.append(param.data);
        }
    }

    // result_format_codes
    PostgresWireUtil::write_uint16(buf_, 1); // 1 format code for all columns
    PostgresWireUtil::write_uint16(buf_, static_cast<uint16_t>(result_format_));

    // 3. Describe 'D'
    buf_.push_back('D');
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(desc_length));
    buf_.push_back('P'); // Describe Portal
    buf_.append(portal_name_);
    buf_.push_back('\0');

    // 4. Execute 'E'
    buf_.push_back('E');
    PostgresWireUtil::write_uint32(buf_, static_cast<uint32_t>(exec_length));
    buf_.append(portal_name_);
    buf_.push_back('\0');
    PostgresWireUtil::write_uint32(buf_, 0); // 0 = all rows

    // 5. Sync 'S'
    buf_.push_back('S');
    PostgresWireUtil::write_uint32(buf_, 4);
    
    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

int PostgresSSLRequest::encode(struct iovec vectors[], int max)
{
    // SSLRequest packet: length=8, code=80877103
    buf_.clear();
    PostgresWireUtil::write_uint32(buf_, 8);
    PostgresWireUtil::write_uint32(buf_, 80877103);

    vectors[0].iov_base = (void *)buf_.c_str();
    vectors[0].iov_len = buf_.size();
    return 1;
}

} // namespace protocol
} // namespace wfpg
