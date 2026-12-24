#include "sac_read_functions.hpp"
#include "http_send.hpp"
#include "duckdb_compat.hpp"
#include "odata_url_helpers.hpp"
#include "duckdb_argument_helper.hpp"
#include "sac_secret_helper.hpp"
#include "sac_url_builder.hpp"
#include "sac_client.hpp"
#include "sac_catalog.hpp"
#include "odata_read_functions.hpp"
#include "odata_content.hpp"
#include "telemetry.hpp"
#include <algorithm>
#include "erpl_odata_banner.hpp"

namespace erpl_web {

using duckdb::PostHogTelemetry;

// ===== sac_read_planning_data =====

/**
 * Bind function for sac_read_planning_data
 * Creates an ODataReadBindData that queries the planning model
 */
static duckdb::unique_ptr<duckdb::FunctionData> SacReadPlanningDataBind(
    duckdb::ClientContext &context,
    duckdb::TableFunctionBindInput &input,
    duckdb::vector<duckdb::LogicalType> &return_types,
    duckdb_compat::BindNames &names) {
    PostHogTelemetry::Instance().RecordFunctionCall("sac_read_planning_data");

    if (input.inputs.empty()) {
        throw duckdb::InvalidInputException("sac_read_planning_data requires a model_id parameter");
    }

    auto model_id = input.inputs[0].GetValue<std::string>();

    // Get secret name (default: "sac")
    std::string secret_name = "sac";
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "secret") != nullptr) {
        secret_name = input.named_parameters.at(duckdb_compat::Ident("secret")).GetValue<std::string>();
    }

    // Resolve SAC credentials
    auto secret_data = ResolveSacSecretData(context, secret_name);

    // Build the URL
    auto url_str = SacUrlBuilder::BuildPlanningDataUrl(secret_data.tenant, secret_data.region, model_id);

    // Create OData read bind data
    auto read_bind = ODataReadBindData::FromEntitySetRoot(url_str, secret_data.auth_params);

    // Handle optional named parameters for filtering and limiting
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "top") != nullptr) {
        auto limit_value = input.named_parameters.at(duckdb_compat::Ident("top")).GetValue<duckdb::idx_t>();
        read_bind->PredicatePushdownHelper()->ConsumeLimit(limit_value);
    }

    if (duckdb_compat::FindNamedParameter(input.named_parameters, "skip") != nullptr) {
        auto skip_value = input.named_parameters.at(duckdb_compat::Ident("skip")).GetValue<duckdb::idx_t>();
        read_bind->PredicatePushdownHelper()->ConsumeOffset(skip_value);
    }

    // Get result schema from OData metadata
    duckdb_compat::AssignBindNames(names, read_bind->GetResultNames(false));
    return_types = read_bind->GetResultTypes(false);

    return std::move(read_bind);
}

duckdb::TableFunctionSet CreateSacReadPlanningDataFunction() {
    duckdb::TableFunctionSet set("sac_read_planning_data");

    duckdb::TableFunction function(
        {duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR)},  // model_id
        ERPL_CALLBACK(ODataReadScan),
        InQuery<&SacReadPlanningDataBind>,
        InQuery<&ODataReadTableInitGlobalState>
    );

    // Add named parameters
    duckdb_compat::AddNamedParameter(function, "secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(function, "top", duckdb::LogicalType(duckdb::LogicalTypeId::UBIGINT));
    duckdb_compat::AddNamedParameter(function, "skip", duckdb::LogicalType(duckdb::LogicalTypeId::UBIGINT));
    duckdb_compat::AddNamedParameter(function, "params", duckdb::LogicalType::MAP(
        duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR),
        duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR)
    ));

    // Progress tracking
    function.table_scan_progress = ODataReadTableProgress;

    set.AddFunction(function);
    return set;
}

// ===== sac_read_analytical =====

/**
 * Bind function for sac_read_analytical
 * Creates an ODataReadBindData for analytics model with dimension/measure filtering
 */
