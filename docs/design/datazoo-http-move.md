# Moving erpl-odata to datazoo-http

Status: accepted. The questions of section 6 are decided.

`datazoo-http` is the renamed `datazoo-oauth2`. This repository uses its old client (`erpl_web::HttpClient` and the old
OAuth classes). This document says what depends on that client, what replaces it, and what a user will notice.

**Why now.** When a server drops a TLS connection while a large request is being sent, OpenSSL raises SIGPIPE and the whole
DuckDB process ends (`http_post` with a 3 MB body: 11 of 12 runs with release v2026.11.25). The new transport sends on a thread
that blocks signals, so the same event is an ordinary error.

**How facts are marked.** [M] was measured on 2.0.1 with a release build against a plain-HTTP server on the loopback interface.
Everything else was read in the code. Nothing here was measured on DuckDB 1.5.6, over TLS, or against a real service.

## 1. The parts afterwards

```text
 OData, ODP, Datasphere, SAC, Graph, Business Central,      http_* functions
 Dataverse, Delta Sharing                                          |
        |                                                          |
        +-------------------  product layer  ---------------------+
        |  HttpUrl, HttpRequest, HttpResponse, HttpAuthParams      |
        |  Send(): redirects, error texts, charset, trace          |
        |  Tokens: providers, secrets, error texts                 |
        +----------------------------------------------------------+
                                   |
        datazoo::http  (Exchange, Governor, pool, transport)
        datazoo::oauth2 (grants, token store, loopback listener)
```

One product layer, no second HTTP client: `Send()` has no socket, pool, retry loop or timer of its own.

| New file | Contents |
|---|---|
| `src/http_types.cpp` | `HttpUrl`, `HttpMethod`, `HttpRequest`, `HttpResponse`, `HttpAuthParams`: values only, no httplib |
| `src/http_send.cpp` | `HttpSender` (time-out, `url_encode`, "is a read") with `Send()`, and the process-wide pool, governors and transports |
| `src/oauth_tokens.cpp` | the providers (Microsoft Entra, SAP BTP), the token store, the browser login, today's error texts |
| `src/charset_converter.cpp` | moved from the library |

**What becomes of the old classes**

| Old class | Afterwards |
|---|---|
| `HttpUrl`, `HttpRequest`, `HttpResponse`, `HttpAuthParams` | move here: they are product code (OData headers, DuckDB row, secret types). Their httplib parts go |
| `HttpClient`, `HttpParams` | replaced by `HttpSender`, which about 30 files hold where they hold `HttpClient` today |
| `CharsetConverter` | moves here |
| `HttpCache`, `CachingHttpClient` | deleted: no production code uses them, only tests |
| `TimeoutHttpClient` | deleted: a deadline of the exchange replaces it |
| `HttpTlsPolicy` | the two settings move here and become part of the transport's configuration |
| `OAuth2FlowV2`, `OAuth2Server`, `OAuth2Config`, `OAuth2Tokens`, `OAuth2Utils` | deleted: `StartLogin`, `LoopbackListener`, `ExchangeCode` and the grants replace them. The SAP rules for client ids and URLs move here |
| `SacHttpPool` | deleted: an unsynchronised static client without a purpose |
| `OAuth2Browser` | stays in the library and is still used |

**Names.** The moved types get a namespace of their own (`erpl_odata`), with `using` declarations in `erpl_web`. The library still
has `erpl_web::HttpUrl` for other consumers. If both ended up in one binary, two different classes of one name would be undefined
behaviour, and this repository supports being linked together with other extensions.

**The query.** Cancelling, `enable_external_access` and DuckDB's HTTP log need the `ClientContext` of the running query. An
attached catalog outlives the query that created its client, so a context stored in the client would be the wrong one. Requests
always run on the thread of the query. Therefore every table function and catalog entry point opens a `QueryScope(context)`, and
`Send()` reads it. `Send()` without a scope is refused, so a forgotten entry point fails in the tests instead of skipping the
access check. A test sends through every registered function to prove that none is missing.

**Library changes** (branch `feat/for-odata`, each with tests)

1. A CMake option that leaves the old client out of `datazoo_oauth2`. Today a consumer always compiles it.
2. Response header names as the server sent them. The transport lower-cases them, which would break
   `headers['Content-Type']` in SQL. Optional, so that other consumers see no change.
3. Basic client authentication without percent-encoding (section 4).
4. Only if question 3 is answered so: a `Host` header set by the caller.

