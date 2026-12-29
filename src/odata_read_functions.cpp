#include "duckdb_argument_helper.hpp"
#include "duckdb_compat.hpp"
#include <optional>
#include <limits>
#include "duckdb/function/table_function.hpp"

#include "http_send.hpp"
#include "odata_edm.hpp"
#include "odata_expand_parser.hpp"
#include "odata_read_functions.hpp"
#include "odata_url_helpers.hpp"
#include "yyjson.hpp"

#include <unordered_set>

#include "tracing.hpp"
#include "telemetry.hpp"
#include "erpl_odata_banner.hpp"

// The odata_read() table function itself: its DuckDB registration, the bind
// entry point and the bind-time named-parameter / expand-clause helpers.
// The bind data it produces, the scan state that consumes it, pushdown wiring,
// type resolution and error mapping live in the sibling odata_read_*.cpp,
// odata_type_resolver.cpp and odata_error_mapping.cpp translation units.
//
// Declarations live in src/include/odata_read_functions.hpp.

namespace erpl_web {

using duckdb::PostHogTelemetry;

// -------------------------------------------------------------------------------------------------

static std::shared_ptr<HttpAuthParams>
AuthParamsFromInput(duckdb::ClientContext &context,
                    TableFunctionBindInput &input) {
    auto args = input.inputs;
    auto url = args[0].ToString();
    return ResolveHttpAuthFromSecrets(context, url);
}

// ============================================================================
// Helper Functions Implementation
// ============================================================================
namespace ODataReadBindHelpers {

void ProcessExpandClause(ODataReadBindData *bind_data,
                         const std::string &expand_clause) {
  if (expand_clause.empty()) {
    return;
  }

  ERPL_TRACE_DEBUG("ODATA_BIND",
                   std::string("Processing expand clause: ") + expand_clause);
  bind_data->PredicatePushdownHelper()->ConsumeExpand(expand_clause);

  // Parse the expand clause to set up expanded data schema
  auto expand_paths = ODataExpandParser::ParseExpandClause(expand_clause);
  std::vector<std::string> navigation_properties;
  std::vector<std::string> nested_full_paths;

  for (const auto &path : expand_paths) {
    navigation_properties.push_back(path.navigation_property);
    // Capture nested full expand paths for recursive inference
    for (const auto &sub : path.sub_expands) {
      nested_full_paths.push_back(path.navigation_property + "/" + sub);
    }
    // Fallback: parse nested expands from options if not captured
    if (path.sub_expands.empty()) {
      const std::string &raw = path.full_expand_path;
      size_t lp = raw.find('(');
      size_t rp = raw.rfind(')');
      if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
        std::string opts = raw.substr(lp + 1, rp - lp - 1);
        size_t k = opts.find("$expand=");
        if (k != std::string::npos) {
          std::string subs = opts.substr(k + 8);
          size_t semi = subs.find(';');
          if (semi != std::string::npos)
            subs = subs.substr(0, semi);
          std::stringstream ss(subs);
          std::string item;
          while (std::getline(ss, item, ',')) {
            // trim
            item.erase(0, item.find_first_not_of(" \t\r\n"));
            item.erase(item.find_last_not_of(" \t\r\n") + 1);
            if (!item.empty()) {
              nested_full_paths.push_back(path.navigation_property + "/" +
                                          item);
            }
          }
        }
      }
    }
  }

