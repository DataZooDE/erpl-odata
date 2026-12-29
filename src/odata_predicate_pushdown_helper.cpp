#include "odata_predicate_pushdown_helper.hpp"
#include "odata_url_helpers.hpp"
#include "duckdb/common/types/time.hpp"
#include <cstdio>
#include <set>
#include "duckdb/planner/filter/optional_filter.hpp"
#include "tracing.hpp"
#include "duckdb_compat.hpp"

namespace erpl_web {

namespace {

// Renders a DuckDB constant as an OData literal for the given protocol version,
// or nullopt when the type has no literal form we can emit safely.
//
// Returning nullopt means "this value has no OData spelling", not "drop the filter".
// DuckDB does NOT keep a pushed filter as a residual above the scan - once a predicate
// becomes a TableFilter and the function advertises filter_pushdown, the optimizer removes
// it from the plan (optimizer/pushdown/pushdown_get.cpp). So every caller must either fail
// the query or be advisory by construction (optional, bloom, dynamic filters); dropping
// the comparison returns rows that do not satisfy the WHERE clause. See GitHub #153.
// Emitting a wrongly-typed literal is not safe either, because a lenient server silently
// returns a different row set.
std::optional<std::string> FormatODataLiteral(const duckdb::Value &value, ODataVersion version)
{
    if (value.IsNull()) {
        return std::nullopt;
    }

    switch (value.type().id()) {
    case duckdb::LogicalTypeId::BOOLEAN:
        return value.GetValue<bool>() ? std::string("true") : std::string("false");

    // Numeric literals are emitted bare in both versions. V2 strictly wants type
    // suffixes (L for Int64, M for Decimal, f for Single); SAP Gateway accepts
    // the bare form, so they are deliberately not emitted until validated
    // against a real Gateway system. See GitHub #64.
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::BIGINT:
    case duckdb::LogicalTypeId::HUGEINT:
    case duckdb::LogicalTypeId::UTINYINT:
    case duckdb::LogicalTypeId::USMALLINT:
    case duckdb::LogicalTypeId::UINTEGER:
    case duckdb::LogicalTypeId::UBIGINT:
    case duckdb::LogicalTypeId::UHUGEINT:
    case duckdb::LogicalTypeId::FLOAT:
    case duckdb::LogicalTypeId::DOUBLE:
    case duckdb::LogicalTypeId::DECIMAL:
        return value.ToString();

    case duckdb::LogicalTypeId::VARCHAR:
    case duckdb::LogicalTypeId::CHAR:
        return "'" + EscapeODataStringLiteral(value.ToString()) + "'";

    case duckdb::LogicalTypeId::DATE: {
        const auto rendered = value.ToString();
        if (version == ODataVersion::V2) {
            return "datetime'" + rendered + "T00:00:00'";
        }
        return rendered;
    }

    case duckdb::LogicalTypeId::TIMESTAMP: {
        // DuckDB renders "2020-01-02 03:04:05"; OData requires the ISO-8601 "T".
        auto rendered = value.ToString();
        const auto space_pos = rendered.find(' ');
        if (space_pos != std::string::npos) {
            rendered[space_pos] = 'T';
        }
        if (version == ODataVersion::V2) {
            return "datetime'" + rendered + "'";
        }
        return rendered + "Z";
    }

    case duckdb::LogicalTypeId::TIME: {
        if (version == ODataVersion::V2) {
            const auto t = value.GetValue<duckdb::dtime_t>();
            int32_t hour = 0, min = 0, sec = 0, micros = 0;
            duckdb::Time::Convert(t, hour, min, sec, micros);
            std::ostringstream oss;
            oss << "time'PT" << hour << "H" << min << "M" << sec;
            if (micros != 0) {
                char frac[8];
                snprintf(frac, sizeof(frac), "%06d", micros);
                std::string frac_s(frac);
                while (!frac_s.empty() && frac_s.back() == '0') {
                    frac_s.pop_back();
                }
                oss << "." << frac_s;
            }
            oss << "S'";
            return oss.str();
        }
        return value.ToString();
    }

    case duckdb::LogicalTypeId::UUID: {
        const auto rendered = value.ToString();
        if (version == ODataVersion::V2) {
            return "guid'" + rendered + "'";
        }
        return rendered;
    }

    default:
        // TIMESTAMP_TZ, BLOB, INTERVAL, nested types: no literal form is emitted
        // rather than risking a wrongly-typed one. The filter stays local.
        return std::nullopt;
    }
}

} // namespace

// Forward declarations for local sanitization helpers
static void EnsureJsonFormat(std::map<std::string, std::string>& params);

ODataPredicatePushdownHelper::ODataPredicatePushdownHelper(const std::vector<std::string> &all_column_names)
    : ODataPredicatePushdownHelper(all_column_names, std::vector<duckdb::LogicalType>())
{ }

ODataPredicatePushdownHelper::ODataPredicatePushdownHelper(const std::vector<std::string> &all_column_names,
                                                           const std::vector<duckdb::LogicalType> &all_column_types)
    : all_column_names(all_column_names)
    , all_column_types(all_column_types)
{
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Created predicate pushdown helper with " + std::to_string(all_column_names.size()) + " columns");
    
    // Log all available column names for debugging
    for (size_t i = 0; i < all_column_names.size(); ++i) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Column " + std::to_string(i) + ": " + all_column_names[i]);
    }
}

void ODataPredicatePushdownHelper::SetColumnSchema(const std::vector<std::string> &names,
                                                   const std::vector<duckdb::LogicalType> &types)
{
    all_column_names = names;
    all_column_types = types;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                     "Column schema refreshed: " + std::to_string(all_column_names.size()) + " names, " +
                         std::to_string(all_column_types.size()) + " types");
}

bool ODataPredicatePushdownHelper::IsNestedColumnType(duckdb::column_t schema_index) const
{
    if (schema_index >= all_column_types.size()) {
        return false;
    }

    switch (all_column_types[schema_index].id()) {
    case duckdb::LogicalTypeId::LIST:
    case duckdb::LogicalTypeId::STRUCT:
    case duckdb::LogicalTypeId::MAP:
    case duckdb::LogicalTypeId::ARRAY:
    case duckdb::LogicalTypeId::UNION:
        return true;
    default:
        return false;
    }
}