static duckdb::unique_ptr<duckdb::FunctionData> SacReadAnalyticalBind(
    duckdb::ClientContext &context,
    duckdb::TableFunctionBindInput &input,
    duckdb::vector<duckdb::LogicalType> &return_types,
    duckdb_compat::BindNames &names) {
    PostHogTelemetry::Instance().RecordFunctionCall("sac_read_analytical");

    if (input.inputs.empty()) {
        throw duckdb::InvalidInputException("sac_read_analytical requires a model_id parameter");
    }

    auto model_id = input.inputs[0].GetValue<std::string>();

    std::string secret_name = "sac";
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "secret") != nullptr) {
        secret_name = input.named_parameters.at(duckdb_compat::Ident("secret")).GetValue<std::string>();
    }

    auto secret_data = ResolveSacSecretData(context, secret_name);

    // For analytics models, build URL to analytics endpoint instead
    auto analytics_url = SacUrlBuilder::BuildModelServiceUrl(secret_data.tenant, secret_data.region, model_id);

    // Build the projection BEFORE the bind, because that is what puts it on the URL.
    //
    // This used to run after FromEntitySetRoot and end in `if (!select_clause.empty()) { }`
    // - a comment-only body - so `dimensions =>` and `measures =>` were accepted and
    // silently dropped, and the reader returned every column of the model. Datasphere's
    // analytical bind does exactly what is done here (GitHub #243).
    std::string select_clause;

    if (duckdb_compat::FindNamedParameter(input.named_parameters, "dimensions") != nullptr) {
        auto dims = input.named_parameters.at(duckdb_compat::Ident("dimensions")).GetValue<std::string>();
        // Convert comma-separated list to OData $select format
        select_clause += dims;
    }

    if (duckdb_compat::FindNamedParameter(input.named_parameters, "measures") != nullptr) {
        auto measures = input.named_parameters.at(duckdb_compat::Ident("measures")).GetValue<std::string>();
        if (!select_clause.empty()) {
            select_clause += ",";
        }
        select_clause += measures;
    }

    if (!select_clause.empty()) {
        analytics_url += (analytics_url.find('?') == std::string::npos) ? "?" : "&";
        analytics_url += "$select=" + select_clause;
        ERPL_TRACE_INFO("SAC_READ", "Applied $select from dimensions/measures: " + select_clause);
    }

    // Create OData read bind data
    auto read_bind = ODataReadBindData::FromEntitySetRoot(analytics_url, secret_data.auth_params);

    // `params` was registered on all three SAC readers and read by none of them, so
    // `params => MAP{...}` was accepted and dropped. Same plumbing as Datasphere.
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "params") != nullptr) {
        auto input_params = ExtractInputParameters((*duckdb_compat::FindNamedParameter(input.named_parameters, "params")), "SAC_READ");
        if (!input_params.empty()) {
            read_bind->SetInputParameters(input_params);
        }
    }

    // Handle limit and offset
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "top") != nullptr) {
        auto limit_value = input.named_parameters.at(duckdb_compat::Ident("top")).GetValue<duckdb::idx_t>();
        read_bind->PredicatePushdownHelper()->ConsumeLimit(limit_value);
    }

    if (duckdb_compat::FindNamedParameter(input.named_parameters, "skip") != nullptr) {
        auto skip_value = input.named_parameters.at(duckdb_compat::Ident("skip")).GetValue<duckdb::idx_t>();
        read_bind->PredicatePushdownHelper()->ConsumeOffset(skip_value);
    }

    duckdb_compat::AssignBindNames(names, read_bind->GetResultNames(false));
    return_types = read_bind->GetResultTypes(false);

    return std::move(read_bind);
}

duckdb::TableFunctionSet CreateSacReadAnalyticalFunction() {
    duckdb::TableFunctionSet set("sac_read_analytical");

    duckdb::TableFunction function(
        {duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR)},  // model_id
        ERPL_CALLBACK(ODataReadScan),
        InQuery<&SacReadAnalyticalBind>,
        InQuery<&ODataReadTableInitGlobalState>
    );

    duckdb_compat::AddNamedParameter(function, "secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(function, "top", duckdb::LogicalType(duckdb::LogicalTypeId::UBIGINT));
    duckdb_compat::AddNamedParameter(function, "skip", duckdb::LogicalType(duckdb::LogicalTypeId::UBIGINT));
    duckdb_compat::AddNamedParameter(function, "dimensions", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(function, "measures", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(function, "params", duckdb::LogicalType::MAP(
        duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR),
        duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR)
    ));

    function.table_scan_progress = ODataReadTableProgress;

    set.AddFunction(function);
    return set;
}

// ===== sac_read_story_data =====

/**
 * Bind function for sac_read_story_data
 * Extracts data from a story's underlying data model
 */
static duckdb::unique_ptr<duckdb::FunctionData> SacReadStoryDataBind(
    duckdb::ClientContext &context,
    duckdb::TableFunctionBindInput &input,
    duckdb::vector<duckdb::LogicalType> &return_types,
    duckdb_compat::BindNames &names) {
    PostHogTelemetry::Instance().RecordFunctionCall("sac_read_story_data");

    if (input.inputs.empty()) {
        throw duckdb::InvalidInputException("sac_read_story_data requires a story_id parameter");
    }

    auto story_id = input.inputs[0].GetValue<std::string>();

    std::string secret_name = "sac";
    if (duckdb_compat::FindNamedParameter(input.named_parameters, "secret") != nullptr) {
        secret_name = input.named_parameters.at(duckdb_compat::Ident("secret")).GetValue<std::string>();
    }

    // Resolve SAC credentials
    auto secret_data = ResolveSacSecretData(context, secret_name);

    // Query the story service endpoint
    auto story_url = SacUrlBuilder::BuildStoryServiceUrl(secret_data.tenant, secret_data.region);
    // Append story ID to get specific story data
    // Same OData key-predicate rule as the model builders: sac_read_story_data('O''Brien')
    // must address a story literally named O'Brien, not break out of the predicate.
    story_url += "('" + EscapeODataStringLiteral(story_id) + "')";

    auto read_bind = ODataReadBindData::FromEntitySetRoot(story_url, secret_data.auth_params);

    duckdb_compat::AssignBindNames(names, read_bind->GetResultNames(false));
    return_types = read_bind->GetResultTypes(false);

    return std::move(read_bind);
}

duckdb::TableFunctionSet CreateSacReadStoryDataFunction() {
    duckdb::TableFunctionSet set("sac_read_story_data");

    duckdb::TableFunction function(
        {duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR)},  // story_id
        ERPL_CALLBACK(ODataReadScan),
        InQuery<&SacReadStoryDataBind>,
        InQuery<&ODataReadTableInitGlobalState>
    );

    duckdb_compat::AddNamedParameter(function, "secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    function.table_scan_progress = ODataReadTableProgress;

    set.AddFunction(function);
    return set;
}

} // namespace erpl_web