  bind_data->SetExpandedDataSchema(navigation_properties);
  bind_data->SetNestedExpandPaths(nested_full_paths);
}

std::string ExtractExpandClauseFromUrl(const std::string &url) {
  ERPL_TRACE_DEBUG("ODATA_BIND",
                   std::string("Processing URL for expand clause: ") + url);

  // Try standard $expand= pattern first
    size_t expand_pos = url.find("$expand=");
    if (expand_pos != std::string::npos) {
        size_t start_pos = expand_pos + 8; // length of "$expand="
        size_t end_pos = url.find('&', start_pos);
        if (end_pos == std::string::npos) {
            end_pos = url.length();
        }
    std::string expand_clause = url.substr(start_pos, end_pos - start_pos);
    ERPL_TRACE_DEBUG("ODATA_BIND", std::string("Found expand clause in URL: ") +
                                       expand_clause);
    return expand_clause;
  }

  // Try alternative expand= pattern
        expand_pos = url.find("expand=");
        if (expand_pos != std::string::npos) {
            size_t start_pos = expand_pos + 7; // length of "expand="
            size_t end_pos = url.find('&', start_pos);
            if (end_pos == std::string::npos) {
                end_pos = url.length();
            }
    std::string expand_clause = url.substr(start_pos, end_pos - start_pos);
    ERPL_TRACE_DEBUG("ODATA_BIND",
                     std::string("Found expand clause in URL (alternative): ") +
                         expand_clause);
    return expand_clause;
  }

  return "";
}

void ProcessNamedParameters(ODataReadBindData *bind_data,
                            const TableFunctionBindInput &input) {
  // Handle TOP parameter
    if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "top")) {
        auto limit_value = (*named_parameter).GetValue<duckdb::idx_t>();
    ERPL_TRACE_DEBUG("ODATA_BIND",
                     duckdb::StringUtil::Format(
                         "Named parameter 'top' set to: %d", limit_value));
        bind_data->PredicatePushdownHelper()->ConsumeLimit(limit_value);
    }
    
  // Handle SKIP parameter
    if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "skip")) {
    auto offset_value =
        (*named_parameter).GetValue<duckdb::idx_t>();
    ERPL_TRACE_DEBUG("ODATA_BIND",
                     duckdb::StringUtil::Format(
                         "Named parameter 'skip' set to: %d", offset_value));
        bind_data->PredicatePushdownHelper()->ConsumeOffset(offset_value);
    }
    
  // Handle EXPAND parameter
    if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "expand")) {
    auto expand_value =
        (*named_parameter).GetValue<std::string>();
    ERPL_TRACE_DEBUG("ODATA_BIND", duckdb::StringUtil::Format(
                                       "Named parameter 'expand' set to: %s",
                                       expand_value.c_str()));
    ProcessExpandClause(bind_data, expand_value);
  }

  // Handle STRICT_TYPING parameter
  if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "strict_typing")) {
      auto strict_value =
          (*named_parameter).GetValue<bool>();
      ERPL_TRACE_DEBUG("ODATA_BIND",
                       duckdb::StringUtil::Format(
                           "Named parameter 'strict_typing' set to: %s",
                           strict_value ? "true" : "false"));
      bind_data->SetStrictTyping(strict_value);
  }

  // Handle MAX_PAGE_SIZE parameter
  if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "max_page_size")) {
    // Validation is shared with odp_odata_read so the same parameter cannot behave
    // differently depending on which reader is asked (GitHub #185).
    const auto requested =
        ValidateMaxPageSizeParameter((*named_parameter));
    ERPL_TRACE_DEBUG("ODATA_BIND",
                     duckdb::StringUtil::Format(
                         "Named parameter 'max_page_size' set to: %d", requested));
    bind_data->GetODataClient()->SetMaxPageSize(requested);
  }

  // Handle COUNT parameter
  if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "count")) {
      auto count_value =
          (*named_parameter).GetValue<bool>();
      ERPL_TRACE_DEBUG("ODATA_BIND",
                       duckdb::StringUtil::Format(
                           "Named parameter 'count' set to: %s",
                           count_value ? "true" : "false"));
      if (count_value) {
          bind_data->PredicatePushdownHelper()->EnableInlineCount(true);
      }
  }
}

void SetupSchemaFromProbeResult(
    const ODataClientFactory::ProbeResult &probe_result,
    ODataReadBindData *bind_data, vector<LogicalType> &return_types,
    duckdb_compat::BindNames &names) {
  if (probe_result.is_service_root) {
    names = {"name", "kind", "url"};
    return_types = {duckdb::LogicalTypeId::VARCHAR, 
                    duckdb::LogicalTypeId::VARCHAR,
                    duckdb::LogicalTypeId::VARCHAR};
  } else {
    // Use existing entity-set schema logic
    duckdb_compat::AssignBindNames(names, bind_data->GetResultNames());
    return_types = bind_data->GetResultTypes();
  }
}

} // namespace ODataReadBindHelpers

