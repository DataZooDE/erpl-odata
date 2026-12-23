#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/function_set.hpp"
#include "datasphere_client.hpp"
#include "odata_read_functions.hpp"
#include "http_types.hpp"
#include <memory>
#include <string>
#include <vector>
#include <optional>

namespace erpl_web {

// Which tenant a secret is for.
struct DatasphereTenant {
    std::string tenant_name;
    std::string data_center;
};



// Bind data for show functions (list resources) - now using standard OData pipeline
class DatasphereShowBindData : public ODataReadBindData {
public:
    DatasphereShowBindData(std::shared_ptr<ODataEntitySetClient> odata_client);
    
    std::string resource_type; // "spaces" or "assets"
    std::string space_id; // for assets only
    
    // Override column names and types for Datasphere-specific schema
    std::vector<std::string> GetResultNames(bool all_columns = false);
    std::vector<duckdb::LogicalType> GetResultTypes(bool all_columns = false);
};

// Simple bind data for listing spaces via DWAAS core API
class DatasphereSpacesListBindData : public duckdb::TableFunctionData {
public:
    std::vector<std::string> space_names;
    idx_t next_index = 0;
};

struct DatasphereSpaceObjectItem {
    std::string name;
    std::string technical_name;
    std::string object_type;
    std::string space_name;  // Added for the all-spaces version
};

class DatasphereSpaceObjectsBindData : public duckdb::TableFunctionData {
public:
    std::vector<DatasphereSpaceObjectItem> items;
    idx_t next_index = 0;
};

// Bind data for describe functions (detailed resource information)
// Decides whether the caller's credentials may follow a URL that arrived in a SERVICE
// RESPONSE BODY (a Datasphere metadata link). Returns the caller's credentials for a URL
// on `service_origin`, and none for anything else - including an empty origin or a URL
// that will not parse, because "we don't know" must mean "send nothing" (GitHub #205,
// #187). Declared here rather than kept file-static so the decision itself can be tested.
std::shared_ptr<HttpAuthParams> CredentialsForServiceSuppliedUrl(
    const std::string &url, const std::string &service_origin,
    const std::shared_ptr<HttpAuthParams> &auth_params, const char *what);

class DatasphereDescribeBindData : public duckdb::TableFunctionData {
public:
    DatasphereDescribeBindData(std::shared_ptr<ODataServiceClient> catalog_client, 
                               const std::string& resource_type,
                               const std::string& resource_id);
    
    std::shared_ptr<ODataServiceClient> catalog_client;
    std::string resource_type; // "space" or "asset"
    std::string resource_id;
    std::string space_id; // for assets only
    // The secret the caller named. Carried here because LoadResourceDetails fetches a token
    // of its own, and hardcoding the name there would ignore `secret :=` (GitHub #243).
    std::string secret_name = "datasphere";
    
    // Load detailed resource information
    void LoadResourceDetails(duckdb::ClientContext &context);
    
    // Data storage
    std::vector<std::vector<duckdb::Value>> resource_data;
    
    // Track whether we've already returned the data
    bool data_returned = false;
    
    // DWAAS core API response storage for parsing
    std::string dwass_response_content;
    std::string dwass_endpoint_type;
    
    // Column definitions
    std::vector<std::string> GetColumnNames() const;
    std::vector<duckdb::LogicalType> GetColumnTypes() const;
    
    // Extended metadata methods
    std::vector<duckdb::Value> FetchAssetExtendedMetadata(duckdb::ClientContext &context, 
                                                         const DatasphereTenant &config,
                                                         const std::shared_ptr<HttpAuthParams> &auth_params);
    // `metadata_url` comes out of the catalog RESPONSE BODY, not from the caller, so the
    // credential decision is made against `service_origin` - the origin this client was
    // opened against - and not against the URL itself (GitHub #205, same class as #183
    // and #187). Both fetchers take the origin for that reason.
    std::string FetchMetadataSummary(const std::string &metadata_url, 
                                   const std::shared_ptr<HttpAuthParams> &auth_params,
                                   const std::string &metadata_type,
                                   const std::string &service_origin);
    duckdb::Value FetchDetailedAnalyticalSchema(const std::string &metadata_url, 
                                               const std::shared_ptr<HttpAuthParams> &auth_params,
                                               const std::string &service_origin);
    duckdb::Value ParseAnalyticalMetadata(const std::string &xml_content);
    
    // Parse DWAAS core API response to extract analytical schema
    std::optional<duckdb::Value> ParseDwaasAnalyticalSchema(const std::string &json_content);
    std::optional<duckdb::Value> ParseDwaasRelationalSchema(const std::string &json_content);
    
private:
    // Helper function to convert EDM types to DuckDB types
    std::string ConvertEdmTypeToDuckDbType(const std::string& edm_type);
};

// Table function creation functions
duckdb::TableFunctionSet CreateDatasphereShowSpacesFunction();
duckdb::TableFunctionSet CreateDatasphereShowAssetsFunction();
duckdb::TableFunctionSet CreateDatasphereDescribeSpaceFunction();
duckdb::TableFunctionSet CreateDatasphereDescribeAssetFunction();


// Validates one page of a Datasphere listing response and returns its parsed root.
//
// Extracted as a seam so the failure behaviour can be tested without a live tenant: the
// catalog URLs are built as https://<tenant>.<data_center>.hcs.cloud.sap/... with no
// loopback hatch, so the paginating callers cannot be pointed at a local server.
//
// Every rejection here used to be a `break`, which is the same exit the LAST page takes -
// so an HTTP 500 on page two returned page one and reported success. Only a valid, short
// page may end pagination; anything else throws, because an incomplete catalog presented
// as complete is a silent wrong answer. See GitHub #243.
//
// `what` names the thing being listed for the message, e.g. "'…/tables' in space 'SALES'".
duckdb_yyjson::yyjson_val *RequireValidListingPage(const HttpResponse *response, const std::string &what,
                                                   int skip,
                                                   std::shared_ptr<duckdb_yyjson::yyjson_doc> &doc_out);

} // namespace erpl_web