void ODataPredicatePushdownHelper::SetColumnNameResolver(ColumnNameResolver resolver)
{
    column_name_resolver = resolver;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Column name resolver set");
}

void ODataPredicatePushdownHelper::ConsumeColumnSelection(const std::vector<duckdb::column_t> &column_ids) {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Consuming column selection: " + std::to_string(column_ids.size()) + " columns");
    this->select_clause = BuildSelectClause(column_ids);
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built select clause: " + this->select_clause);
}

void ODataPredicatePushdownHelper::ConsumeFilters(duckdb::optional_ptr<duckdb::TableFilterSet> filters) {
    // Recomputed from scratch for this filter set. Leaving it set would make $top/$skip
    // suppression sticky: one untranslatable filter would keep suppressing them for every
    // later use of the same helper, even after the filters were replaced.
    has_untranslated_filter = false;

    if (filters && duckdb_compat::FilterCount(*filters) != 0) {
        std::stringstream filters_str;
        /*
        for (auto &[projected_column_idx, filter] : filters->filters) 
        {
            filters_str << "Column " << projected_column_idx << ": " << filter->DebugToString() << std::endl;
        }
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Consuming " + std::to_string(duckdb_compat::FilterCount(*filters)) + " filters: " + filters_str.str());
        */
        this->filter_clause = BuildFilterClause(filters);
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built filter clause: " + this->filter_clause);
    } else {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No filters to consume");
        this->filter_clause = "";
    }
}

void ODataPredicatePushdownHelper::ConsumeLimit(duckdb::idx_t limit) {
    if (limit > 0) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Consuming LIMIT: " + std::to_string(limit));
        this->top_clause = BuildTopClause(limit);
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built top clause: " + this->top_clause);
    } else {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No LIMIT to consume");
        this->top_clause = "";
    }
}

void ODataPredicatePushdownHelper::ConsumeOffset(duckdb::idx_t offset) {
    if (offset > 0) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Consuming OFFSET: " + std::to_string(offset));
        this->skip_clause = BuildSkipClause(offset);
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built skip clause: " + this->skip_clause);
    } else {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No OFFSET to consume");
        this->skip_clause = "";
    }
}

void ODataPredicatePushdownHelper::ConsumeExpand(const std::string& expand_clause) {
    if (!expand_clause.empty()) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Consuming expand clause: " + expand_clause);
        // Structure only -- the nested option keys get their '$', and nothing is encoded.
        // Encoding happens once, in EncodeQueryValueForOption, like every other value: a
        // clause sanitized here as well would be sanitized twice and reach the wire as
        // %2520, which is the same double-encoding #227 is about.
        auto normalized = ODataUrlCodec::normalizeExpand(expand_clause);
        if (normalized != expand_clause) {
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Normalized expand clause: " + normalized);
        }
        this->expand_clause = "$expand=" + normalized;
    } else {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No expand clause to consume");
        this->expand_clause = "";
    }
}

void ODataPredicatePushdownHelper::SetODataVersion(ODataVersion version) {
    odata_version = version;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Set OData version to: " + std::string(version == ODataVersion::V2 ? "V2" : "V4"));
}

ODataVersion ODataPredicatePushdownHelper::GetODataVersion() const {
    return odata_version;
}

void ODataPredicatePushdownHelper::EnableInlineCount(bool enable) {
    inline_count_enabled = enable;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Inline count " + std::string(enable ? "enabled" : "disabled"));
}

void ODataPredicatePushdownHelper::SetSkipToken(const std::string& token) {
    skip_token = token;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Set skip token to: " + token);
}



HttpUrl ODataPredicatePushdownHelper::ApplyFiltersToUrl(const HttpUrl &base_url) {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Applying filters to URL: " + base_url.ToString());
    
    HttpUrl result = base_url;
    std::string existing_query = result.Query();
    
    LogCurrentClauses();
    
    // Parse existing query parameters to avoid duplicates
    auto existing_params = ParseExistingQueryParameters(existing_query);
    
    EnsureJsonFormat(existing_params);

    // Apply version-specific logic
    if (odata_version == ODataVersion::V2) {
        ApplyV2SpecificLogic(existing_params);
    }
    
    // Merge all parameters and rebuild query
    MergeParametersIntoQuery(existing_params);
    
    // Rebuild final query from existing_params
    std::string new_query = RebuildQueryString(existing_params);
    
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Final query: '" + new_query + "'");
    result.Query(new_query);
    
    ERPL_TRACE_INFO("PREDICATE_PUSHDOWN", "Updated URL: " + result.ToString());
    return result;
}

void ODataPredicatePushdownHelper::LogCurrentClauses() const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Select clause: '" + select_clause + "'");
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Filter clause: '" + filter_clause + "'");
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Top clause: '" + top_clause + "'");
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Skip clause: '" + skip_clause + "'");
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Expand clause: '" + expand_clause + "'");
}

std::map<std::string, std::string> ODataPredicatePushdownHelper::ParseExistingQueryParameters(const std::string& existing_query) const {
    std::map<std::string, std::string> existing_params;
    
    if (!existing_query.empty() && existing_query != "?") {
        std::string query_str = existing_query;
        if (query_str[0] == '?') {
            query_str = query_str.substr(1);
        }
        
        std::istringstream iss(query_str);
        std::string param;
        while (std::getline(iss, param, '&')) {
            size_t pos = param.find('=');
            if (pos != std::string::npos) {
                std::string raw_key = param.substr(0, pos);
                std::string raw_value = param.substr(pos + 1);
                // Decode key/value; canonicalize key (e.g., %24filter -> $filter)
                std::string decoded_key = ODataUrlCodec::decodeQueryValue(raw_key);
                if (!decoded_key.empty() && decoded_key[0] != '$' && decoded_key.rfind("%24", 0) == 0) {
                    decoded_key = std::string("$") + decoded_key.substr(3);
                }
                if (decoded_key.rfind("%24", 0) == 0) {
                    decoded_key = std::string("$") + decoded_key.substr(3);
                }
                // Normalize known aliases to canonical keys
                if (decoded_key == "filter") decoded_key = "$filter";
                if (decoded_key == "expand") decoded_key = "$expand";
                if (decoded_key == "select") decoded_key = "$select";
                if (decoded_key == "top") decoded_key = "$top";
                if (decoded_key == "skip") decoded_key = "$skip";
                if (decoded_key == "format") decoded_key = "$format";
                if (decoded_key == "count") decoded_key = "$count";

                std::string decoded_value = ODataUrlCodec::decodeQueryValue(raw_value);
                existing_params[decoded_key] = decoded_value;
            }
        }
    }
    
    return existing_params;
}

