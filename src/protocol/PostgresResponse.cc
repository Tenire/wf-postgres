#include "PostgresResponse.h"
#include <cstring>
#include <arpa/inet.h>
#include "PostgresStream.h"
#include "PostgresWireUtil.h"
#include <algorithm>
#include "PostgresParser.h"
#include "PostgresAuth.h"
#include "WFPostgresError.h"
#include "PostgresSSLMessage.h"

namespace wfpg {
namespace protocol {

struct PostgresResponse::CopyStream {
    CopySink sink;
    size_t limit;
    std::string frame;
    bool aborted = false;
};

void PostgresResponse::set_copy_sink(CopySink sink, size_t max_frame_bytes) {
    if (!sink) copy_stream_.reset();
    else {
        std::unique_ptr<CopyStream> stream(new CopyStream);
        stream->sink = std::move(sink);
        stream->limit = max_frame_bytes;
        copy_stream_ = std::move(stream);
    }
}

PostgresResponse::PostgresResponse()
    : cursor_(0), is_error_(false), is_startup_(false), is_copy_in_(false), is_copy_out_(false),
      backend_pid_(0), backend_secret_key_(0), transaction_state_('I'), ready_for_query_(false),
      notify_mode_(false), negotiated_protocol_version_(0), internal_error_(0) {}

PostgresResponse::~PostgresResponse() = default;
PostgresResponse::PostgresResponse(PostgresResponse&& other) noexcept
    : ::protocol::ProtocolMessage(std::move(other)),
      sets_(std::move(other.sets_)),
      copy_stream_(std::move(other.copy_stream_)),
      copy_done_(other.copy_done_),
      buf_(std::move(other.buf_)),
      cursor_(other.cursor_),
      user_(std::move(other.user_)),
      pass_(std::move(other.pass_)),
      auth_(std::move(other.auth_)),
      is_error_(other.is_error_),
      is_startup_(other.is_startup_),
      is_copy_in_(other.is_copy_in_),
      is_copy_out_(other.is_copy_out_),
      error_(std::move(other.error_)),
      backend_pid_(other.backend_pid_),
      backend_secret_key_(other.backend_secret_key_),
      backend_secret_data_(std::move(other.backend_secret_data_)),
      transaction_state_(other.transaction_state_),
      ready_for_query_(other.ready_for_query_),
      parameters_(std::move(other.parameters_)),
      notifications_(std::move(other.notifications_)),
      notices_(std::move(other.notices_)),
      notify_mode_(other.notify_mode_),
      negotiated_protocol_version_(other.negotiated_protocol_version_),
      negotiated_unsupported_options_(std::move(other.negotiated_unsupported_options_)),
      internal_error_(other.internal_error_)
{
    other.cursor_ = 0;
    other.is_error_ = false;
    other.is_startup_ = false;
    other.is_copy_in_ = false;
    other.is_copy_out_ = false;
    other.backend_pid_ = 0;
    other.backend_secret_key_ = 0;
    other.transaction_state_ = 'I';
    other.ready_for_query_ = false;
    other.internal_error_ = 0;
}

PostgresResponse& PostgresResponse::operator=(PostgresResponse&& other) noexcept {
    if (this != &other) {
        ::protocol::ProtocolMessage::operator=(std::move(other));
        sets_ = std::move(other.sets_);
        copy_stream_ = std::move(other.copy_stream_);
        copy_done_ = other.copy_done_;
        buf_ = std::move(other.buf_);
        cursor_ = other.cursor_;
        user_ = std::move(other.user_);
        pass_ = std::move(other.pass_);
        auth_ = std::move(other.auth_);
        is_error_ = other.is_error_;
        is_startup_ = other.is_startup_;
        is_copy_in_ = other.is_copy_in_;
        is_copy_out_ = other.is_copy_out_;
        error_ = std::move(other.error_);
        backend_pid_ = other.backend_pid_;
        backend_secret_key_ = other.backend_secret_key_;
        backend_secret_data_ = std::move(other.backend_secret_data_);
        transaction_state_ = other.transaction_state_;
        ready_for_query_ = other.ready_for_query_;
        parameters_ = std::move(other.parameters_);
        notifications_ = std::move(other.notifications_);
        notices_ = std::move(other.notices_);
        notify_mode_ = other.notify_mode_;
        negotiated_protocol_version_ = other.negotiated_protocol_version_;
        negotiated_unsupported_options_ = std::move(other.negotiated_unsupported_options_);
        internal_error_ = other.internal_error_;

        other.cursor_ = 0;
        other.is_error_ = false;
        other.is_startup_ = false;
        other.is_copy_in_ = false;
        other.is_copy_out_ = false;
        other.backend_pid_ = 0;
        other.backend_secret_key_ = 0;
        other.transaction_state_ = 'I';
        other.ready_for_query_ = false;
        other.internal_error_ = 0;
    }
    return *this;
}


void PostgresResponse::set_auth(const std::string& user, const std::string& pass) {
    user_ = user;
    pass_ = pass;
}

void PostgresResponse::clear_buffer() {
    if (copy_stream_) {
        std::string().swap(copy_stream_->frame);
        copy_stream_->aborted = false;
    }
    sets_.clear();
    copy_done_ = false;
    buf_.clear();
    cursor_ = 0;
    is_error_ = false;
    is_copy_in_ = false;
    is_copy_out_ = false;
    ready_for_query_ = false;
    error_ = PostgresError();
    negotiated_protocol_version_ = 0;
    negotiated_unsupported_options_.clear();
    internal_error_ = 0;
    notices_.clear();
    notifications_.clear();
    parameters_.clear();
    backend_pid_ = 0;
    backend_secret_key_ = 0;
    backend_secret_data_.clear();
    auth_.reset();
}

void PostgresResponse::set_auth_continuation(std::unique_ptr<PostgresAuth> auth) {
    auth_ = std::move(auth);
}

std::unique_ptr<PostgresAuth> PostgresResponse::take_auth_continuation() {
    return std::move(auth_);
}

bool PostgresResponse::index_result(char type, const uint8_t *payload, size_t size, size_t start) {
    const bool open = !sets_.empty() && !sets_.back().complete;
    if (type == 'T' || type == 'H') {
        if (open) return false;
        sets_.emplace_back(cursor_);
        if (type == 'T' && PostgresParser::parse_row_description(payload, size, &sets_.back().fields) < 0) {
            sets_.pop_back();
            return false;
        }
    } else if (type == 'D' || type == 'd') {
        if (!open) return false;
        sets_.back().end = cursor_;
    } else if (type == 'C' || type == 'I') {
        if (!open) sets_.emplace_back(start);
        auto& set = sets_.back();
        if (type == 'C' && PostgresParser::parse_command_complete(payload, size, &set.command) < 0) return false;
        set.complete = true;
    } else if (type == 'Z' && open && !is_error_) {
        return false;
    }
    return true;
}

int PostgresResponse::append(const void *buf, size_t *size)
{
    if (!copy_stream_) return append_buffered(buf, size);
    auto& stream = *copy_stream_;
    if (stream.aborted) {
        *size = 0;
        return 1;
    }
    auto& frame = stream.frame;
    const char *p = static_cast<const char *>(buf);
    const size_t length = *size;
    *size = 0;
    while (*size < length) {
        if (frame.size() < 5) {
            size_t n = std::min(5 - frame.size(), length - *size);
            frame.append(p + *size, n);
            *size += n;
            if (frame.size() < 5) return 0;
        }
        int32_t len = PostgresWireUtil::read_int32(reinterpret_cast<const uint8_t *>(frame.data() + 1));
        if (len < 4) return reject_stream(WFT_ERR_POSTGRES_BAD_RESPONSE, "Invalid frame length");
        bool data = frame[0] == 'd';
        size_t payload = static_cast<size_t>(len) - 4;
        if (data && (!is_copy_out_ || copy_done_))
            return reject_stream(WFT_ERR_POSTGRES_BAD_RESPONSE, "Unexpected COPY data");
        const size_t controls = std::min<size_t>(65536, size_limit);
        if ((data && payload > stream.limit) || (!data &&
                payload + 5 > controls - std::min(controls, buf_.size())))
            return reject_stream(WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE, "COPY frame limit exceeded");
        const char *data_payload = nullptr;
        if (data && frame.size() == 5 && length - *size >= payload) {
            data_payload = p + *size;
            *size += payload;
        } else {
            size_t n = std::min(payload + 5 - frame.size(), length - *size);
            frame.append(p + *size, n);
            *size += n;
            if (frame.size() < payload + 5) return 0;
            data_payload = frame.data() + 5;
        }
        if (data) {
            if (!stream.sink(data_payload, payload))
                return reject_stream(WFT_ERR_POSTGRES_STREAM_ABORTED, "COPY consumer stopped");
        } else {
            size_t used = frame.size();
            int ret = append_buffered(frame.data(), &used);
            if (ret) {
                if (internal_error_) return reject_stream(internal_error_, "Invalid COPY control response");
                std::string().swap(frame);
                return ret;
            }
        }
        frame.clear();
    }
    return 0;
}

int PostgresResponse::reject_stream(int error, const char *message) {
    if (copy_stream_) {
        copy_stream_->aborted = true;
        std::string().swap(copy_stream_->frame);
    }
    ready_for_query_ = false;
    copy_done_ = false;
    set_internal_error(error);
    set_error_fatal(message);
    return 1;
}

int PostgresResponse::append_buffered(const void *buf, size_t *size)
{
    size_t len = *size;
    if (len > size_limit - std::min(size_limit, buf_.size()))
        return reject_stream(WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE, "Response limit exceeded");
    PostgresStream stream_(buf_, cursor_);
    stream_.append(buf, len);
    bool finished = false;

    PostgresFrame frame;
    while (stream_.next_frame(&frame)) {
        if (!frame.payload) {
            is_error_ = true;
            error_.severity = "FATAL";
            error_.message = "Invalid frame length";
            set_internal_error(WFT_ERR_POSTGRES_BAD_RESPONSE);
            finished = true;
            break;
        }

        if (is_startup_ && (!frame.type || !std::strchr("RESKvNZ", frame.type))) {
            set_error_fatal("Unexpected startup message");
            set_internal_error(WFT_ERR_POSTGRES_PROTOCOL_ERROR);
            finished = true;
            break;
        }
        if (!is_startup_ && !index_result(frame.type, frame.payload, frame.payload_size, cursor_ - frame.frame_size)) {
            set_error_fatal("Invalid result set");
            set_internal_error(WFT_ERR_POSTGRES_BAD_RESPONSE);
            finished = true;
            break;
        }
        PostgresBackendEvent event = PostgresParser::parse_backend_event(frame);

        if (event.type == PG_EVENT_ERROR) {
            is_error_ = true;
            PostgresParser::parse_error_response(event.payload, event.payload_size, &error_);
            if (is_startup_) {
                finished = true;
                break;
            }
        } else if (event.type == PG_EVENT_PARAMETER_STATUS) {
            PostgresParser::parse_parameter_status(event.payload, event.payload_size, parameters_);
        } else if (event.type == PG_EVENT_NEGOTIATE_PROTOCOL) {
            PostgresParser::parse_negotiation_response(event.payload, event.payload_size, &negotiated_protocol_version_, &negotiated_unsupported_options_);
        } else if (event.type == PG_EVENT_BACKEND_KEY) {
            PostgresParser::parse_backend_key_data(event.payload, event.payload_size, &backend_pid_, &backend_secret_key_, &backend_secret_data_);
        } else if (event.type == PG_EVENT_NOTIFICATION) {
            PostgresParser::parse_notification(event.payload, event.payload_size, &notifications_);
            if (notify_mode_ && notifications_.size() > 1024)
                return reject_stream(WFT_ERR_POSTGRES_RESPONSE_TOO_LARGE, "Notification backlog exceeded");
        } else if (event.type == PG_EVENT_NOTICE) {
            PostgresError notice;
            PostgresParser::parse_error_response(event.payload, event.payload_size, &notice);
            notices_.push_back(std::move(notice));
        } else if (event.type == PG_EVENT_AUTH) {
            if (!auth_) auth_.reset(new PostgresAuth());
            PostgresAuth::Outcome outcome = auth_->process_auth_request(event.payload, event.payload_size, this);
            if (outcome != PostgresAuth::Outcome::Receive) {
                finished = true;
                break;
            }
        }
        
        if (event.type == PG_EVENT_READY) {
            PostgresParser::parse_ready_for_query(event.payload, event.payload_size, &transaction_state_);
            ready_for_query_ = event.payload_size == 1 &&
                (transaction_state_ == 'I' || transaction_state_ == 'T' || transaction_state_ == 'E');
            if (!ready_for_query_) {
                set_error_fatal("Invalid ReadyForQuery");
                set_internal_error(WFT_ERR_POSTGRES_PROTOCOL_ERROR);
            } else if (auth_ && !auth_->finish(this)) {
                ready_for_query_ = false;
            }
            finished = true;
            break;
        }

        if (event.type == PG_EVENT_COPY_IN) {
            is_copy_in_ = true;
            finished = true;
            break;
        } else if (event.type == PG_EVENT_COPY_OUT) {
            is_copy_out_ = true;
            copy_done_ = false;
            continue;
        }

        if (event.type == PG_EVENT_COPY_DONE) copy_done_ = true;
        if (event.type == PG_EVENT_COPY_DATA || event.type == PG_EVENT_COPY_DONE) {
            continue;
        }
    }
    
    if (finished || (notify_mode_ && !notifications_.empty() && !stream_.buffered_size())) {
        size_t over_read = stream_.buffered_size();
        *size = len - over_read;
        stream_.truncate_unconsumed();
        return 1; 
    }
    
    *size = len;
    return 0;
}

std::vector<std::string> PostgresResponse::get_copy_data() const {
    std::vector<std::string> row;
    if (!is_copy_out_) return row;
    
    size_t tmp_cursor = 0;
    PostgresStream s(buf_, tmp_cursor);
    PostgresFrame frame;
    
    while (s.next_frame(&frame)) {
        if (!frame.payload) return row;
        
        PostgresBackendEvent event = PostgresParser::parse_backend_event(frame);
        if (event.type == PG_EVENT_COPY_DATA) { // CopyData
            row.push_back(std::string((const char*)event.payload, event.payload_size));
        } else if (event.type == PG_EVENT_COPY_DONE || event.type == PG_EVENT_COMMAND_COMPLETE || event.type == PG_EVENT_READY) {
            break;
        }
    }
    return row;
}

int PostgresSSLResponse::append(const void *buf, size_t *size) {
    if (!*size) return 0;
    byte_ = *static_cast<const char *>(buf);
    *size = 1;
    return 1;
}

int PostgresResponse::get_warning_count() const {
    int count = 0;
    for (const auto& notice : notices_) {
        if (notice.severity == "WARNING") {
            count++;
        }
    }
    return count;
}

} // namespace protocol
} // namespace wfpg