**Build.** `DATAZOO_HTTP_TRANSPORT=ON`, `zlib` in `vcpkg.json`, submodule path and URL `datazoo-http` instead of
`datazoo-oauth2` (also in CMake, Makefile, CI and docs). CI can only fetch the submodule once its commit is on GitHub.
The transport brings its own httplib 0.53.1 in its own namespace where DuckDB's is older, so 1.5.6 behaves like 2.0.1.

## 2. Every place that sends a request

"Verbatim" sends the URL as it was composed; "encoded" is `url_encode=true`, where httplib encodes the path and rebuilds the query.
All reads are repeated, all writes only if the server cannot have acted (section 3).

| Place | Requests | Today | Afterwards |
|---|---|---|---|
| `web_functions.cpp`: `http_get`, `http_head` | GET, HEAD | encoded unless `url_encode := false`; `timeout`, `headers`, `accept`, `auth` | read |
| `web_functions.cpp`: `http_post`, `http_put`, `http_patch`, `http_delete` | with body | encoded; sent once per bind | write |
| `odata_client.cpp`: pages, service document | GET | verbatim; version headers, `Prefer: odata.maxpagesize`; credentials only for the service's origin | read |
| `odata_client.cpp`: `$metadata` | GET | verbatim or encoded, by caller; `Connection: close`; own loop of 3 tries around the client's 3; a 404 tries the parent path | read; one loop for transport errors, 429, 502, 503, 504; the outer loop only for other 5xx; no `Connection: close` |
| `odata_client.cpp`: `ProbeUrl`; `odata_read_bind_data.cpp`: first page | GET | verbatim | read |
| `odata_attach_functions.cpp`, `odata_catalog.cpp` | GET | encoded | read, still encoded |
| `odp_request_orchestrator`, `odp_http_request_factory`, `odata_odp_functions.cpp` | GET with `Prefer: odata.track-changes`, delta links, 202 polling | verbatim; own 202 loop with `Retry-After` and same-origin `Location` | read; the 202 loop stays, its wait can be cancelled (question 5) |
| `datasphere_client.cpp`, `datasphere_read.cpp`, `datasphere_catalog.cpp` (8 direct requests) | GET | mostly encoded, metadata verbatim | read, encoding per place as today |
| `sac_client.cpp`, `sac_catalog.cpp`, `sac_read_functions.cpp` | GET | encoded | read |
| `graph_client.cpp` for Excel, SharePoint, Outlook, Planner, Entra, Teams | GET, POST, PATCH, DELETE | verbatim; server-supplied links checked for origin | GET read, others write |
| `graph_excel_client.cpp`: session polling | GET | sleeps between polls | the wait can be cancelled |
| `business_central_client`, `_functions`, `_catalog` | GET through the OData client | verbatim, the catalog encoded | read |
| `dataverse_client` | GET through the OData client | verbatim | read |
| `delta_share_client.cpp` | GET lists and metadata, POST `query` and `changes` | encoded; 30 s time-out; `Content-Type` given twice | read, also the two POSTs, which only ask; header once |

OData itself is read-only here: there is no OData write to test. The writes are `http_*` and Graph. Parquet files of Delta Sharing
are read by DuckDB, not by this client.

## 3. What a user notices

**Bugs and security problems that end with the move**