static void EnsureJsonFormat(std::map<std::string, std::string>& params) {
    auto it = params.find("$format");
    if (it == params.end()) {
        params["$format"] = "json";
    }
}

void ODataPredicatePushdownHelper::ApplyV2SpecificLogic(std::map<std::string, std::string>& existing_params) {
    // For OData V2: if a $select is present and we have an $expand, we must also include
    // the expanded navigation properties in $select or many services omit them from the payload.
    // This differs from V4 where $expand is sufficient.
    if (select_clause.empty()) {
        return;
    }
    
    std::string expand_list = GetEffectiveExpandList(existing_params);
    if (expand_list.empty()) {
        return;
    }
    
    std::string select_fields = ExtractSelectFields();
    std::set<std::string> selected = ParseSelectedFields(select_fields);
    std::vector<std::string> missing_nav_props = FindMissingNavigationProperties(expand_list, selected);
    
    if (!missing_nav_props.empty()) {
        AugmentSelectClauseWithNavigationProperties(select_fields, missing_nav_props);
    }
}

std::string ODataPredicatePushdownHelper::GetEffectiveExpandList(const std::map<std::string, std::string>& existing_params) const {
    std::string expand_list;
    
    if (!expand_clause.empty()) {
        // expand_clause is of the form "$expand=..."
        auto pos = expand_clause.find('=');
        if (pos != std::string::npos && pos + 1 < expand_clause.size()) {
            expand_list = expand_clause.substr(pos + 1);
        }
    } else {
        auto it = existing_params.find("$expand");
        if (it != existing_params.end()) {
            expand_list = it->second;
        }
    }
    
    return expand_list;
}

std::string ODataPredicatePushdownHelper::ExtractSelectFields() const {
    std::string select_fields;
    auto pos = select_clause.find('=');
    if (pos != std::string::npos && pos + 1 < select_clause.size()) {
        select_fields = select_clause.substr(pos + 1);
    }
    return select_fields;
}

std::set<std::string> ODataPredicatePushdownHelper::ParseSelectedFields(const std::string& select_fields) const {
    std::set<std::string> selected;
    
    if (!select_fields.empty()) {
        std::istringstream ss(select_fields);
        std::string item;
        while (std::getline(ss, item, ',')) {
            // trim spaces
            size_t start = item.find_first_not_of(' ');
            size_t end = item.find_last_not_of(' ');
            if (start == std::string::npos) continue;
            selected.insert(item.substr(start, end - start + 1));
        }
    }
    
    return selected;
}

std::vector<std::string> ODataPredicatePushdownHelper::FindMissingNavigationProperties(
    const std::string& expand_list, 
    const std::set<std::string>& selected) const {
    
    std::vector<std::string> to_append;
    
    std::istringstream ss(expand_list);
    std::string exp;
    while (std::getline(ss, exp, ',')) {
        // trim
        size_t start = exp.find_first_not_of(' ');
        size_t end = exp.find_last_not_of(' ');
        if (start == std::string::npos) continue;
        
        std::string nav = exp.substr(start, end - start + 1);
        // Stop at '(' (options) and '/' (nested path)
        size_t paren = nav.find('(');
        if (paren != std::string::npos) nav = nav.substr(0, paren);
        size_t slash = nav.find('/');
        if (slash != std::string::npos) nav = nav.substr(0, slash);
        
        if (!nav.empty() && selected.find(nav) == selected.end()) {
            to_append.push_back(nav);
        }
    }
    
    return to_append;
}

void ODataPredicatePushdownHelper::AugmentSelectClauseWithNavigationProperties(
    const std::string& select_fields, 
    const std::vector<std::string>& missing_nav_props) {
    
    std::ostringstream rebuilt;
    rebuilt << "$select=" << select_fields;
    
    for (auto &nav : missing_nav_props) {
        if (!select_fields.empty()) {
            rebuilt << "," << nav;
        } else {
            // In case select_fields was empty after parsing, still handle correctly
            rebuilt << nav;
        }
    }
    
    select_clause = rebuilt.str();
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Augmented V2 $select with expanded nav props: " + select_clause);
}

void ODataPredicatePushdownHelper::MergeParametersIntoQuery(std::map<std::string, std::string>& existing_params) {
    // Merge/overwrite parameters from our generated clauses into existing_params,
    // then rebuild the query string. This avoids duplicates (e.g., $top twice).
    auto upsert_param = [&](const std::string &clause, bool overwrite_always) {
        if (clause.empty()) return;
        auto pos = clause.find('=');
        if (pos == std::string::npos || pos + 1 >= clause.size()) return;
        std::string key = clause.substr(0, pos);
        std::string value = clause.substr(pos + 1);
        if (overwrite_always || existing_params.find(key) == existing_params.end()) {
            existing_params[key] = value;
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", std::string("Set param '") + key + "' = '" + value + "'");
        } else {
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", std::string("Keeping existing param '") + key + "' = '" + existing_params[key] + "'");
        }
    };

    // $select: overwrite to latest selection
    upsert_param(select_clause, true);
    // $filter: the caller's own and DuckDB's must both hold. DuckDB does not check again what it has pushed.
    const auto own_filter = existing_params.find("$filter");
    if (own_filter != existing_params.end() && !own_filter->second.empty() && !filter_clause.empty()) {
        own_filter->second = "(" + own_filter->second + ") and (" + filter_clause.substr(filter_clause.find('=') + 1) + ")";
    } else {
        upsert_param(filter_clause, true);
    }
    // $top/$skip: overwrite to latest, but only when every filter reached the server.
    // Pushing a row limit over a result the server did not filter returns too few rows.
    if (has_untranslated_filter) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                         "Not pushing $top/$skip: a filter is being applied locally, so a "
                         "server-side row limit would truncate the unfiltered result");
    } else {
        upsert_param(top_clause, true);
        upsert_param(skip_clause, true);
    }
    // $expand: only set if not already present (respect explicit URL expand)
    upsert_param(expand_clause, false);
    // v2-specific inline count and skip token: overwrite
    {
        auto inline_count = InlineCountClause();
        upsert_param(inline_count, true);
        auto skip_token = SkipTokenClause();
        upsert_param(skip_token, true);
    }
}