duckdb::unique_ptr<FunctionData>
ODataReadBind(ClientContext &context, TableFunctionBindInput &input,
              vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
  PostHogTelemetry::Instance().RecordFunctionCall("odata_read");
  auto auth_params = AuthParamsFromInput(context, input);
  auto url = input.inputs[0].GetValue<std::string>();

  ERPL_TRACE_INFO("ODATA_BIND",
                  duckdb::StringUtil::Format(
                      "Binding OData read function for URL: %s", url.c_str()));

  try {
    // Read and validate max_page_size BEFORE any network request (GitHub #185).
    std::optional<uint32_t> max_page_size;
    if (const auto *named_parameter = duckdb_compat::FindNamedParameter(input.named_parameters, "max_page_size")) {
      max_page_size = ValidateMaxPageSizeParameter((*named_parameter));
    }

    const auto url_expand_clause = ODataReadBindHelpers::ExtractExpandClauseFromUrl(url);
    const auto *named_expand = duckdb_compat::FindNamedParameter(input.named_parameters, "expand");
    const bool has_expand_request = !url_expand_clause.empty() ||
                                    (named_expand != nullptr && !named_expand->IsNull() &&
                                     !named_expand->GetValue<std::string>().empty());

    const bool is_obvious_service_root = ODataReadBindData::LooksLikeServiceRootUrl(url);
    const bool is_datasphere = ODataReadBindData::IsDatasphereUrl(url);
    HttpUrl parsed_raw_url(url);
    const bool ends_with_slash = !parsed_raw_url.Path().empty() && parsed_raw_url.Path().back() == '/';

    duckdb::unique_ptr<ODataReadBindData> bind_data;
    bool is_service_root = false;
    bool bound_from_metadata = false;

    // 1. Obvious service roots (.svc / .svc/) go straight to the service-root listing.
    if (is_obvious_service_root) {
      ERPL_TRACE_INFO("ODATA_BIND", "Routing via service-root path based on URL heuristic");
      bind_data = ODataReadBindData::FromServiceRoot(url, auth_params);
      is_service_root = true;
      if (max_page_size.has_value() && bind_data->GetODataClient() != nullptr) {
        bind_data->GetODataClient()->SetMaxPageSize(max_page_size.value());
      }
      names = {"name", "kind", "url"};
      return_types = {duckdb::LogicalTypeId::VARCHAR,
                      duckdb::LogicalTypeId::VARCHAR,
                      duckdb::LogicalTypeId::VARCHAR};
      return std::move(bind_data);
    }

    // 2. $metadata-first bind for entity sets: avoids an unbounded bind-time data GET and
    // defers page-1 fetch to InitGlobal after projection, filter, and LIMIT pushdown.
    // Datasphere (dual-URL @odata.context) and $expand (row-based type inference) use the
    // lightweight $top=1 probe fallback below.
    if (!is_datasphere && !ends_with_slash && !has_expand_request) {
      try {
        HttpUrl normalized_url = ODataClientFactory::NormalizeUrl(url);
        HttpParams http_params;
        http_params.url_encode = false;
        auto http_client = std::make_shared<HttpSender>(http_params);
        auto entity_client =
            std::make_shared<ODataEntitySetClient>(http_client, normalized_url, auth_params);
        if (max_page_size.has_value()) {
          entity_client->SetMaxPageSize(max_page_size.value());
        }

        // Use the $metadata-first shortcut ONLY when the entity-set segment sits directly
        // under the resolved service root (never for navigation paths like Orders(1)/Items).
        auto path = normalized_url.Path();
        while (!path.empty() && path.back() == '/') {
          path.pop_back();
        }
        bool is_direct_entity_set = false;
        std::string candidate_name;
        if (!path.empty() && path.find('(') == std::string::npos) {
          ODataUrlResolver resolver;
          HttpUrl meta_url(resolver.resolveMetadataUrl(normalized_url, ""));
          auto meta_path = meta_url.Path();
          const std::string meta_suffix = "/$metadata";
          if (meta_path.size() >= meta_suffix.size() &&
              meta_path.compare(meta_path.size() - meta_suffix.size(), meta_suffix.size(), meta_suffix) == 0) {
            auto root_path = meta_path.substr(0, meta_path.size() - meta_suffix.size());
            if (path.size() > root_path.size() + 1 &&
                path.compare(0, root_path.size(), root_path) == 0 &&
                path[root_path.size()] == '/') {
              auto rel = path.substr(root_path.size() + 1);
              if (!rel.empty() && rel.find('/') == std::string::npos) {
                candidate_name = rel;
                is_direct_entity_set = true;
              }
            }
          }
        }

        if (is_direct_entity_set) {
          auto edmx = entity_client->GetMetadata();
          entity_client->SetODataVersionDirectly(edmx.GetVersion());

          // Never trust walked-up parent $metadata (e.g., singleton nav /odata/Me/Items
          // walking up past Me/$metadata 404 to /odata/$metadata) to match an unrelated set.
          if (!entity_client->LastMetadataWalkedUp()) {
            bool found_entity_set = false;
            const auto sets = edmx.FindEntitySets();
            for (const auto &es : sets) {
              if (es.name == candidate_name) {
                found_entity_set = true;
                break;
              }
            }
            if (found_entity_set) {
              bind_data = ODataReadBindData::FromEntitySetClient(entity_client);
              ODataReadBindHelpers::ProcessNamedParameters(bind_data.get(), input);
              duckdb_compat::AssignBindNames(names, bind_data->GetResultNames());
              return_types = bind_data->GetResultTypes();
              bound_from_metadata = true;
              ERPL_TRACE_INFO("ODATA_BIND",
                              duckdb::StringUtil::Format(
                                  "Bound entity set '%s' from $metadata with %d columns (zero data GET at bind)",
                                  candidate_name.c_str(), (int)return_types.size()));
            }
          }
        }
      } catch (const duckdb::InvalidInputException &) {
        throw;
      } catch (const std::exception &e) {
        const auto msg = erpl_odata::ReasonOf(e);
        // Never send a second request after 401/403 (SAP locks users on repeated failed logons).
        if (msg.find("HTTP 401") != std::string::npos || msg.find("HTTP 403") != std::string::npos) {
          throw;
        }
        ERPL_TRACE_WARN("ODATA_BIND",
                        "$metadata-first bind unavailable; falling back to $top=1 probe: " + msg);
      }
    }

    // 3. Fallback probe (uses $top=1 when safe so we never download an unbounded page).
    if (!bound_from_metadata) {
      bool injected_top_one = false;
      const auto *named_top = duckdb_compat::FindNamedParameter(input.named_parameters, "top");
      const bool has_named_top = (named_top != nullptr && !named_top->IsNull() &&
                                  named_top->GetValue<duckdb::idx_t>() > 0);
      const bool allow_top_one_injection = !is_service_root && !ends_with_slash && !has_named_top;
      ODataClientFactory::ProbeResult probe_result;
      if (allow_top_one_injection) {
        probe_result = ODataClientFactory::ProbeUrlForSchema(url, auth_params, injected_top_one);
      } else if (has_named_top && !is_service_root && !ends_with_slash) {
        // Caller explicitly bounded the result with top => N; probe with that same $top
        // (and $expand/$skip if supplied) rather than overriding with $top=1.
        std::string probe_url = url;
        const auto sep = (probe_url.find('?') == std::string::npos) ? "?" : "&";
        probe_url += sep + std::string("$top=") + std::to_string(named_top->GetValue<duckdb::idx_t>());
        if (const auto *named_skip = duckdb_compat::FindNamedParameter(input.named_parameters, "skip");
            named_skip != nullptr && !named_skip->IsNull() && named_skip->GetValue<duckdb::idx_t>() > 0) {
          probe_url += "&$skip=" + std::to_string(named_skip->GetValue<duckdb::idx_t>());
        }
        if (has_expand_request && url_expand_clause.empty() && named_expand != nullptr) {
          probe_url += "&$expand=" + ODataUrlCodec::encodeQueryValueForOption(
                                         "$expand", named_expand->GetValue<std::string>());
        }
        probe_result = ODataClientFactory::ProbeUrl(probe_url, auth_params, max_page_size);
        // Keep the original URL (without duplicated probe params) on the resulting client.
        probe_result.normalized_url = ODataClientFactory::NormalizeUrl(url);
      } else {
        probe_result = ODataClientFactory::ProbeUrl(url, auth_params, max_page_size);
      }

      is_service_root = probe_result.is_service_root;
      if (injected_top_one && !probe_result.is_service_root) {
        // We injected $top=1 for bind-time schema/context discovery only. Do NOT buffer the
        // 1-row response as page one of the scan (InitGlobal will fetch the real page one
        // after projection/filter/LIMIT pushdown). Preserve @odata.context for Datasphere.
        auto client = ODataClientFactory::CreateEntitySetClient(probe_result);
        if (max_page_size.has_value()) {
          client->SetMaxPageSize(max_page_size.value());
        }
        bind_data = ODataReadBindData::FromEntitySetClient(client);
        if (!probe_result.initial_content.empty()) {
          auto doc = duckdb_yyjson::yyjson_read(probe_result.initial_content.c_str(),
                                                probe_result.initial_content.size(), 0);
          if (doc) {
            auto root = duckdb_yyjson::yyjson_doc_get_root(doc);
            if (root && duckdb_yyjson::yyjson_is_obj(root)) {
              auto ctx_val = duckdb_yyjson::yyjson_obj_get(root, "@odata.context");
              if (ctx_val && duckdb_yyjson::yyjson_is_str(ctx_val)) {
                std::string ctx_url = duckdb_yyjson::yyjson_get_str(ctx_val);
                auto hash_pos = ctx_url.find('#');
                std::string clean_ctx = (hash_pos == std::string::npos) ? ctx_url : ctx_url.substr(0, hash_pos);
                if (is_datasphere) {
                  client->SetMetadataContextUrl(clean_ctx);
                  client->SetEntitySetNameFromContextFragment(ctx_url);
                }
              }
              std::vector<std::string> col_names;
              auto v4_arr = duckdb_yyjson::yyjson_obj_get(root, "value");
              auto d_obj = duckdb_yyjson::yyjson_obj_get(root, "d");
              duckdb_yyjson::yyjson_val *arr = nullptr;
              if (v4_arr && duckdb_yyjson::yyjson_is_arr(v4_arr)) {
                arr = v4_arr;
              } else if (d_obj && duckdb_yyjson::yyjson_is_arr(d_obj)) {
                // V2 direct {"d":[...]} array shape
                arr = d_obj;
              } else if (d_obj && duckdb_yyjson::yyjson_is_obj(d_obj)) {
                arr = duckdb_yyjson::yyjson_obj_get(d_obj, "results");
              }
              if (arr && duckdb_yyjson::yyjson_is_arr(arr)) {
                auto first_row = duckdb_yyjson::yyjson_arr_get_first(arr);
                if (first_row && duckdb_yyjson::yyjson_is_obj(first_row)) {
                  duckdb_yyjson::yyjson_obj_iter iter;
                  duckdb_yyjson::yyjson_obj_iter_init(first_row, &iter);
                  duckdb_yyjson::yyjson_val *key;
                  while ((key = duckdb_yyjson::yyjson_obj_iter_next(&iter))) {
                    if (!duckdb_yyjson::yyjson_is_str(key)) {
                      continue;
                    }
                    std::string k = duckdb_yyjson::yyjson_get_str(key);
                    if (k == "__metadata" || k == "__deferred" || k.front() == '#' || k.find('@') != std::string::npos) {
                      continue;
                    }
                    auto *v = duckdb_yyjson::yyjson_obj_iter_get_val(key);
                    if (v && duckdb_yyjson::yyjson_is_obj(v) && duckdb_yyjson::yyjson_obj_get(v, "__deferred")) {
                      continue;
                    }
                    col_names.push_back(std::move(k));
                  }
                }
              }
              if (!col_names.empty()) {
                bind_data->SetExtractedColumnNames(col_names);
              }
            }
            duckdb_yyjson::yyjson_doc_free(doc);
          }
        }
      } else {
        bind_data = ODataReadBindData::FromProbeResult(probe_result);
      }

      ODataReadBindHelpers::SetupSchemaFromProbeResult(
          probe_result, bind_data.get(), return_types, names);

      if (probe_result.is_service_root && max_page_size.has_value() &&
          bind_data->GetODataClient() != nullptr) {
        bind_data->GetODataClient()->SetMaxPageSize(max_page_size.value());
      }

      if (!probe_result.is_service_root) {
        ODataReadBindHelpers::ProcessNamedParameters(bind_data.get(), input);
        if (!url_expand_clause.empty()) {
          ERPL_TRACE_DEBUG("ODATA_BIND",
                           std::string("Processing expand clause from URL: ") +
                               url_expand_clause);
          ODataReadBindHelpers::ProcessExpandClause(bind_data.get(),
                                                    url_expand_clause);
        }
        duckdb_compat::AssignBindNames(names, bind_data->GetResultNames());
        return_types = bind_data->GetResultTypes();
      }
    }

  ERPL_TRACE_INFO("ODATA_BIND",
                  duckdb::StringUtil::Format("Bound function with %d columns",
                                             return_types.size()));
    
    // More efficient string concatenation for debug logging
    if (!names.empty()) {
        std::string column_names;
    column_names.reserve(names.size() *
                         20); // Estimate average column name length
        for (size_t i = 0; i < names.size(); ++i) {
      if (i > 0)
        column_names += ", ";
            column_names += names[i];
        }
    ERPL_TRACE_DEBUG(
        "ODATA_BIND",
        duckdb::StringUtil::Format("Column names: %s", column_names.c_str()));
    }
    
    return std::move(bind_data);
    
  } catch (const duckdb::InvalidInputException& e) {
    // Re-throw DuckDB exceptions as-is (these are already well-formatted)
    throw;
  } catch (const std::runtime_error& e) {
    // Use shared error handling utility
    throw ODataErrorHandling::ConvertHttpErrorToUserFriendly(e, url, "OData", "sap_odata_show()");
  } catch (const std::exception& e) {
    // Handle other exceptions with context
    throw duckdb::InvalidInputException("Failed to bind OData function for URL: " + url + 
      ". Error: " + erpl_odata::ReasonOf(e));
  }
}

