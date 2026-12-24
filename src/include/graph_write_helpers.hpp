#pragma once

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "http_send.hpp"
#include <atomic>
#include <string>
#include <vector>

namespace erpl_web {

// Serialise a single DuckDB Value to a JSON-safe string fragment (no surrounding quotes for strings).
// Returns the JSON literal: "\"hello\"", "42", "3.14", "true", "null", etc.
inline std::string DuckDbValueToJsonLiteral(const duckdb::Value &v) {
    if (v.IsNull()) {
        return "null";
    }
    switch (v.type().id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
        return v.GetValue<bool>() ? "true" : "false";
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
    case duckdb::LogicalTypeId::UTINYINT:
    case duckdb::LogicalTypeId::USMALLINT:
    case duckdb::LogicalTypeId::UINTEGER:
    case duckdb::LogicalTypeId::UBIGINT:
        return v.ToString();
    case duckdb::LogicalTypeId::FLOAT:
    case duckdb::LogicalTypeId::DOUBLE:
    case duckdb::LogicalTypeId::DECIMAL:
        return v.ToString();
    default: {
        // Strings, timestamps, dates, blobs etc — serialise as JSON strings with escaping
        std::string raw = v.ToString();
        std::string escaped;
        escaped.reserve(raw.size() + 2);
        escaped += '"';
        for (char c : raw) {
            if (c == '"') {
                escaped += "\\\"";
            } else if (c == '\\') {
                escaped += "\\\\";
            } else if (c == '\n') {
                escaped += "\\n";
            } else if (c == '\r') {
                escaped += "\\r";
            } else if (c == '\t') {
                escaped += "\\t";
            } else {
                escaped += c;
            }
        }
        escaped += '"';
        return escaped;
    }
    }
}

inline std::string RowsBefore(duckdb::idx_t done, const std::string &verb)
{
    return done == 0   ? "No rows were " + verb + " before that."
           : done == 1 ? "1 row was " + verb + " before that and stays " + verb + "."
                       : std::to_string(done) + " rows were " + verb + " before that and stay " + verb + ".";
}

// Where the error of the statement cannot say it.
inline void TellEarlyEnd(const std::string &rows)
{
    duckdb::Printer::Print("The statement ended early. " + rows);
}

// In a handler: a write of many rows ended with `e` after `done` of them. Nothing takes those back, so the user has to know; and of the
// `next` ones that were on their way perhaps, too. `verb`: written, updated, deleted.
[[noreturn]] inline void ThrowAfterWriting(const std::exception &e, duckdb::idx_t done, duckdb::idx_t next = 1, const std::string &verb = "written")
{
    const bool perhaps = next > 0 && MayHaveWritten(e);
    if (done == 0 && !perhaps) {
        throw;
    }
    auto text = RowsBefore(done, verb);
    if (perhaps) {
        text += " The next " + (next == 1 ? "one" : std::to_string(next)) + " may have been " + verb + ", too.";
    }
    const auto type = duckdb::ErrorData(e).Type();
    if (type == duckdb::ExceptionType::INTERRUPT) { // DuckDB does not wait for our error, it has its own
        TellEarlyEnd(text);
        throw;
    }
    throw duckdb::Exception(type, ReasonOf(e) + "\n" + text);
}

// Counts the rows of a statement that writes to a service.
class RowsWritten
{
public:
    explicit RowsWritten(std::string verb = "written") : verb(std::move(verb)) { }

    // The statement ended without us: its source failed, or it was interrupted between two calls.
    ~RowsWritten()
    {
        if (count > 0 && !told) {
            TellEarlyEnd(RowsBefore(count, verb));
        }
    }

    template <class F>
    void One(F &&write)
    {
        Many([&] {
            try {
                write();
            } catch (const std::exception &e) {
                ThrowAfterWriting(e, count, 1, verb);
            }
            return duckdb::idx_t(1);
        });
    }

    // `write` returns how many, and has told the user if it throws.
    template <class F>
    void Many(F &&write)
    {
        try {
            count += write();
        } catch (...) {
            told = true;
            throw;
        }
    }

    duckdb::idx_t Count() const { return count; }

    // The statement has all of its rows.
    void Finish() { told = true; }

private:
    const std::string verb;
    std::atomic<duckdb::idx_t> count {0};
    std::atomic<bool> told {false};
};

// Build a SharePoint fields JSON object from one row of a DataChunk.
// Skips columns whose name is "id" (read-only system field).
// Returns e.g. {"Title":"Foo","Amount":42}
inline std::string DataChunkRowToSharePointFieldsJson(const duckdb::DataChunk &chunk,
                                                       duckdb::idx_t row,
                                                       const std::vector<std::string> &column_names)
{
    std::string json = "{";
    bool first = true;
    for (duckdb::idx_t col = 0; col < column_names.size(); col++) {
        const std::string &name = column_names[col];
        if (name == "id") {
            continue;  // read-only system field, never written
        }
        const duckdb::Value v = chunk.GetValue(col, row);
        if (!first) {
            json += ',';
        }
        first = false;
        // Escape the field name
        json += '"';
        for (char c : name) {
            if (c == '"') { json += "\\\""; }
            else if (c == '\\') { json += "\\\\"; }
            else { json += c; }
        }
        json += "\":";
        json += DuckDbValueToJsonLiteral(v);
    }
    json += '}';
    return json;
}

// Find the column index of "id" in a column name list (-1 if not found).
inline duckdb::idx_t FindIdColumnIndex(const std::vector<std::string> &column_names) {
    for (duckdb::idx_t i = 0; i < static_cast<duckdb::idx_t>(column_names.size()); i++) {
        if (column_names[i] == "id") {
            return i;
        }
    }
    return static_cast<duckdb::idx_t>(-1);
}

// Build a 2-D array of row values for the Excel "rows/add" endpoint.
// Returns e.g. {"values":[[1,"Alice",true],[2,"Bob",false]]}
inline std::string DataChunkToExcelAddRowsBody(const duckdb::DataChunk &chunk,
                                                const std::vector<std::string> &column_names)
{
    std::string json = "{\"values\":[";
    const duckdb::idx_t row_count = chunk.size();
    const duckdb::idx_t col_count = static_cast<duckdb::idx_t>(column_names.size());

    for (duckdb::idx_t row = 0; row < row_count; row++) {
        if (row > 0) { json += ','; }
        json += '[';
        for (duckdb::idx_t col = 0; col < col_count; col++) {
            if (col > 0) { json += ','; }
            json += DuckDbValueToJsonLiteral(chunk.GetValue(col, row));
        }
        json += ']';
    }
    json += "]}";
    return json;
}

} // namespace erpl_web