std::string ODataPredicatePushdownHelper::RebuildQueryString(const std::map<std::string, std::string>& existing_params) const {
    if (existing_params.empty()) {
        return "";
    }
    
    std::ostringstream oss;
    oss << "?";
    bool first = true;
    for (const auto &kv : existing_params) {
        if (!first) oss << "&";
        first = false;
        oss << kv.first << "=" << ODataUrlCodec::encodeQueryValueForOption(kv.first, kv.second);
    }
    return oss.str();
}

std::string ODataPredicatePushdownHelper::BuildSelectClause(const std::vector<duckdb::column_t> &column_ids) const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Building select clause for " + std::to_string(column_ids.size()) + " columns");
    
    if (column_ids.empty()) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No columns selected, returning empty select clause");
        return "";
    }

    // Count non-rowid columns
    size_t non_rowid_count = 0;
    for (size_t i = 0; i < column_ids.size(); ++i) {
        if (!duckdb::IsRowIdColumnId(column_ids[i])) {
            non_rowid_count++;
        }
    }

    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Non-rowid columns: " + std::to_string(non_rowid_count) + " out of " + std::to_string(all_column_names.size()));

    // If all available columns are selected, skip the $select parameter
    // This allows the OData service to return all data without column restrictions
    if (non_rowid_count == all_column_names.size()) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "All columns selected, skipping $select parameter");
        return "";
    }

    // Skip $select entirely when any requested column is a nested (collection or
    // complex) property. Many services reject such properties inside $select, and
    // OData v2 in particular has no portable syntax for projecting into them.
    //
    // This used to be a hard-coded list of TripPin demo property names
    // ("Emails", "AddressInfo", "HomeAddress", "Features") matched by PREFIX,
    // which silently disabled projection pushdown for any real service with a
    // scalar column merely starting with one of those words (GitHub #86).
    // The DuckDB LogicalType is the accurate signal the name match approximated.
    for (size_t i = 0; i < column_ids.size(); ++i) {
        if (duckdb::IsRowIdColumnId(column_ids[i])) {
            continue;
        }

        if (IsNestedColumnType(column_ids[i])) {
            const std::string field_name = (column_ids[i] < all_column_names.size())
                                               ? all_column_names[column_ids[i]]
                                               : std::string("<unknown>");
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                             "Nested column type detected: " + field_name + " (" +
                                 all_column_types[column_ids[i]].ToString() +
                                 "), skipping $select to avoid OData errors");
            return "";
        }
    }

    std::stringstream select_clause;
    std::set<std::string> unique_fields; // Use set to avoid duplicates

    size_t output_pos = 0;
    for (size_t i = 0; i < column_ids.size(); ++i) {
        if (duckdb::IsRowIdColumnId(column_ids[i])) {
            continue;
        }

        // `column_ids` passed to ConsumeColumnSelection are full-schema indices (even when
        // filter_prune=true reorders/shrinks output columns relative to scan_column_ids_).
        // Index `all_column_names` directly rather than going through the filter-index resolver.
        std::string field_name;
        if (column_ids[i] < all_column_names.size()) {
            field_name = all_column_names[column_ids[i]];
        } else if (column_name_resolver) {
            field_name = column_name_resolver(output_pos);
            if (field_name.empty()) {
                ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN", "Column name resolver returned empty string for output pos " + std::to_string(output_pos));
                output_pos++;
                continue;
            }
        } else {
            output_pos++;
            continue;
        }
        
        // For OData $select, we need to use the base field name (before any path expressions)
        // Complex expressions like AddressInfo[1].City."Name" should use AddressInfo in $select
        // but the full expression will be evaluated by the JSON path evaluator
        size_t pos = field_name.find_first_of(".[\"");
        if (pos != std::string::npos) {
            field_name = field_name.substr(0, pos);
        }
        
        // Only add if not already present
        if (unique_fields.find(field_name) == unique_fields.end()) {
            if (!unique_fields.empty()) {
                select_clause << ",";
            }
            select_clause << field_name;
            unique_fields.insert(field_name);
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Added field to select: " + field_name);
        }
        output_pos++;
    }

    if (select_clause.str().empty()) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No valid fields for select, returning empty clause");
        return "";
    }

    std::string result = "$select=" + select_clause.str();
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built select clause: " + result);
    return result;
}

