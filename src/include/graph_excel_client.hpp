#pragma once

#include "http_types.hpp"
#include "graph_client.hpp"
#include <chrono>
#include <functional>
#include <string>
#include <memory>
#include <vector>

namespace erpl_web {

// How long to wait for an async workbook session, and how to wait.
//
// The wait is bounded by TIME, not by a poll count: how long a session takes to open is a
// wall-clock property of the workbook, and a fixed number of iterations only bounds it if
// each iteration actually sleeps. The loops this replaces did not sleep at all despite a
// comment claiming 1-second intervals, so they fired 30 requests in a few milliseconds,
// gave up long before any long-running session could be ready, and looked like a burst to
// Graph's throttling (GitHub #208).
//
// `sleep_for` and `now` are injectable so a test can drive delayed readiness and budget
// expiry without wall-clock flakiness.
struct SessionPollPolicy {
    std::chrono::milliseconds interval{std::chrono::seconds(1)};
    std::chrono::milliseconds budget{std::chrono::seconds(30)};

    std::function<void(std::chrono::milliseconds)> sleep_for;
    std::function<std::chrono::steady_clock::time_point()> now;

    SessionPollPolicy();
};

// The session id from a workbook-session body, or empty while a long-running operation is
// still working; throws when the operation reports failure. Exposed for testing: the
// readiness predicate is service-shape-dependent, and a test that feeds it the identity
// function cannot catch a body whose "id" belongs to the operation rather than the session.
std::string ExtractWorkbookSessionId(const std::string &json_body);

// The terminal state of a long-running operation body, if it has one.
//
// Separate from ExtractWorkbookSessionId because a status body never carries a session id:
// on success it carries a resourceLocation the caller must GET. Exposed so that branch -
// which decides where a credentialed request is sent - can be tested.
struct OperationOutcome {
    bool is_terminal_success = false;
    std::string resource_location;
};
OperationOutcome ReadOperationOutcome(const std::string &json_body);

// Calls `fetch` until `extract` yields a non-empty session id or the budget is spent.
// The first attempt happens immediately; the interval is only paid between attempts.
// Returns an empty string when the budget runs out.
std::string PollForSessionId(const std::function<std::string()> &fetch,
                             const std::function<std::string(const std::string &)> &extract,
                             const SessionPollPolicy &policy);

// URL builder for Microsoft Graph Excel API endpoints
class GraphExcelUrlBuilder {
public:
    // Base Graph API URL
    static std::string GetBaseUrl();

    // Build URL for drive items in user's OneDrive
    // /me/drive/items/{item-id}
    static std::string BuildDriveItemUrl(const std::string &item_id);

    // Build URL for drive item by path in user's OneDrive
    // /me/drive/root:/{path}:
    static std::string BuildDriveItemByPathUrl(const std::string &path);

    // Build URL for drive items in a SharePoint site
    // /sites/{site-id}/drive/items/{item-id}
    static std::string BuildSiteDriveItemUrl(const std::string &site_id, const std::string &item_id);

    // Build URL for workbook (Excel file)
    // appends /workbook to item URL
    static std::string BuildWorkbookUrl(const std::string &item_url);

    // Build URL for Excel tables in a workbook
    // /workbook/tables
    static std::string BuildTablesUrl(const std::string &workbook_url);

    // Build URL for a specific table
    // /workbook/tables/{table-name}
    static std::string BuildTableUrl(const std::string &workbook_url, const std::string &table_name);

    // Build URL for table rows; top=0 omits $top (server default), otherwise appends ?$top=N
    // /workbook/tables/{table-name}/rows[?$top=N]
    static std::string BuildTableRowsUrl(const std::string &workbook_url, const std::string &table_name, int32_t top = 1000);

    // Build URL for worksheets
    // /workbook/worksheets
    static std::string BuildWorksheetsUrl(const std::string &workbook_url);

    // Build URL for a specific worksheet
    // /workbook/worksheets/{sheet-name}
    static std::string BuildWorksheetUrl(const std::string &workbook_url, const std::string &sheet_name);

    // Build URL for used range in a worksheet
    // /workbook/worksheets/{sheet-name}/usedRange
    static std::string BuildUsedRangeUrl(const std::string &workbook_url, const std::string &sheet_name);

    // Build URL for a specific range in a worksheet
    // /workbook/worksheets/{sheet-name}/range(address='{range}')
    static std::string BuildRangeUrl(const std::string &workbook_url, const std::string &sheet_name, const std::string &range);

    // Build URL for listing files in OneDrive root
    // /me/drive/root/children
    static std::string BuildDriveRootChildrenUrl();

    // Build URL for listing files in a folder
    // /me/drive/items/{folder-id}/children
    static std::string BuildDriveFolderChildrenUrl(const std::string &folder_id);

    // Build URL for listing files in a SharePoint site drive
    // /sites/{site-id}/drive/root/children
    static std::string BuildSiteDriveRootChildrenUrl(const std::string &site_id);

    // Build URL for drive item by path using a drive ID (app-auth compatible)
    // /drives/{drive-id}/root:/{path}:
    static std::string BuildDriveItemByPathWithDriveUrl(const std::string &drive_id, const std::string &path);

