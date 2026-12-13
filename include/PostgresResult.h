#ifndef _WF_POSTGRES_RESULT_H_
#define _WF_POSTGRES_RESULT_H_

#include <chrono>
#include <ctime>
#include <stdexcept>
#include <unordered_map>
#include "PostgresStatus.h"

namespace wfpg {
namespace protocol {

struct PostgresArray;

// A view borrows the bytes of a response or owned row, never cursor metadata.
class PostgresCellView {
public:
    PostgresCellView() = default;
    PostgresCellView(const void *data, size_t length, int32_t oid, int16_t format)
        : data_(data), length_(length), oid_(oid), format_(format) {}

    const void *data() const { return data_; }
    size_t length() const { return length_; }
    bool is_null() const { return !data_; }
    int32_t type_oid() const { return oid_; }
    int16_t format() const { return format_; }

    bool try_get(bool& out) const;
    bool try_get(int16_t& out) const;
    bool try_get(int32_t& out) const;
    bool try_get(int64_t& out) const;
    bool try_get(uint16_t& out) const;
    bool try_get(uint32_t& out) const;
    bool try_get(uint64_t& out) const;
    bool try_get(float& out) const;
    bool try_get(double& out) const;
    // Text results retain their server spelling. Binary NUMERIC keeps decimal
    // scale; binary temporal values use ISO notation (TIMESTAMPTZ in UTC).
    bool try_get(std::string& out) const;
    bool try_get(std::vector<uint8_t>& out) const;
    bool try_get(std::chrono::system_clock::time_point& out) const;
    bool try_get(PostgresArray& out) const;

    template<class T>
    T as() const
    {
        T value;
        if (!try_get(value))
            throw std::invalid_argument(is_null() ? "Cannot convert SQL NULL" :
                                                   "Cannot convert PostgreSQL cell");
        return value;
    }

    template<class T>
    T value_or(const T& fallback) const
    {
        if (is_null())
            return fallback;
        return as<T>();
    }

    bool as_date(struct tm *out) const;
    bool as_time(struct tm *out, int *usec = nullptr) const;
    bool as_datetime(struct tm *out, int *usec = nullptr) const;

private:
    const void *data_ = nullptr;
    size_t length_ = 0;
    int32_t oid_ = 0;
    int16_t format_ = 0;
};

// Borrows bytes and field metadata from a response. Copies remain valid across
// cursor advancement and destruction while the response stays alive and unchanged.
class PostgresRowView {
public:
    class const_iterator {
    public:
        const_iterator() = default;
        PostgresCellView operator*() const;
        const_iterator& operator++();
        const_iterator operator++(int) {
            const_iterator previous = *this;
            ++*this;
            return previous;
        }
        bool operator==(const const_iterator& other) const { return data_ == other.data_; }
        bool operator!=(const const_iterator& other) const { return !(*this == other); }

    private:
        friend class PostgresRowView;
        const_iterator(const uint8_t *data, const PostgresField *field, const uint8_t *end)
            : data_(data), field_(field), end_(end) {}

        const uint8_t *data_ = nullptr;
        const PostgresField *field_ = nullptr;
        const uint8_t *end_ = nullptr;
    };

    PostgresRowView() = default;
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    // Both forms check bounds. Locating a field scans preceding wire lengths.
    PostgresCellView operator[](size_t index) const { return at(index); }
    PostgresCellView at(size_t index) const;

    const_iterator begin() const { return const_iterator(data_, fields_, end_); }
    const_iterator end() const {
        return fields_ ? const_iterator(end_, nullptr, nullptr) : const_iterator();
    }

private:
    friend class PostgresResultCursor;
    PostgresRowView(const uint8_t *data, const uint8_t *end, const PostgresField *fields, size_t size)
        : data_(data), end_(end), fields_(fields), size_(size) {}