std::string ODataPredicatePushdownHelper::BuildFilterClause(duckdb::optional_ptr<duckdb::TableFilterSet> filters) {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Building filter clause");
    
    if (!filters || duckdb_compat::FilterCount(*filters) == 0) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No filters provided, returning empty filter clause");
        return "";
    }

    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Processing " + std::to_string(duckdb_compat::FilterCount(*filters)) + " filters");
    
    std::stringstream filter_clause;
    std::vector<std::string> valid_filters;
    
    // First pass: collect all valid filters
    duckdb_compat::ForEachFilter(*filters, [&](duckdb::idx_t filter_index, const duckdb::TableFilter &filter) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", duckdb::StringUtil::Format("Processing filter for DuckDB column index: %d", filter_index));
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", duckdb::StringUtil::Format("Total columns available: %d", all_column_names.size()));
        
        // Use column name resolver if available, otherwise fall back to direct indexing
        std::string column_name;
        if (column_name_resolver) {
            column_name = column_name_resolver(filter_index);
            if (column_name.empty()) {
                // Skipping loses the predicate entirely: DuckDB pushed it here and removed
                // it from the plan, so nothing re-applies it and the scan returns rows that
                // do not satisfy the WHERE clause. See GitHub #153.
                ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN", "Column name resolver returned empty string for index " + std::to_string(filter_index));
                // NotImplementedException, not InternalException: DuckDB treats
                // ExceptionType::INTERNAL as fatal and calls ValidChecker::Invalidate on the
                // whole database instance, so a single query with an unresolvable filter
                // column would take down every later statement on that connection. Failing
                // the statement is right; failing the instance is not.
                throw duckdb::NotImplementedException(
                    "OData pushdown could not resolve a column name for filter index " +
                    std::to_string(filter_index) +
                    "; refusing to drop the filter, which would return rows that do not match "
                    "the query");
            }
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Column name resolver mapped index " + std::to_string(filter_index) + " to: " + column_name);
        } else {
            // Fallback to direct indexing (for backward compatibility)
            duckdb::idx_t column_index = filter_index;
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No column name resolver, using direct index: " + std::to_string(column_index));
            
            if (column_index >= all_column_names.size()) {
                // As above: dropping the filter silently widens the result.
                ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN", "Column index " + std::to_string(column_index) + " is out of bounds for column names array");
                // See the note above on why this is not an InternalException.
                throw duckdb::NotImplementedException(
                    "OData pushdown got a filter for column index " + std::to_string(column_index) +
                    ", but the scan has only " + std::to_string(all_column_names.size()) +
                    " columns; refusing to drop the filter, which would return rows that do not "
                    "match the query");
            }
            
            column_name = all_column_names[column_index];
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Direct mapping: column index " + std::to_string(column_index) + " maps to column name: " + column_name);
        }
        
        std::string translated_filter = TranslateFilter(filter, column_name);
        if (!translated_filter.empty()) {
            valid_filters.push_back(translated_filter);
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Valid filter: " + translated_filter);
        } else {
            // The filter stays with DuckDB. Record that, so $top/$skip are not pushed
            // on top of a result the server has not filtered. See the member comment.
            has_untranslated_filter = true;
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Filter translation resulted in empty string for column: " + column_name);
        }
    });
    
    // If no valid filters, return empty string
    if (valid_filters.empty()) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "No valid filters found, returning empty filter clause");
        return "";
    }
    
    // Build the filter clause with valid filters
    filter_clause << "$filter=";
    for (size_t i = 0; i < valid_filters.size(); ++i) {
        if (i > 0) {
            filter_clause << " and ";
        }
        filter_clause << valid_filters[i];
    }
    
    std::string result = filter_clause.str();

    // Deliberately NOT encoded here. Every value in the parameter map is decoded
    // plaintext, and RebuildQueryString encodes each one exactly once on the way out.
    // Encoding in both places is what produced %2520 after a redirect, and the
    // workarounds for that ("keep the existing $filter") then dropped pushed-down
    // filters instead. See GitHub #227.
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built filter clause: " + result);
    return result;
}

std::string ODataPredicatePushdownHelper::BuildTopClause(duckdb::idx_t limit) const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Building top clause for limit: " + std::to_string(limit));
    
    if (limit <= 0) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Invalid limit, returning empty top clause");
        return "";
    }
    
    std::string result = "$top=" + std::to_string(limit);
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built top clause: " + result);
    return result;
}

std::string ODataPredicatePushdownHelper::BuildSkipClause(duckdb::idx_t offset) const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Building skip clause for offset: " + std::to_string(offset));
    
    if (offset <= 0) {
        ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Invalid offset, returning empty skip clause");
        return "";
    }
    
    std::string result = "$skip=" + std::to_string(offset);
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Built skip clause: " + result);
    return result;
}

std::string ODataPredicatePushdownHelper::InlineCountClause() const {
    if (!inline_count_enabled) {
        return "";
    }
    
    if (odata_version == ODataVersion::V2) {
        // OData v2: $inlinecount=allpages
        return "$inlinecount=allpages";
    } else {
        // OData v4: $count=true
        return "$count=true";
    }
}

std::string ODataPredicatePushdownHelper::SkipTokenClause() const {
    if (!skip_token.has_value()) {
        return "";
    }
    
    if (odata_version == ODataVersion::V2) {
        // OData v2: $skiptoken=value
        return "$skiptoken=" + skip_token.value();
    } else {
        // OData v4: $skip=value (or use @odata.nextLink)
        return "$skip=" + skip_token.value();
    }
}

