#include "PostgresResult.h"
#include "PostgresStream.h"
#include "PostgresWireUtil.h"
#include <limits>

namespace wfpg {
namespace protocol {

namespace {
size_t cell_size(int32_t length) {
    return length == -1 ? 0 : static_cast<size_t>(length);
}

PostgresCellView data_cell(const uint8_t *payload, int32_t length, const PostgresField& field) {
    return PostgresCellView(length == -1 ? nullptr : payload, cell_size(length), field.type_oid, field.format);
}

PostgresCellView copy_cell(const uint8_t *payload, size_t length) {
    return PostgresCellView(payload, length, PostgresOid::TEXT, 0);
}
}

PostgresCellView PostgresRowView::const_iterator::operator*() const {
    if (!field_) return copy_cell(data_, end_ - data_);
    return data_cell(data_ + 4, PostgresWireUtil::read_int32(data_), *field_);
}

PostgresRowView::const_iterator& PostgresRowView::const_iterator::operator++() {
    if (field_) {
        data_ += 4 + cell_size(PostgresWireUtil::read_int32(data_));
        ++field_;
    } else {
        data_ = nullptr;
    }
    return *this;
}

PostgresCellView PostgresRowView::at(size_t index) const {
    if (index >= size_) throw std::out_of_range("PostgreSQL row column index out of range");
    auto it = begin();
    for (size_t i = 0; i < index; ++i) ++it;
    return *it;
}

void PostgresRow::append(PostgresCellView cell) {
    const size_t offset = cell.is_null() ? std::string::npos : bytes_.size();
    if (cell.length()) bytes_.append(static_cast<const char *>(cell.data()), cell.length());
    columns_.push_back({offset, cell.length(), cell.type_oid(), cell.format()});
}

PostgresCellView PostgresRow::operator[](size_t index) const & {
    const Column& c = columns_[index];
    const char *p = c.offset == std::string::npos ? nullptr : bytes_.c_str() + c.offset;
    return PostgresCellView(p, c.length, c.oid, c.format);
}

PostgresResultCursor::PostgresResultCursor(const PostgresResponse& response)
    : response_(&response) {
    if (!response.sets_.empty()) offset_ = response.sets_.front().begin;
    else failed_ = response.is_error();
}

const std::vector<PostgresField>& PostgresResultCursor::get_fields() const {
    static const std::vector<PostgresField> empty;
    return set_ < response_->sets_.size() ? response_->sets_[set_].fields : empty;
}

const std::string& PostgresResultCursor::get_command_tag() const {
    static const std::string empty;
    return set_ < response_->sets_.size() ? response_->sets_[set_].command : empty;
}

bool PostgresResultCursor::next_result_set() {
    if (failed_ || set_ >= response_->sets_.size()) return false;
    if (set_ + 1 == response_->sets_.size()) {
        failed_ = response_->is_error();
        offset_ = response_->sets_[set_].end;
        return false;
    }
    offset_ = response_->sets_[++set_].begin;
    return true;
}

namespace {
template<class Row>
void clear_row(Row& row) {
    row.clear();
}
void clear_row(PostgresCellView& cell) {
    cell = PostgresCellView();
}
void push_cell(PostgresCellView& out, const PostgresField *, PostgresCellView cell) {
    out = cell;
}
void push_cell(std::vector<PostgresCellView>& row, const PostgresField *, PostgresCellView cell) {
    row.push_back(cell);
}
void push_cell(PostgresRow& row, const PostgresField *, PostgresCellView cell) {
    row.append(cell);
}
template<class Map>
void push_cell(Map& row, const PostgresField *field, PostgresCellView cell) {
    if (field) row.emplace(field->name, cell);
    else row.emplace("data", cell);
}

template<class ReadCell>
bool walk_cells(const uint8_t *p, const uint8_t *end, size_t count, ReadCell read_cell) {
    for (size_t i = 0; i < count; ++i) {
        if (end - p < 4) return false;
        const int32_t length = PostgresWireUtil::read_int32(p);
        p += 4;
        if (length < -1 || length > end - p) return false;
        read_cell(i, p, length);
        p += cell_size(length);
    }
    return p == end;
}
}

template<class ReadData, class ReadCopy>
PostgresFetch PostgresResultCursor::read_row(ReadData read_data, ReadCopy read_copy, bool single_cell) {
    if (failed_) return PostgresFetch::Error;
    if (set_ >= response_->sets_.size()) return PostgresFetch::End;
    const auto& set = response_->sets_[set_];
    PostgresStream stream(response_->get_buf(), set.end, offset_);
    PostgresFrame frame;
    while (stream.next_frame(&frame)) {
        if (!frame.payload) {
            failed_ = true;
            return PostgresFetch::Error;
        }
        if (frame.type == 'd') {
            read_copy(frame.payload, frame.payload_size);
            return PostgresFetch::Row;
        }
        if (frame.type != 'D') continue;
        const size_t count = set.fields.size();
        if (frame.payload_size >= 2 && PostgresWireUtil::read_uint16(frame.payload) == count &&
            count <= (frame.payload_size - 2) / 4 && (!single_cell || count == 1) &&
            read_data(frame.payload + 2, frame.payload + frame.payload_size, set.fields))
            return PostgresFetch::Row;
        failed_ = true;
        return PostgresFetch::Error;
    }
    failed_ = offset_ != set.end || !set.complete;
    return failed_ ? PostgresFetch::Error : PostgresFetch::End;
}

void PostgresResultCursor::reserve_columns(std::vector<PostgresCellView>& row, size_t count) {
    row.reserve(count);
}

void PostgresResultCursor::reserve_columns(PostgresRow& row, size_t count) {
    row.columns_.reserve(count);
}

template<class Row>
PostgresFetch PostgresResultCursor::materialize_row(Row& row, bool single_cell) {
    clear_row(row);
    return read_row(
        [&](const uint8_t *p, const uint8_t *end, const std::vector<PostgresField>& fields) {
            reserve_columns(row, fields.size());
            if (walk_cells(p, end, fields.size(), [&](size_t i, const uint8_t *payload, int32_t length) {
                    const auto& field = fields[i];
                    push_cell(row, &field, data_cell(payload, length, field));
                })) return true;
            clear_row(row);
            return false;
        },
        [&](const uint8_t *payload, size_t length) { push_cell(row, nullptr, copy_cell(payload, length)); },
        single_cell);
}

PostgresFetch PostgresResultCursor::fetch_row(PostgresRowView& row) {
    const PostgresFetch status = read_row(
        [&](const uint8_t *p, const uint8_t *end, const std::vector<PostgresField>& fields) {
            if (!walk_cells(p, end, fields.size(), [](size_t, const uint8_t *, int32_t) {})) return false;
            row = fields.empty() ? PostgresRowView() : PostgresRowView(p, end, fields.data(), fields.size());
            return true;
        },
        [&](const uint8_t *payload, size_t length) { row = PostgresRowView(payload, payload + length, nullptr, 1); });
    if (status != PostgresFetch::Row) row = PostgresRowView();
    return status;
}

PostgresFetch PostgresResultCursor::fetch_row(std::vector<PostgresCellView>& row) { return materialize_row(row); }
PostgresFetch PostgresResultCursor::fetch_row(PostgresRow& row) { return materialize_row(row); }
PostgresFetch PostgresResultCursor::fetch_row(std::map<std::string, PostgresCellView>& row) { return materialize_row(row); }
PostgresFetch PostgresResultCursor::fetch_row(std::unordered_map<std::string, PostgresCellView>& row) { return materialize_row(row); }
PostgresFetch PostgresResultCursor::fetch_cell(PostgresCellView& cell) { return materialize_row(cell, true); }

std::string PostgresResultCursor::get_command() const {
    const auto& tag = get_command_tag();
    return tag.substr(0, tag.find(' '));
}

static unsigned long long tag_number(const std::string& tag, size_t begin, size_t end) {
    unsigned long long value = 0;
    for (size_t i = begin; i < end; ++i) {
        unsigned digit = tag[i] - '0';
        if (digit > 9 || value > (std::numeric_limits<unsigned long long>::max() - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    return value;
}

unsigned long long PostgresResultCursor::get_insert_oid() const {
    const auto& tag = get_command_tag();
    if (tag.compare(0, 7, "INSERT ")) return 0;
    size_t end = tag.find(' ', 7);
    return end == std::string::npos ? 0 : tag_number(tag, 7, end);
}

unsigned long long PostgresResultCursor::get_affected_rows() const {
    const auto& tag = get_command_tag();
    size_t space = tag.rfind(' ');
    return space == std::string::npos ? 0 : tag_number(tag, space + 1, tag.size());
}

} // namespace protocol
} // namespace wfpg