    const uint8_t *data_ = nullptr;
    const uint8_t *end_ = nullptr;
    const PostgresField *fields_ = nullptr; // Null for the default view and synthetic COPY rows.
    size_t size_ = 0;
};

class PostgresRow {
public:
    size_t size() const { return columns_.size(); }
    void clear() { columns_.clear(); bytes_.clear(); }
    void append(PostgresCellView cell);
    PostgresCellView operator[](size_t index) const &;
    PostgresCellView operator[](size_t) const && = delete;

private:
    friend class PostgresResultCursor;
    struct Column {
        size_t offset, length;
        int32_t oid;
        int16_t format;
    };
    std::vector<Column> columns_;
    std::string bytes_;
};

struct PostgresArray {
    int32_t element_oid = 0;
    std::vector<int32_t> dimensions, lower_bounds;
    PostgresRow elements;

    size_t size() const { return elements.size(); }
    PostgresCellView operator[](size_t index) const & { return elements[index]; }
    PostgresCellView operator[](size_t) const && = delete;
};

enum class PostgresFetch { Row, End, Error };

class PostgresResultCursor {
public:
    explicit PostgresResultCursor(const PostgresResponse& response);
    PostgresResultCursor(const PostgresResponse&&) = delete;

    PostgresFetch fetch_row(std::vector<PostgresCellView>& row);
    PostgresFetch fetch_row(std::map<std::string, PostgresCellView>& row);
    PostgresFetch fetch_row(std::unordered_map<std::string, PostgresCellView>& row);
    PostgresFetch fetch_row(PostgresRow& row);

    // Fetches a borrowed row, including empty DataRows and synthetic COPY rows.
    // End and Error reset the output to a default view.
    PostgresFetch fetch_row(PostgresRowView& row);

    // Consumes one row of the current result set at the same position as fetch_row.
    // Returns Row for a single field, including SQL NULL or the synthetic field
    // of a COPY data frame. The view borrows from the response.
    // Returns End at result-set exhaustion. A zero- or multi-column DataRow or
    // malformed input causes a sticky Error. End and Error reset cell to a default view.
    PostgresFetch fetch_cell(PostgresCellView& cell);

    bool next_result_set();
    bool failed() const { return failed_; }
    int get_field_count() const { return static_cast<int>(get_fields().size()); }
    const std::vector<PostgresField>& get_fields() const;
    const std::string& get_command_tag() const;
    std::string get_command() const;
    unsigned long long get_insert_oid() const;
    unsigned long long get_affected_rows() const;

private:
    template<class ReadData, class ReadCopy>
    PostgresFetch read_row(ReadData read_data, ReadCopy read_copy, bool single_cell = false);
    template<class Row>
    PostgresFetch materialize_row(Row& row, bool single_cell = false);
    template<class Row> static void reserve_columns(Row&, size_t) {}
    static void reserve_columns(std::vector<PostgresCellView>& row, size_t count);
    static void reserve_columns(PostgresRow& row, size_t count);

    const PostgresResponse *response_;
    size_t set_ = 0;
    size_t offset_ = 0;
    bool failed_ = false;
};

class PostgresResult {
public:
    explicit PostgresResult(PostgresStatus status) : status_(std::move(status)) {}
    explicit PostgresResult(WFPostgresTask& task)
        : status_(get_status(&task)), response_(std::move(*task.get_resp())) {}
    explicit PostgresResult(PostgresResponse&& response)
        : status_(response.is_error() ? PostgresStatus::from_server_error(response.get_error())
                                      : PostgresStatus::success()),
          response_(std::move(response)) {}

    const PostgresStatus& status() const & { return status_; }
    const PostgresStatus& status() const && = delete;
    const PostgresResponse& response() const & { return response_; }
    const PostgresResponse& response() const && = delete;
    PostgresResultCursor cursor() const & { return PostgresResultCursor(response_); }
    PostgresResultCursor cursor() const && = delete;

private:
    PostgresStatus status_;
    PostgresResponse response_;
};

} // namespace protocol
} // namespace wfpg

#endif