namespace {
// DuckDB 2.0 joins what a query requires and its own hints, such as the bound of a Top-N, with "and" into one filter. The parts that
// are required, or nothing if there is no hint among them. DuckDB 1.5 has filters of their own for hints.
template <class EXPRESSION_FILTER>
auto RequiredParts(const duckdb::TableFilter &filter, int)
    -> decltype(EXPRESSION_FILTER::IsOptionalExpression(*filter.Cast<EXPRESSION_FILTER>().expr), std::vector<duckdb::unique_ptr<duckdb::TableFilter>>()) {
    std::vector<duckdb::unique_ptr<duckdb::TableFilter>> required;
    if (filter.filter_type != duckdb::TableFilterType::EXPRESSION_FILTER) {
        return required;
    }
    const auto &expression = *filter.Cast<EXPRESSION_FILTER>().expr;
    if (expression.GetExpressionType() != duckdb::ExpressionType::CONJUNCTION_AND) {
        return required;
    }
    bool hint = false;
    for (const auto &child : duckdb_compat::Children(expression.template Cast<duckdb::BoundConjunctionExpression>())) {
        if (EXPRESSION_FILTER::IsOptionalExpression(*child)) {
            hint = true;
        } else {
            required.push_back(duckdb::make_uniq<EXPRESSION_FILTER>(child->Copy()));
        }
    }
    if (!hint) {
        required.clear();
    }
    return required;
}
template <class EXPRESSION_FILTER>
std::vector<duckdb::unique_ptr<duckdb::TableFilter>> RequiredParts(const duckdb::TableFilter &, long) {
    return {};
}

// DuckDB 2.0 wraps selectivity-based IN filters as optional(col IN (...)). Unwrap the
// optional wrapper ONLY when the inner expression is a plain COMPARE_IN over constant
// values (never dynamic/bloom/internal functions), so selective IN lists push to SAP $filter.
template <class EXPRESSION_FILTER>
auto TryUnwrapOptionalInExpression(const duckdb::TableFilter &filter, int)
    -> decltype(EXPRESSION_FILTER::GetOptionalFilterChild(*filter.Cast<EXPRESSION_FILTER>().expr),
                std::optional<std::pair<duckdb::unique_ptr<duckdb::TableFilter>, bool>>()) {
    if (filter.filter_type != duckdb::TableFilterType::EXPRESSION_FILTER) {
        return std::nullopt;
    }
    const duckdb::Expression *cur = filter.Cast<EXPRESSION_FILTER>().expr.get();
    bool unwrapped = false;
    while (cur != nullptr) {
        auto child = EXPRESSION_FILTER::GetOptionalFilterChild(*cur);
        if (!child) {
            break;
        }
        unwrapped = true;
        cur = child.get();
    }
    if (!unwrapped || cur == nullptr) {
        return std::nullopt;
    }
    if (cur->GetExpressionClass() == duckdb::ExpressionClass::BOUND_OPERATOR &&
        cur->GetExpressionType() == duckdb::ExpressionType::COMPARE_IN) {
        const auto &op = cur->template Cast<duckdb::BoundOperatorExpression>();
        const auto &children = duckdb_compat::Children(op);
        if (children.size() > 1 && EXPRESSION_FILTER::IsSimpleFilterColumnRef(*children[0])) {
            bool all_const = true;
            for (size_t i = 1; i < children.size(); ++i) {
                if (children[i]->GetExpressionClass() != duckdb::ExpressionClass::BOUND_CONSTANT) {
                    all_const = false;
                    break;
                }
            }
            if (all_const) {
                return std::make_pair(duckdb::make_uniq<EXPRESSION_FILTER>(cur->Copy()), true);
            }
        }
    }
    return std::nullopt;
}
template <class EXPRESSION_FILTER>
std::optional<std::pair<duckdb::unique_ptr<duckdb::TableFilter>, bool>>
TryUnwrapOptionalInExpression(const duckdb::TableFilter &, long) {
    return std::nullopt;
}
} // namespace

std::string ODataPredicatePushdownHelper::TranslateFilter(const duckdb::TableFilter &filter, const std::string &column_name) const {
    bool complete = true;
    return TranslateFilterStrict(filter, column_name, complete);
}