| Subject | Before | After |
|---|---|---|
| Server drops a TLS connection during an upload | the DuckDB process ends | `Failed to write connection error for HTTP POST to '...': <reason>`. If the server said why before it hung up, that answer |
| POST, PUT, PATCH, DELETE after a time-out, broken connection, 408, 418, 503 or 504 | sent up to 3 times: possible duplicates [M: broken connection and each status, with POST] | sent once. Repeated only after 429 or if it never left |
| Authorization code | the same: a code works once, so the repeat hides the real error | sent again only if the site cannot have seen it |
| `headers := MAP{'Authorization': ...}` with trace level DEBUG | the token is in the trace [M] | `Bearer ***`; other headers by the known list of names |
| `SET enable_external_access = false` | `http_get(..., auth := ...)` still sends [M] | **breaking:** every request of the extension is refused, tokens and browser logins too: `<host> cannot be reached: enable_external_access is false in this session` |
| gzip answers | "Unsupported Content-Encoding error" after 3 requests [M] | requested and decoded |
| `charset=ISO-8859-15` | read as ISO-8859-1, so `€` becomes `¤` [M] | `€` |
| `charset=iso-8859-1`, the usual spelling | non-ASCII content arrives empty [M] | converted; charset names ignore case |
| Token endpoint answers with a redirect | followed; with 307 and 308 the body with the client secret goes to the other site | an error |
| Datasphere login after its token has ended | the browser opens every time | renewed with the stored refresh token; the browser only if that is refused |
| Several queries need a Datasphere login at once | each opens a browser, all but one fail because the port is in use | one after the other; a renewed login serves all of them |
| `token_url` in a Datasphere secret | only for client credentials | also for the code of a browser login and for refresh tokens |
| Token endpoint error for Datasphere | repeats the raw answer | status and the site's description, without secrets |
| Datasphere login whose answer is lost on the way | (the browser opened every time) | the old refresh token is sent once more, and again by the next statement. The browser opens only if the server refuses it |
| Datasphere token refused by the service (client credentials) | every statement fails until it ends | a new one is asked for, within the statement and after it |
| `CONFIG_FILE` of a Datasphere secret | read whatever DuckDB allows | obeys `enable_external_access`, `allowed_paths` and `allowed_directories` |
| `UPDATE` on an attached SharePoint list | INTERNAL error, the database is unusable [M] | works; `id` cannot be changed |
| `INSERT`, `UPDATE`, `DELETE ... RETURNING` on SharePoint, `INSERT ... RETURNING` on Excel | uninitialised memory | `RETURNING is not supported for ...`, before anything is written |
| Delta Sharing lists | read only from `shares`, `schemas`, `tables`; the protocol's `items` gave no rows; one page | both, every page |
| Delta Sharing answers that are cut off, or a web page | 0 rows, or some | an error |
| Parameters of a Datasphere view with a space, `&`, `/`, `?`, `#` or `%` | a broken or another address | encoded. Who encoded them by hand must write them plainly now |
| `$filter` or `$expand` with a filter in the address of `odata_read` | encoded twice as soon as columns were left out: HTTP 400 [M] | encoded once |
| Such a `$filter` and a `WHERE` | (the same error; the `WHERE` would have been lost) | both hold |
| `WHERE c > 5 ORDER BY c LIMIT 2` on DuckDB 2.0 | "Unsupported filter type" [M] | the condition goes to the service, DuckDB does the rest |
| New refresh token without `expires_in` (Entra) | lost | stored |
| Prepared `http_get` that was redirected | the next execution asks the redirect's target directly [M] | starts at the given URL each time |

**Different, on purpose**

| Subject | Before | After |
|---|---|---|
| Reads after 502 | returned at once [M: with POST] | up to 3 tries, then returned as before |
| 418 | 3 tries, then an error [M] | 1 try, the same error (question 2) |
| `Retry-After` | ignored: 3 tries within 0.1 s [M] | waited for, up to 60 s each time. A 429, or a 503 with `Retry-After`, also pauses other requests of the same login to the same site, but none longer than its own time-out. A 503 without it concerns that request only |
| Pauses between tries | 0, then 100 ms [M] | 100 ms, then 200 ms |
| Connections | a new one for each request and redirect [M] | reused for reads |
| Ctrl-C | waits for the request | ends a read at once; a write that has left is waited for. An Excel workbook session is still closed, for up to 10 s, and without waiting for a pause. Who waits for a catalog that another query loads can stop, too |
| Delta Sharing time-out (30 s) | reported only after the request has ended by itself | reported after 30 s |
| `User-Agent` | `cpp-httplib/0.53.1` [M] | `erpl-odata/<version>`, unless given in `headers` |
| `Accept-Encoding` | sent empty [M] | `gzip`, unless given in `headers`. A decoded answer shows no `Content-Encoding` and `Content-Length` in `headers` |
| Encoded queries on DuckDB 1.5.6 | httplib 0.27 rebuilds the query by other rules than 0.53.1 | both lines send what 2.0.1 sends today |
| `url_encode := false` with a raw space in the URL | a broken request line is sent | an error: write `%20` |
| Largest answer | no limit | 4 GiB after decoding, which a DuckDB string cannot exceed anyway |
| Microsoft tokens (client credentials) | a new token for every use | kept in memory until a minute before they end. A 401 or 403 drops the token, and `CREATE OR REPLACE SECRET` starts with a new one |
| A client credentials token refused with 401 | error | reads and writes ask for one new token and go on, unless the secret was changed or dropped since |
| Write of many rows that fails or is interrupted | the error | also how many rows are written, and whether the next may be, too; after Ctrl-C on stderr |
| No answer | `<reason> error for HTTP GET to '<url>'` | the same, then `: ` and what exactly went wrong |
| IPv6 addresses such as `https://[::1]/` | cannot connect [M] | work. Plain `http` to one is still refused where a login goes along |
| Several Datasphere logins at once | (each opened a browser) | wait only for the same login; browser logins are one at a time |
| Order of the entries in the `headers` map of an answer | alphabetical | as the server sent them |
| `Host` in `headers` after a redirect to another origin | sent along | dropped |
| `$metadata` answered with 5xx other than 502, 503, 504 | 3 tries | 3 tries; 502, 503 and 504 are no longer multiplied by the tries of the client |
| Login page and printed instructions | with emojis, on stdout | same steps, library page, no emojis, on stderr. Listens on `127.0.0.1` and `[::1]` |
| DuckDB's HTTP log | empty | one entry per try, without query values and headers |
| `ALTER TABLE ... ADD PRIMARY KEY` or `UNIQUE` on an attached table | `BindAlterAddIndex not supported by this catalog` | the message names the statement and the catalog |
| Trace | also TLS details and hex dumps (`HTTP_TLS`, `HTTP_WIRE`) | these two components end; `HTTP_REQUEST`, `HTTP_RESPONSE`, `HTTP_REQUEST_REPRO` stay |

