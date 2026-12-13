// With tests enabled: xmake build bench_rows && xmake run bench_rows

#include "PostgresResult.h"
#include "PostgresWireUtil.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace {
thread_local std::size_t* allocation_counter = nullptr;
}

void* operator new(std::size_t size)
{
    void* memory = std::malloc(size ? size : 1);
    if (!memory) throw std::bad_alloc();
    if (allocation_counter) ++*allocation_counter;
    return memory;
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { ::operator delete(memory); }

namespace {
using namespace wfpg::protocol;
using Clock = std::chrono::steady_clock;
using CellVector = std::vector<PostgresCellView>;

void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "bench_rows: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

void append_frame(std::string& wire, char type, const std::string& payload)
{
    wire.push_back(type);
    PostgresWireUtil::write_uint32(wire, static_cast<std::uint32_t>(4 + payload.size()));
    wire += payload;
}

char first_byte(unsigned row, unsigned column) { return 'A' + (row + 3 * column) % 26; }
char last_byte(unsigned row, unsigned column) { return 'a' + (3 * row + column) % 26; }

struct Fixture {
    const unsigned rows;
    const unsigned columns;
    const unsigned field_bytes;
    PostgresResponse response;

    Fixture(unsigned row_count, unsigned column_count, unsigned width)
        : rows(row_count), columns(column_count), field_bytes(width)
    {
        std::string wire;
        std::string payload;
        PostgresWireUtil::write_uint16(payload, columns);
        for (unsigned column = 0; column < columns; ++column) {
            PostgresWireUtil::write_string(payload, "c" + std::to_string(column));
            PostgresWireUtil::write_uint32(payload, 0); // No originating table.
            PostgresWireUtil::write_uint16(payload, 0);
            PostgresWireUtil::write_uint32(payload, PostgresOid::TEXT);
            PostgresWireUtil::write_int16(payload, -1); // Variable type length.
            PostgresWireUtil::write_int32(payload, -1); // No type modifier.
            PostgresWireUtil::write_uint16(payload, 0); // Text format.
        }
        append_frame(wire, 'T', payload);
        std::string field(field_bytes, 'x');
        for (unsigned row = 0; row < rows; ++row) {
            payload.clear();
            PostgresWireUtil::write_uint16(payload, columns);
            for (unsigned column = 0; column < columns; ++column) {
                field.front() = first_byte(row, column);
                field.back() = last_byte(row, column);
                PostgresWireUtil::write_uint32(payload, field_bytes);
                payload += field;
            }
            append_frame(wire, 'D', payload);
        }
        payload = "SELECT " + std::to_string(rows);
        payload.push_back('\0');
        append_frame(wire, 'C', payload);
        append_frame(wire, 'Z', "I");

        std::size_t size = wire.size();
        const int result = response.append_data(wire.data(), &size);
        require(result == 1 && size == wire.size() && !response.is_error() &&
                response.get_internal_error() == 0, "response fixture did not parse");
    }
};

template<class Row>
void validate(const Fixture& fixture)
{
    PostgresResultCursor cursor(fixture.response);
    Row row;
    std::string expected(fixture.field_bytes, 'x');
    for (unsigned r = 0; r < fixture.rows; ++r) {
        require(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == fixture.columns,
                "incorrect row status or column count");
        for (unsigned column = 0; column < fixture.columns; ++column) {
            const PostgresCellView cell = row[column];
            expected.front() = first_byte(r, column);
            expected.back() = last_byte(r, column);
            require(!cell.is_null() && cell.length() == expected.size() &&
                    cell.type_oid() == PostgresOid::TEXT && cell.format() == 0 &&
                    std::memcmp(cell.data(), expected.data(), expected.size()) == 0,
                    "incorrect cell contents or metadata");
        }
    }
    require(cursor.fetch_row(row) == PostgresFetch::End && row.size() == 0,
            "incorrect result-set exhaustion");
}

struct Scan {
    const char* name;
    unsigned rows;
    bool all_cells;
    bool fetch_end;
};

std::uint64_t sample(PostgresCellView cell)
{
    const auto* bytes = static_cast<const unsigned char*>(cell.data());
    const std::size_t len = cell.length();
    require(bytes && len, "cannot sample the cell");
    return len + bytes[0] + bytes[len - 1];
}

template<class Row>
std::uint64_t sample_all(const Row& row)
{
    std::uint64_t sum = 0;
    for (PostgresCellView cell : row) sum += sample(cell);
    return sum;
}

std::uint64_t sample_all(const PostgresRow& row)
{
    std::uint64_t sum = 0;
    for (std::size_t column = 0; column < row.size(); ++column) sum += sample(row[column]);
    return sum;
}

std::uint64_t expected_sum(const Fixture& fixture, const Scan& scan)
{
    std::uint64_t sum = 0;
    for (unsigned row = 0; row < scan.rows; ++row)
        for (unsigned column = 0; column < (scan.all_cells ? fixture.columns : 1); ++column)
            sum += fixture.field_bytes + first_byte(row, column) + last_byte(row, column);
    return sum;
}

template<class Row, bool Reuse>
std::uint64_t fetch_batch(std::vector<PostgresResultCursor>& cursors,
                          std::vector<Row>& outputs, const Scan& scan, unsigned columns)
{
    std::uint64_t sum = 0;
    std::size_t next = 0;
    for (auto& cursor : cursors) {
        for (unsigned r = 0; r < scan.rows; ++r) {
            Row& row = outputs[Reuse ? 0 : next++];
            require(cursor.fetch_row(row) == PostgresFetch::Row && row.size() == columns,
                    "incorrect row during measurement");
            sum += scan.all_cells ? sample_all(row) : sample(row[0]);
        }
        if (scan.fetch_end) {
            Row& row = outputs[Reuse ? 0 : next++];
            require(cursor.fetch_row(row) == PostgresFetch::End && row.size() == 0,
                    "incorrect End during measurement");
        }
    }
    return sum;
}

template<class Row, bool Reuse>
void measure(const Fixture& fixture, const Scan& scan, const char* kind)
{
    // Batch enough calls to amortize clock reads, with a smaller batch for large cells.
    const unsigned fetches_per_cursor = scan.rows + scan.fetch_end;
    const unsigned batch_target = fixture.field_bytes > 1024 ? 16 : 256;
    const unsigned cursor_count = (batch_target + fetches_per_cursor - 1) / fetches_per_cursor;
    const unsigned fetches_per_batch = cursor_count * fetches_per_cursor;
    const auto expected = expected_sum(fixture, scan) * cursor_count;
    const PostgresResultCursor start(fixture.response);
    std::vector<PostgresResultCursor> cursors;
    std::vector<Row> outputs;
    outputs.reserve(Reuse ? 1 : fetches_per_batch);
    if (Reuse) {
        outputs.resize(1);
        PostgresResultCursor warmup = start;
        require(warmup.fetch_row(outputs.front()) == PostgresFetch::Row, "warmup failed");
    }

    std::size_t allocations = 0;
    std::size_t timed_fetches = 0;
    Clock::duration elapsed = Clock::duration::zero();
    const auto deadline = Clock::now() + std::chrono::milliseconds(20);
    do {
        cursors.assign(cursor_count, start);
        if (!Reuse) outputs.resize(fetches_per_batch);

        // Count one batch separately so counter updates do not enter the timings.
        if (timed_fetches == 0) {
            allocation_counter = &allocations;
            const auto counted = fetch_batch<Row, Reuse>(cursors, outputs, scan, fixture.columns);
            allocation_counter = nullptr;
            require(counted == expected, "allocation pass checksum mismatch");
            cursors.assign(cursor_count, start);
            if (!Reuse) {
                outputs.clear();
                outputs.resize(fetches_per_batch);
            }
        }

        const auto before = Clock::now();
        const auto sum = fetch_batch<Row, Reuse>(cursors, outputs, scan, fixture.columns);
        elapsed += Clock::now() - before;
        require(sum == expected, "timed pass checksum mismatch");
        timed_fetches += fetches_per_batch;
        if (!Reuse) outputs.clear();
    } while (Clock::now() < deadline);

    const double ns = std::chrono::duration<double, std::nano>(elapsed).count();
    std::printf("%-20s %-8s %-5s %10zu %10zu %11.4f %12.1f\n",
                scan.name, kind, Reuse ? "reuse" : "fresh", timed_fetches, allocations,
                static_cast<double>(allocations) / fetches_per_batch, ns / timed_fetches);
}

template<class Row>
void measure_modes(const Fixture& fixture, const Scan& scan, const char* kind)
{
    measure<Row, false>(fixture, scan, kind);
    measure<Row, true>(fixture, scan, kind);
}

void measure_scan(const Fixture& fixture, const Scan& scan)
{
    measure_modes<CellVector>(fixture, scan, "vector");
    measure_modes<PostgresRow>(fixture, scan, "owning");
    measure_modes<PostgresRowView>(fixture, scan, "view");
}

void validate_fixture(const Fixture& fixture)
{
    validate<CellVector>(fixture);
    validate<PostgresRow>(fixture);
    validate<PostgresRowView>(fixture);
}
}

int main()
{
    const Fixture narrow(64, 3, 8);
    const Fixture wide(64, 128, 8);
    const Fixture large(8, 1, 128 * 1024);
    const Fixture one(1, 1, 8);
    validate_fixture(narrow);
    validate_fixture(wide);
    validate_fixture(large);
    validate_fixture(one);

    std::puts("First-row cases fetch one row and sample its first cell.");
    std::puts("Other scans fetch through End and sample the first or every cell in column order.");
    std::puts("Timings include raw byte samples and status checks. Counts are C++ new/new[] calls.");
    std::printf("%-20s %-8s %-5s %10s %10s %11s %12s\n",
                "scan", "output", "mode", "timed calls", "allocs/batch", "allocs/call", "ns/call");
    measure_scan(narrow, {"narrow/first-row", 1, false, false});
    measure_scan(narrow, {"narrow/first-cell", narrow.rows, false, true});
    measure_scan(narrow, {"narrow/all-cells", narrow.rows, true, true});
    measure_scan(wide, {"wide/first-row", 1, false, false});
    measure_scan(wide, {"wide/first-cell", wide.rows, false, true});
    measure_scan(wide, {"wide/all-cells", wide.rows, true, true});
    measure_scan(large, {"large/all-cells", large.rows, true, true});
    measure_scan(one, {"one-row+end", one.rows, true, true});
}