std::string ODataPredicatePushdownHelper::TranslateFilterStrict(const duckdb::TableFilter &filter, const std::string &column_name, bool &complete) const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Translating filter for column '" + column_name + "' with filter type: " + std::to_string(static_cast<int>(filter.filter_type)));

    // DuckDB 2.0 represents Top-N's advisory filters and selectivity-optional IN filters as
    // optional expressions. Safely unwrap plain `optional: (col IN (...))` over constants;
    // keep all other optional expressions skipped (they are not required for correctness).
    if (duckdb_compat::IsOptionalExpressionFilter(filter)) {
        auto unwrapped_in = TryUnwrapOptionalInExpression<duckdb::ExpressionFilter>(filter, 0);
        if (unwrapped_in.has_value()) {
            try {
                bool inner_complete = true;
                auto res = TranslateFilterStrict(*unwrapped_in->first, column_name, inner_complete);
                if (!inner_complete || res.empty()) {
                    complete = false;
                }
                return res;
            } catch (const duckdb::NotImplementedException &) {
                complete = false;
                // Advisory filter only (DuckDB keeps the residual check above the scan).
                return "";
            }
        }
        complete = false;
        return "";
    }
    const auto required = RequiredParts<duckdb::ExpressionFilter>(filter, 0);
    if (!required.empty()) {
        // An optional conjunct was stripped from this AND expression.
        complete = false;
        std::string combined;
        for (const auto &part : required) {
            bool child_complete = true;
            const auto translated = TranslateFilterStrict(*part, column_name, child_complete);
            if (!child_complete || translated.empty()) {
                complete = false;
            }
            if (!translated.empty()) {
                combined += (combined.empty() ? "(" : " and ") + translated;
            }
        }
        return combined.empty() ? combined : combined + ")";
    }
    if (auto expression = duckdb_compat::SimpleExpressionTree(filter)) {
        auto render = [&](const auto &self, const duckdb_compat::FilterExpressionNode &node) -> std::string {
            if (node.kind == duckdb_compat::FilterExpressionNode::Kind::COMPARISON) {
                return TranslateConstantComparison(node.constant, node.comparison_type, column_name);
            }
            if (node.kind == duckdb_compat::FilterExpressionNode::Kind::IS_NULL) {
                return column_name + " eq null";
            }
            if (node.kind == duckdb_compat::FilterExpressionNode::Kind::IS_NOT_NULL) {
                return column_name + " ne null";
            }
            const char *separator = node.kind == duckdb_compat::FilterExpressionNode::Kind::CONJUNCTION_AND
                                        ? " and " : " or ";
            std::string combined = "(";
            for (duckdb::idx_t index = 0; index < node.children.size(); index++) {
                if (index) {
                    combined += separator;
                }
                combined += self(self, node.children[index]);
            }
            return combined + ")";
        };
        return render(render, *expression);
    }
    
    if (duckdb_compat::FilterKind::BLOOM_FILTER &&
        filter.filter_type == *duckdb_compat::FilterKind::BLOOM_FILTER) {
        // Bloom is an advisory join pre-filter and may be omitted safely (not complete for $top).
        complete = false;
        return "";
    }

    std::string result;
    switch (filter.filter_type) {
        case duckdb_compat::FilterKind::CONSTANT_COMPARISON:
            {
                const auto &constant_filter = filter.Cast<duckdb_compat::ConstantFilter>();
                result = TranslateConstantComparison(constant_filter.constant, constant_filter.comparison_type,
                                                     column_name);
            }
            break;
        case duckdb_compat::FilterKind::IS_NULL:
            result = column_name + " eq null";
            break;
        case duckdb_compat::FilterKind::IS_NOT_NULL:
            result = column_name + " ne null";
            break;
        case duckdb_compat::FilterKind::CONJUNCTION_AND: {
            const auto &conj = filter.Cast<duckdb_compat::ConjunctionAndFilter>();
            std::vector<std::string> translated;
            translated.reserve(conj.child_filters.size());
            for (const auto &child : conj.child_filters) {
                bool child_complete = true;
                auto child_filter = TranslateFilterStrict(*child, column_name, child_complete);
                if (!child_complete || child_filter.empty()) {
                    complete = false;
                }
                if (!child_filter.empty()) {
                    translated.push_back(std::move(child_filter));
                }
            }
            if (translated.empty()) {
                result = "";
            } else {
                std::stringstream ss;
                ss << "(";
                for (idx_t i = 0; i < translated.size(); ++i) {
                    if (i > 0) ss << " and ";
                    ss << translated[i];
                }
                ss << ")";
                result = ss.str();
            }
            break;
        }
        case duckdb_compat::FilterKind::CONJUNCTION_OR: {
            const auto &conj = filter.Cast<duckdb_compat::ConjunctionOrFilter>();
            std::vector<std::string> translated;
            translated.reserve(conj.child_filters.size());
            for (const auto &child : conj.child_filters) {
                bool child_complete = true;
                auto child_filter = TranslateFilterStrict(*child, column_name, child_complete);
                if (!child_complete) {
                    // Record incompleteness so $top is withheld, but DO NOT discard a
                    // non-empty required predicate inside the disjunction (e.g.
                    // OR(AND(required, optional_bloom), required)).
                    complete = false;
                }
                if (child_filter.empty()) {
                    complete = false;
                    result = "";
                    translated.clear();
                    break;
                }
                translated.push_back(std::move(child_filter));
            }
            if (!translated.empty()) {
                std::stringstream ss;
                ss << "(";
                for (idx_t i = 0; i < translated.size(); ++i) {
                    if (i > 0) ss << " or ";
                    ss << translated[i];
                }
                ss << ")";
                result = ss.str();
            }
            break;
        }
        case duckdb_compat::FilterKind::OPTIONAL_FILTER:
            try {
                bool child_complete = true;
                result = TranslateFilterStrict(*filter.Cast<duckdb_compat::OptionalFilter>().child_filter, column_name, child_complete);
                if (!child_complete || result.empty()) {
                    complete = false;
                }
            } catch (const duckdb::NotImplementedException &) {
                ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                                 "Optional filter on column '" + column_name +
                                 "' has no OData translation; skipping it (it is not required for correctness)");
                complete = false;
                result = "";
            }
            break;
        case duckdb_compat::FilterKind::DYNAMIC_FILTER: {
            auto &filter_data = *filter.Cast<duckdb_compat::DynamicFilter>().filter_data;
            std::lock_guard<typename std::decay<decltype(filter_data.lock)>::type> filter_guard(filter_data.lock);
            auto snapshot = duckdb_compat::DynamicSnapshot(filter_data);
            if (!snapshot) {
                ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                                 "Dynamic filter for column '" + column_name +
                                 "' is not initialized yet; not pushing it down");
                complete = false;
                result = "";
                break;
            }
            try {
                result = TranslateConstantComparison(snapshot->second, snapshot->first, column_name);
            } catch (const duckdb::NotImplementedException &) {
                ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                                 "Dynamic filter on column '" + column_name +
                                 "' has no OData translation; skipping it (it is not required "
                                 "for correctness)");
                complete = false;
                result = "";
            }
            break;
        }
        case duckdb_compat::FilterKind::IN_FILTER:
            result = TranslateInFilter(filter.Cast<duckdb_compat::InFilter>(), column_name);
            break;
        default:
            std::stringstream error;
            auto filter_str = duckdb_compat::FilterToString(filter, column_name);
            auto filter_type_name = typeid(filter).name();
            error << "Unsupported filter type for OData translation: '" << filter_str << "'"
                  << " (" << filter_type_name << ")";
            ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN", "Unsupported filter type: " + std::string(filter_type_name));
            throw duckdb::NotImplementedException(error.str());
    }
    
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Translated filter result: '" + result + "'");
    if (result.empty()) {
        complete = false;
    }
    return result;
}

std::string ODataPredicatePushdownHelper::TranslateConstantComparison(const duckdb::Value &constant, duckdb::ExpressionType comparison_type, const std::string &column_name) const {
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Translating constant comparison for column '" + column_name + "'");
    
    // Validate the filter value to ensure it makes sense for OData
    std::string constant_value = constant.ToString();
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Constant value: '" + constant_value + "' (type: " + constant.type().ToString() + ")");
    
    // Nothing is skipped here on the grounds of the value alone. DuckDB removes a
    // predicate from the plan once it becomes a TableFilter and the function advertises
    // filter_pushdown, so no residual filter re-applies what we drop: skipping means
    // returning rows that do not satisfy the query's WHERE clause. An empty string is a
    // perfectly good OData literal ("Col eq ''", which SAP Gateway answers correctly),
    // and an over-long literal is the service's business - a rejection from the server is
    // loud, unlike a silently wrong answer. See GitHub #153.
    
    std::stringstream result;
    result << column_name << " ";

    std::string comparison_operator;
    switch (comparison_type) {
        case duckdb::ExpressionType::COMPARE_EQUAL:
            comparison_operator = "eq";
            break;
        case duckdb::ExpressionType::COMPARE_NOTEQUAL:
            comparison_operator = "ne";
            break;
        case duckdb::ExpressionType::COMPARE_LESSTHAN:
            comparison_operator = "lt";
            break;
        case duckdb::ExpressionType::COMPARE_LESSTHANOREQUALTO:
            comparison_operator = "le";
            break;
        case duckdb::ExpressionType::COMPARE_GREATERTHAN:
            comparison_operator = "gt";
            break;
        case duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO:
            comparison_operator = "ge";
            break;
        default:
            // Skipping would silently widen the result set (see above), so fail instead.
            ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN", "Unsupported comparison type for column: " + column_name);
            throw duckdb::NotImplementedException(
                "OData pushdown cannot express the comparison used on column '" + column_name +
                "'. Please open an issue at https://github.com/DataZooDE/erpl-odata/issues");
    }
    
    result << comparison_operator;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Using comparison operator: " + comparison_operator);

    // Render the constant as a version-appropriate OData literal. A type with no safe
    // literal form cannot be pushed and cannot be left to DuckDB either, because the
    // predicate is no longer in the plan - so the query fails rather than answering with
    // rows that do not match it.
    const auto literal = FormatODataLiteral(constant, odata_version);
    if (!literal.has_value()) {
        ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN",
                         "No OData literal form for type " + constant.type().ToString() +
                         " on column " + column_name);
        throw duckdb::NotImplementedException(
            "OData pushdown has no literal form for type " + constant.type().ToString() +
            " used in a comparison on column '" + column_name +
            "'. Cast the value to a type the service understands, or filter after reading.");
    }
    result << " " << *literal;
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Added literal: " + *literal);

    std::string final_result = result.str();
    ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN", "Final constant comparison: '" + final_result + "'");
    return final_result;
}

