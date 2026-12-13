#ifndef _WF_POSTGRES_REQUEST_H_
#define _WF_POSTGRES_REQUEST_H_

#include <string>
#include <vector>
#include <map>
#include <utility>
#include "workflow/ProtocolMessage.h"
#include "PostgresTypes.h"
#include "PostgresValue.h"
namespace wfpg {
class WFPostgresConnection;
class WFPostgresTaskFactory;
namespace protocol {

class PostgresRequest : public ::protocol::ProtocolMessage
{
public:
    PostgresRequest() = default;
    virtual ~PostgresRequest() = default;

    enum class Kind {
        Query, Extended, Startup, Disconnect, Cancel,
        CopyData, CopyDone, CopyFail, WaitNotification
    };

    Kind kind() const { return kind_; }

    // Public User API
    void set_query(const std::string& query) {
        set_kind(Kind::Query);
        query_ = query;
        params_.clear();
    }
    const std::string& get_query() const { return query_; }
    void set_query(const std::string& query, const std::vector<std::string>& params) {
        set_kind(Kind::Extended);
        query_ = query;
        params_.clear();
        for (const auto& p : params) params_.push_back(PostgresParameter(p));
    }

    void set_query(const std::string& query, const std::vector<PostgresParameter>& params) {
        set_kind(Kind::Extended);
        query_ = query;
        params_ = params;
    }
    void set_query(const std::string& query, std::vector<PostgresParameter>&& params) {
        set_kind(Kind::Extended);
        query_ = query;
        params_ = std::move(params);
    }
    template <typename T, typename... Args>
    void set_query(const std::string& query, const T& first, const Args&... rest) {
        set_query(query, bind_params(first, rest...));
    }

    bool has_params() const { return kind_ == Kind::Extended; }
    const std::vector<PostgresParameter>& get_params() const { return params_; }

    void set_statement_name(const std::string& name) { statement_name_ = name; }

    void set_portal_name(const std::string& name) { portal_name_ = name; }
    const std::string& get_portal_name() const { return portal_name_; }

    void set_skip_parse(bool skip) { skip_parse_ = skip; }
    bool skip_parse() const { return skip_parse_; }

    void set_result_format(int format) { result_format_ = format; }
    int get_result_format() const { return result_format_; }

    void set_copy_data(const std::string& data, bool is_done = false) {
        set_kind(Kind::CopyData);
        if (!is_done || !data.empty()) append_copy_data(data);
        if (is_done) finish_copy();
    }
    bool append_copy_data(const std::string& data);
    bool finish_copy();
    void set_copy_fail(const std::string& error_msg) {
        set_kind(Kind::CopyFail);
        copy_data_ = error_msg;
    }

    void set_wait_notification(bool wait) {
        if (wait) set_kind(Kind::WaitNotification);
        else if (is_wait_notification()) set_kind(Kind::Query);
    }
    bool is_wait_notification() const { return kind_ == Kind::WaitNotification; }
    bool is_copy() const {
        return kind_ == Kind::CopyData || kind_ == Kind::CopyDone || kind_ == Kind::CopyFail;
    }
    bool is_copy_done() const { return kind_ == Kind::CopyDone; }
    bool is_copy_fail() const { return kind_ == Kind::CopyFail; }
    bool is_disconnect() const { return kind_ == Kind::Disconnect; }
    bool is_cancel() const { return kind_ == Kind::Cancel; }

protected:
    virtual int encode(struct iovec vectors[], int max) override;

private:
    friend class ComplexPostgresTask;
    friend class wfpg::WFPostgresConnection;
    friend class wfpg::WFPostgresTaskFactory;

    void set_kind(Kind kind);

    void set_startup(const std::string& user, const std::string& db, uint32_t version,
                     const std::map<std::string, std::string>& params) {
        set_kind(Kind::Startup);
        user_ = user;
        db_ = db;
        protocol_version_ = version;
        startup_params_ = params;
    }

    void set_disconnect() { set_kind(Kind::Disconnect); }

    void set_cancel(int32_t pid, const std::string& secret_data) {
        set_kind(Kind::Cancel);
        cancel_pid_ = pid;
        cancel_secret_data_ = secret_data;
    }

protected:
    int encode_terminate(struct iovec vectors[]);
    int encode_cancel(struct iovec vectors[]);
    int encode_copy(struct iovec vectors[]);
    int encode_startup(struct iovec vectors[]);
    int encode_simple_query(struct iovec vectors[]);
    int encode_extended_query(struct iovec vectors[]);

    std::string buf_;
    Kind kind_ = Kind::Query;
    uint32_t protocol_version_ = 196610; // Default 3.2
    std::map<std::string, std::string> startup_params_;
    int result_format_ = 0; // 0 = text, 1 = binary
    int32_t cancel_pid_ = 0;
    std::string cancel_secret_data_;
    bool skip_parse_ = false;
    std::string copy_data_;
    bool copy_overflow_ = false;
    std::string statement_name_;
    std::string portal_name_;
    std::string query_;
    std::vector<PostgresParameter> params_;
    std::string user_;
    std::string db_;
};

} // namespace protocol
} // namespace wfpg

#endif // _WF_POSTGRES_REQUEST_H_