**Stays, and is pinned by tests before anything moves**

- Error texts: `<reason> error for HTTP <method> to '<url>'` (IO Error, now with more after it) and `Request returned HTTP <n> for HTTP <method> to '<url>'`
  (HTTP Error, for 408, 418, 429, 503, 504). Other statuses are rows [M]. Our own code reads these texts
  (`odata_error_mapping.cpp`, `business_central_errors`).
- Redirects: 301, 302, 303, 307, 308, at most 10; 301 to 303 turn a write into a GET without body [M: 302]; relative `Location`;
  a target with spaces or control characters is refused. On another origin (scheme, host or port) `Authorization`, cookies, API
  key and CSRF headers are dropped. A secret in a header with another name still travels, as today.
- `url` is the final URL [M]; of repeated headers the first counts [M]; header names keep the server's spelling [M].
- A user's `Authorization` header wins over `auth` and secrets [M]. It becomes the login of the exchange, bound to that origin.
- `timeout`: milliseconds, separately for connecting and for each wait on the line; default 30 s; 3 tries, so up to 3 times that.
- Encoded URLs, byte for byte as on 2.0.1 [M]: path `%20 %C3%BC %2C %3B %27`; query space as `+`; pinned with a table of cases.
- TLS: verification on, `erpl_ca_cert_file` replaces the system's store, `SSL_CERT_FILE`, then the system's; `/etc/pki/tls/cacert.pem` is no longer searched.
- Proxies: neither `HTTP_PROXY` nor DuckDB's `http_proxy` has an effect [M] (question 4).
- Binary answers as `BINARY_CONTENT_BASE64:`; a login in the URL (`http://user:password@host`) is ignored [M].

**Requests at the same time.** The governor allows one request per site unless a scan announces more. Today there is no limit, so
each site's governor gets a high ceiling once, and only a throttling site lowers it.

## 4. Every place that gets a token

| Login | Today | Afterwards |
|---|---|---|
| Entra client credentials (Graph, Business Central, Dataverse) | POST per use | `ClientCredentialsGrant`, token store |
| Entra refresh token (delegated) | POST, stored in the secret at once | `RefreshGrant`, stored in the secret as today. Entra accepts an old refresh token again, so a refresh may be repeated |
| Graph browser login at `CREATE SECRET` | `OAuth2FlowV2`, `http://localhost:8080/callback` | `LoopbackListener` and `ExchangeCode` |
| Datasphere client credentials | POST with Basic, `token_url` checked against foreign hosts, token stored in the secret | `ClientCredentialsGrant`; check and storage stay |
| Datasphere browser login | `OAuth2FlowV2`, port 65000; the stored refresh token is never used, a new login opens every time | listener and exchange; question 6 for the refresh token |
| SAC, `http_basic`, `http_bearer`, Delta Sharing profile | a given token or password | a fixed login, bound to the origin |

- **Basic authentication for SAP.** The library percent-encodes the client id and secret, as RFC 6749 says. Today they go out raw. SAP
  client ids contain `!` and `|`, so the bytes would change, and I expect SAP's login service to refuse that. Hence library change 3.
  Tests pin today's bytes.
- **Error texts** such as `Microsoft Entra token endpoint returned HTTP 401: ...` stay. The library's error has no status, so the
  product takes it from the exchange's observer.
- **Redirect URIs.** `http://localhost` without a port means port 65000 or 8080 today. The library reads it as port 80, so the
  product fills in the port first.
- **Which login a token belongs to** is a hash of tenant, client id, client secret, scope and, for a user's login, an id of the login.
  A changed secret therefore never finds an old token.

## 5. Order of work

1. **Pin.** Tests on the old code for section 3 "stays", with local servers. They run against a loadable extension, so the same tests
   judge old and new.