std::string ODataPredicatePushdownHelper::TranslateInFilter(const duckdb_compat::InFilter &filter, const std::string &column_name) const {
    // OData has no IN operator, so an IN list becomes a parenthesised or-chain.
    // Every value must translate: dropping one would narrow the disjunction and
    // silently lose rows, and DuckDB prunes a pushed IN filter from the residual
    // plan, so nothing downstream would bring them back.
    if (filter.values.empty()) {
        return "";
    }

    // There is no local fallback to fall back TO: DuckDB removed this filter from the plan
    // when it pushed it here, so returning "" hands back the whole entity set. The old
    // 100-value ceiling did exactly that. A long URL is the service's business - a 414 is
    // loud, where a dropped filter is silently wrong. See GitHub #153.

    std::stringstream result;
    result << "(";
    for (idx_t i = 0; i < filter.values.size(); ++i) {
        const auto literal = FormatODataLiteral(filter.values[i], odata_version);
        if (!literal.has_value()) {
            ERPL_TRACE_ERROR("PREDICATE_PUSHDOWN",
                             "IN list on column '" + column_name +
                             "' holds a value with no OData literal form");
            throw duckdb::NotImplementedException(
                "OData pushdown has no literal form for type " + filter.values[i].type().ToString() +
                " used in an IN list on column '" + column_name +
                "'. Materialise the read first, for example: CREATE TEMP TABLE t AS SELECT * FROM "
                "odata_read(...); SELECT * FROM t WHERE ...");
        }
        if (i > 0) {
            result << " or ";
        }
        result << column_name << " eq " << *literal;
    }
    result << ")";

    return result.str();
}

std::string ODataPredicatePushdownHelper::TranslateConjunction(const duckdb_compat::ConjunctionAndFilter &filter, const std::string &column_name) const {
    // A child that cannot be translated throws, and the exception propagates: dropping
    // it would widen the result set with nothing downstream to narrow it again. An empty
    // translation now means only "advisory filter" (optional, bloom, or an uninitialised
    // dynamic filter), which is safe to leave out. See GitHub #153.
    std::vector<std::string> translated;
    translated.reserve(filter.child_filters.size());
    for (const auto &child : filter.child_filters) {
        auto child_filter = TranslateFilter(*child, column_name);
        if (!child_filter.empty()) {
            translated.push_back(std::move(child_filter));
        }
    }

    if (translated.empty()) {
        return "";
    }

    std::stringstream result;
    result << "(";
    for (idx_t i = 0; i < translated.size(); ++i) {
        if (i > 0) {
            result << " and ";
        }
        result << translated[i];
    }
    result << ")";
    return result.str();
}

std::string ODataPredicatePushdownHelper::TranslateConjunction(const duckdb_compat::ConjunctionOrFilter &filter, const std::string &column_name) const {
    // An OR is all-or-nothing. A branch that cannot be translated throws from the child
    // translation, like everywhere else (GitHub #153). A branch that translates to "" is
    // merely advisory and carries no predicate of its own, so pushing a partial form would
    // wrongly NARROW the disjunction; that case abandons the whole thing, which is safe
    // because whatever produced the advisory filter re-applies it above the scan.
    std::vector<std::string> translated;
    translated.reserve(filter.child_filters.size());
    for (const auto &child : filter.child_filters) {
        auto child_filter = TranslateFilter(*child, column_name);
        if (child_filter.empty()) {
            ERPL_TRACE_DEBUG("PREDICATE_PUSHDOWN",
                             "Disjunction on column '" + column_name +
                             "' has an untranslatable branch; not pushing any of it down");
            return "";
        }
        translated.push_back(std::move(child_filter));
    }

    if (translated.empty()) {
        return "";
    }

    std::stringstream result;
    result << "(";
    for (idx_t i = 0; i < translated.size(); ++i) {
        if (i > 0) {
            result << " or ";
        }
        result << translated[i];
    }
    result << ")";
    return result.str();
}

std::string ODataPredicatePushdownHelper::SelectClause() const {
    return select_clause;
}

std::string ODataPredicatePushdownHelper::FilterClause() const {
    return filter_clause;
}

std::string ODataPredicatePushdownHelper::TopClause() const {
    return top_clause;
}

std::string ODataPredicatePushdownHelper::SkipClause() const {
    return skip_clause;
}

std::string ODataPredicatePushdownHelper::ExpandClause() const {
    return expand_clause;
}

bool ODataPredicatePushdownHelper::CanPushAllFilters(duckdb::optional_ptr<duckdb::TableFilterSet> filters) const {
    if (!filters || duckdb_compat::FilterCount(*filters) == 0) {
        return true;
    }
    try {
        bool all_translated = true;
        duckdb_compat::ForEachFilter(*filters, [&](duckdb::idx_t filter_index, const duckdb::TableFilter &filter) {
            if (!all_translated) {
                return;
            }
            std::string column_name;
            if (column_name_resolver) {
                column_name = column_name_resolver(filter_index);
            } else if (filter_index < all_column_names.size()) {
                column_name = all_column_names[filter_index];
            }
            if (column_name.empty()) {
                all_translated = false;
                return;
            }
            bool filter_complete = true;
            const auto rendered = TranslateFilterStrict(filter, column_name, filter_complete);
            if (!filter_complete || rendered.empty()) {
                all_translated = false;
            }
        });
        return all_translated;
    } catch (...) {
        return false;
    }
}



} // namespace erpl_web