    // Build URL for listing files in the root of a specific drive
    // /drives/{drive-id}/root/children
    static std::string BuildDriveRootChildrenWithDriveUrl(const std::string &drive_id);

    // Build URL for listing files in a subfolder of a specific drive
    // /drives/{drive-id}/root:/{folder-path}:/children
    static std::string BuildDriveFolderChildrenWithDriveUrl(const std::string &drive_id, const std::string &folder_path);

    // Build URL for drive item by path using the site's default drive (WAC-compatible)
    // /sites/{site-id}/drive/root:/{path}:
    static std::string BuildSiteDefaultDriveItemByPathUrl(const std::string &site_id, const std::string &path);

    // Build URL for creating a workbook session
    // /workbook/createSession
    static std::string BuildCreateSessionUrl(const std::string &workbook_url);

    // Build URL for closing a workbook session
    // /workbook/closeSession
    static std::string BuildCloseSessionUrl(const std::string &workbook_url);

    // Build URL for adding rows to a table (write endpoint)
    // /workbook/tables/{table-name}/rows/add
    static std::string BuildTableRowsAddUrl(const std::string &workbook_url, const std::string &table_name);
    static std::string BuildTableRowDeleteUrl(const std::string &workbook_url, const std::string &table_name, idx_t row_index);

    // Build URL for table columns (names/metadata, no cell values)
    // /workbook/tables/{table-name}/columns?$select=id,index,name
    static std::string BuildTableColumnsUrl(const std::string &workbook_url, const std::string &table_name);
};

// Represents an Excel table's data
struct ExcelTableData {
    std::vector<std::string> column_names;
    std::vector<std::vector<std::string>> rows;
};

// Represents an Excel range's data
struct ExcelRangeData {
    std::string address;
    std::vector<std::vector<std::string>> values;
    int row_count;
    int column_count;
};

// Client for Microsoft Graph Excel API operations
class GraphExcelClient {
public:
    GraphExcelClient(std::shared_ptr<HttpAuthParams> auth_params);

    // List files in OneDrive or a specific drive (pass drive_id for app-auth)
    std::string ListDriveFiles(const std::string &folder_path = "", const std::string &drive_id = "");
    std::string ListSiteFiles(const std::string &site_id, const std::string &folder_path = "");

    // Get table data from an Excel workbook (pass drive_id for app-auth)
    std::string GetTableRows(const std::string &item_id, const std::string &table_name);
    std::string GetTableRowsByPath(const std::string &file_path, const std::string &table_name, const std::string &drive_id = "");

    // Get worksheet data (pass drive_id for app-auth)
    std::string GetUsedRange(const std::string &item_id, const std::string &sheet_name);
    std::string GetUsedRangeByPath(const std::string &file_path, const std::string &sheet_name, const std::string &drive_id = "");

    // Get specific range data (pass drive_id for app-auth)
    std::string GetRange(const std::string &item_id, const std::string &sheet_name, const std::string &range);
    std::string GetRangeByPath(const std::string &file_path, const std::string &sheet_name, const std::string &range, const std::string &drive_id = "");

    // List tables in a workbook (pass drive_id for app-auth)
    std::string ListTables(const std::string &item_id);
    std::string ListTablesByPath(const std::string &file_path, const std::string &drive_id = "");

    // List worksheets in a workbook (pass drive_id for app-auth)
    std::string ListWorksheets(const std::string &item_id);
    std::string ListWorksheetsByPath(const std::string &file_path, const std::string &drive_id = "");

    // Fetch column names for a table. Returns names in column-index order.
    std::vector<std::string> GetTableColumnsByPath(const std::string &file_path,
                                                    const std::string &table_name,
                                                    const std::string &drive_id = "");

    // Append rows to an Excel table.
    // rows_json is a 2-D JSON array: [[v1, v2, ...], [v1, v2, ...], ...]
    // A workbook session is created, rows are appended, and the session is closed.
    // Returns the number of rows added.
    idx_t AddTableRows(const std::string &file_path, const std::string &table_name,
                       const std::string &rows_json, const std::string &drive_id = "", idx_t written_before = 0);

    // Delete all rows where column col_index equals col_value.
    // Rows are deleted from highest index to lowest to avoid index shifting.
    // Returns the number of rows deleted.
    idx_t DeleteTableRowsMatchingColumn(const std::string &file_path, const std::string &table_name,
                                        idx_t col_index, const std::string &col_value,
                                        const std::string &drive_id = "");

private:
    std::shared_ptr<HttpAuthParams> auth_params;

    std::string DoGraphGet(const ExtensionBuiltUrl &url);

    // Resolve a file path to a WAC-compatible workbook item URL via the site's default drive.
    // When drive_id is provided, resolves the site coordinates from /drives/{id}?$select=sharePointIds.
    // When drive_id is empty, falls back to /me/drive path (delegated auth only).
    std::string ResolveWorkbookItemUrl(const std::string &file_path, const std::string &drive_id);
};

} // namespace erpl_web