2. **Crash tests, red on the old code** over TLS with a local server: `http_post`, `http_put`, `http_patch`, a token request, Delta
   Sharing, a Graph write (through the existing test seam). Each table row under "bugs" gets a red test as well.
3. **Library** changes on `feat/for-odata`; submodule, CMake, zlib.
4. **Types and charsets** move, nothing else changes.
5. **`Send()`** replaces `HttpClient` everywhere; then `QueryScope`, access check and log.
6. **Tokens** move, one login after the other.
7. **Delete** the old classes and their tests, switch the old sources off, and check with `nm` that no old symbol is left.
8. **Prove**: all suites on 2.0.1 and 1.5.6, sanitizers, and time and memory of a large paged read with `test/perf/odata_page_*.py`,
   old against new.

**Measured** on 2.0.1, plain HTTP over loopback, 200000 rows, old and new in turn, on a machine that was not idle; medians, old / new:

| Rows per page | Time in s (5 runs) | Highest resident memory in MB (runs) |
|---|---|---|
| 100 | 3.68 / 3.48 | 152 / 157 (24) |
| 2000 | 2.09 / 2.09 | 106 / 114 (7) |
| 20000 | 2.22 / 2.21 | 286 / 292 (7) |
| 200000 | 3.24 / 3.08 | not measured again |
| `http_get`, 56 MB | 1.17 / 1.13 | not measured again |

The same scan varies by up to 100 MB from run to run, with the old client too, so single runs say little. Without the library's
"the caller's thread allocates large bodies" the new client needed 334 MB with 20000 rows per page.

**Risks**

- A connection that the server closed while it was idle. The library repeats reads and never uses such a connection for writes.
- Windows and macOS are only built by CI, which does not run here.
- The telemetry library has an httplib client of its own and also writes over TLS. It is not part of this move and could still raise
  SIGPIPE.

## 6. Decisions

1. **`enable_external_access = false` refuses every request of this extension**, tokens and browser logins included. There is no
   setting that makes an exception. The error names the setting. This is a **breaking change** for setups that relied on the gap, and
   the pull request has to list it as one.
2. **418** is not repeated any more; **408** is, but only for reads.
3. **`Host`, `Connection`, `Content-Length` in `headers`:** `Host` keeps working. The connection, the certificate and the login still go
   by the origin of the URL, and a redirect to another origin drops the header. `Connection` and `Content-Length` are ignored.
4. **Proxies** stay without effect. `docs/TLS.md` says so.
5. **ODP initial load:** still repeated after a time-out. A repeat could open a second subscription in SAP. **Untested**: that needs an
   SAP system.
6. **Datasphere refresh token:** used before the browser opens again. If it is refused, the browser opens as before. SAP takes a refresh
   token once. If the answer is lost, it held the only successor, so sending the old one again cannot lose anything more: it works if
   the server had not got that far, and otherwise the server says so. It is sent twice in one statement, then the statement fails, and
   the next one tries again.
7. **Tests that use public servers:** transport tests use the local server. The others stay, and pass on both DuckDB lines. They
   showed the filter that was encoded twice.
8. **What makes a whole site pause:** 429, and 503 with `Retry-After`. A 503 alone also comes from one broken page or a service that is
   down, and then a pause would only hold up what works.
9. **A refused token** (401, 403) is dropped at once. After a 401 the request goes on with a new one. After a 403 it does not, as a new
   token has the same rights in most cases; the next statement gets one, which has a right that was granted in the meantime.
10. **How many rows are written.** Nothing takes back rows in SharePoint or Excel. The error names the rows that the service confirmed.
    It adds that the next may be written if the request had left and its answer did not come, or was a 5xx. After Ctrl-C, or if the
    source of the rows fails, DuckDB reports an error of its own; then the count goes to stderr.

**Known, and not changed here**

- **ODP delta token.** `odp_odata_read` moves the stored delta token on when the last page is read, on a connection of its own. If the
  statement around it (`INSERT INTO ... SELECT`) is rolled back afterwards, the next read starts behind rows that nobody has. Proposal:
  store the new token as "read, not confirmed", and confirm it with the next successful call or with the commit of the transaction;
  until then the old one stays, and SAP keeps its delta for it.
- **Several queries renew one refresh token.** They wait for each other in this process, but the secret is written in the transaction of
  each query. Two that do it at the same time can still end with DuckDB's `write-write conflict`. The new tokens are not lost, they are
  in memory. Proposal: write them to the secret in a transaction of their own, by the one that got them, and never fail a query for it.

**Rules for `QueryScope`.** It is per thread and nests. It is opened in every callback that can send (bind, init, scan, catalog entry
points, secret creation), restores the outer one when it ends, also after an exception, and is never kept longer than the callback.