TableFunctionSet CreateODataReadFunction() {
    TableFunctionSet function_set("odata_read");
    
    TableFunction read_entity_set({LogicalTypeId::VARCHAR}, ERPL_CALLBACK(ODataReadScan), ERPL_CALLBACK(ODataReadBind), InQuery<&ODataReadTableInitGlobalState>);
    read_entity_set.filter_pushdown = true;
    read_entity_set.projection_pushdown = true;
    read_entity_set.filter_prune = true;
    read_entity_set.table_scan_progress = ODataReadTableProgress;
    
    // Add named parameters for TOP, SKIP, EXPAND, and COUNT
    duckdb_compat::AddNamedParameter(read_entity_set, "top", LogicalTypeId::UBIGINT);
    duckdb_compat::AddNamedParameter(read_entity_set, "skip", LogicalTypeId::UBIGINT);
    duckdb_compat::AddNamedParameter(read_entity_set, "expand", LogicalTypeId::VARCHAR);
    duckdb_compat::AddNamedParameter(read_entity_set, "count", LogicalTypeId::BOOLEAN);
    duckdb_compat::AddNamedParameter(read_entity_set, "max_page_size", LogicalTypeId::UBIGINT);
    // Off by default: turning today's silently-wrong queries into hard
    // failures would be its own regression. On, a value we cannot convert
    // fails the query instead of arriving as an indistinguishable NULL.
    duckdb_compat::AddNamedParameter(read_entity_set, "strict_typing", LogicalTypeId::BOOLEAN);

    function_set.AddFunction(read_entity_set);
    return function_set;
}

} // namespace erpl_web
