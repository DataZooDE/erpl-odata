PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=erpl_odata
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

VCPKG_TOOLCHAIN_PATH?=${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

ifeq ($(OS),Windows_NT)
    SKIP_TESTS=1
endif

# Fast incremental build for local development.
# Skips cmake reconfiguration (and the vcpkg compiler-hash check that comes with it)
# when the build directory is already configured. Ninja detects CMakeLists.txt changes
# on its own and re-runs cmake automatically when needed.
# (Keyed on CMakeCache.txt, not build.ninja: the default Makefiles generator never writes build.ninja,
# which made every plain 'make dev' reconfigure.)
# Use 'make debug' to force a full reconfigure (e.g. after adding a new dependency).
# Requires the extension tests to be enabled (the default): it builds unittest and erpl_odata_tests.
#
# Builds the three binaries this workflow runs (the 'duckdb' shell, the SQLLogicTest runner
# and the C++ tests) instead of 'all'. 'all' also builds DuckDB-internal tools such as
# plan_serializer, whose link can fail on a newer toolchain (duplicate
# BufferedFileWriter::DEFAULT_OPEN_FLAGS with gcc 16). That failure aborts the build before
# the shell is relinked, leaving ./build/debug/duckdb stale and silently running old code.
.PHONY: dev
dev:
	@if [ ! -f build/debug/CMakeCache.txt ]; then \
		echo "Build directory not configured yet — running full cmake configure..."; \
		mkdir -p build/debug && \
		cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_DEBUG_FLAGS) $(VCPKG_MANIFEST_FLAGS) \
			-DCMAKE_BUILD_TYPE=Debug -S $(DUCKDB_SRCDIR) -B build/debug; \
	fi
	cmake --build build/debug --config Debug --parallel --target shell unittest erpl_odata_tests

# Relink ./build/debug/test/unittest, the SQLLogicTest runner.
#
# 'duckdb', 'unittest' and 'erpl_odata_tests' are separate ninja targets. Building one does
# NOT build the others, so a session that builds a single target after a source change
# leaves the other binaries stale - and a stale unittest runs your SQL tests against code
# from before the fix, which looks exactly like a real behavioural bug (GitHub #172).
# Every target that invokes the runner depends on this one.
.PHONY: unittest
unittest:
	cmake --build build/debug --config Debug --parallel --target unittest

release_win: ${EXTENSION_CONFIG_STEP}
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_RELEASE_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DCMAKE_BUILD_TYPE=Release -S $(DUCKDB_SRCDIR) -B build/release
	cmake --build build/release --config Release --parallel

# Every live target runs its files through scripts/run_live_sql.sh, never through the bare
# runner. DuckDB's unittest SKIPS (exit 0) any file whose error contains "HTTP" or
# "Unable to connect" - which is nearly every real failure against a live service - so a
# Graph 500 read as a green skip (GitHub #276). The script disables that skip list, runs
# each file on its own, and fails any skip that is not a require-env whose variable is
# genuinely unset. Without credentials every file still skips cleanly.
LIVE_SQL = scripts/run_live_sql.sh

# Run the SAP integration tests against the local A4H sandbox.
#
# The ODP cases additionally need a provisioned ODP service, which a stock system does
# not have. Name it to opt in; leave the variables unset and those cases skip with a
# stated reason instead of failing:
#   ERPL_SAP_ODP_SERVICE     - e.g. Z_ODP_BW_1_SRV
#   ERPL_SAP_ODP_ENTITY_SET  - e.g. FactsOf0D_NW_C01
# The variables must be ABSENT, not empty, when there is no ODP service: sqllogictest's
# require-env skips only when getenv returns null, so exporting an empty value would run
# the ODP cases and fail them - exactly what the gate exists to prevent.
#
# Delta is a separate gate again, because being delta-capable is a property of the
# extractor rather than of ODP: only a CDS view carrying
# @Analytics.dataExtraction.delta.changeDataCapture.automatic makes the service expose a
# DeltaLinksOf entity set at all. A service named here must be one of those.
#   ERPL_SAP_ODP_DELTA_SERVICE     - e.g. Z_ODP_DL2_SRV
#   ERPL_SAP_ODP_DELTA_ENTITY_SET  - e.g. FactsOfZJRODPVSQL
# An empty variable inherited from the caller's environment must be removed, not just left
# out of the command line, or require-env still sees it as set.
ERPL_SAP_ODP_UNSET := $(foreach v,ERPL_SAP_ODP_SERVICE ERPL_SAP_ODP_ENTITY_SET ERPL_SAP_ODP_DELTA_SERVICE ERPL_SAP_ODP_DELTA_ENTITY_SET ERPL_SAP_EDM_TIME_PATH ERPL_SAP_EDM_TIME_COLUMN,$(if $($(v)),,-u $(v)))
# Edm.Time (#287): a V2 entity set with an Edm.Time property; a stock system has none, so it is opt-in too.
#   ERPL_SAP_EDM_TIME_PATH   - e.g. /sap/opu/odata/sap/ZAPI_OUTBOUND_DELIVERY_SRV/A_OutbDeliveryHeader (erpl-sap-demo)
#   ERPL_SAP_EDM_TIME_COLUMN - e.g. CreationTime
# ERPL_SAP_PASSWORD (the password of DEVELOPER) must be in the environment. One logon is tried first: SAP locks a user after a few
# wrong passwords, and every test file would send one.
ERPL_SAP_EDM_TIME_ENV := $(if $(ERPL_SAP_EDM_TIME_PATH),ERPL_SAP_EDM_TIME_PATH='$(ERPL_SAP_EDM_TIME_PATH)') \
                         $(if $(ERPL_SAP_EDM_TIME_COLUMN),ERPL_SAP_EDM_TIME_COLUMN='$(ERPL_SAP_EDM_TIME_COLUMN)')
ERPL_SAP_ODP_ENV := $(if $(ERPL_SAP_ODP_SERVICE),ERPL_SAP_ODP_SERVICE='$(ERPL_SAP_ODP_SERVICE)') \
                    $(if $(ERPL_SAP_ODP_ENTITY_SET),ERPL_SAP_ODP_ENTITY_SET='$(ERPL_SAP_ODP_ENTITY_SET)') \
                    $(if $(ERPL_SAP_ODP_DELTA_SERVICE),ERPL_SAP_ODP_DELTA_SERVICE='$(ERPL_SAP_ODP_DELTA_SERVICE)') \
                    $(if $(ERPL_SAP_ODP_DELTA_ENTITY_SET),ERPL_SAP_ODP_DELTA_ENTITY_SET='$(ERPL_SAP_ODP_DELTA_ENTITY_SET)')

test_debug_sap: unittest
	@test -n "$$ERPL_SAP_PASSWORD" || { echo "Set ERPL_SAP_PASSWORD to the password of DEVELOPER." >&2; exit 1; }
	@printf 'user = "DEVELOPER:%s"\n' "$$ERPL_SAP_PASSWORD" | curl -sSf -m 30 -o /dev/null -K - 'http://localhost:50000/sap/opu/odata/iwfnd/catalogservice;v=2/' \
		|| { echo "The one trial logon failed; no test was started." >&2; exit 1; }
	env $(ERPL_SAP_ODP_UNSET) ERPL_SAP_BASE_URL='http://localhost:50000' \
		$(ERPL_SAP_ODP_ENV) $(ERPL_SAP_EDM_TIME_ENV) $(LIVE_SQL) test/sql/sap/*.test

# The ODP tests on a stock A4H: creates what they need (see scripts/sap/odp_fixture.py; can be repeated), then runs them, then reads real
# changes as a delta (with the release build). SAP_LOCK=<file> is locked during each step, if others use the system as well.
.PHONY: setup_sap_odp test_sap_odp
setup_sap_odp:
	python3 scripts/sap/odp_fixture.py setup

test_sap_odp: unittest setup_sap_odp
	$(if $(SAP_LOCK),flock '$(SAP_LOCK)') env ERPL_SAP_BASE_URL='http://localhost:50000' \
		ERPL_SAP_ODP_SERVICE=Z_ODP_FCT_SRV ERPL_SAP_ODP_ENTITY_SET=FactsOfZJRODPVSQL \
		ERPL_SAP_ODP_DELTA_SERVICE=Z_ODP_DL2_SRV ERPL_SAP_ODP_DELTA_ENTITY_SET=FactsOfZJRODPVSQL \
		$(LIVE_SQL) test/sql/sap/odp_odata_*.test
	python3 scripts/sap/odp_fixture.py delta

# Run Microsoft 365 / Graph API integration tests against a real tenant.
# Requires environment variables sourced from an Azure App Registration with
# application permissions granted and admin-consented. See .env.microsoft.
#   ERPL_MS_TENANT_ID           - Directory (tenant) ID
#   ERPL_MS_CLIENT_ID           - Application (client) ID
#   ERPL_MS_CLIENT_SECRET       - Client secret value (not the secret ID)
#   ERPL_MS_SHAREPOINT_SITE_ID  - SharePoint site composite ID for SP tests
#   ERPL_MS_SHAREPOINT_LIST_ID  - SharePoint list ID within that site for SP tests
#   ERPL_MS_PLANNER_GROUP_ID    - Microsoft 365 group ID for Planner tests
#   ERPL_MS_PLANNER_PLAN_ID     - Planner plan ID within that group
#   ERPL_MS_EXCEL_SITE_ID       - SharePoint site ID containing the Excel test file
#   ERPL_MS_EXCEL_DRIVE_ID      - Drive ID within that site (from graph_show_drives)
#   ERPL_MS_EXCEL_FILE_PATH     - Relative path to .xlsx file within the drive
# Usage:
#   source .env.microsoft && make test_debug_ms
test_debug_ms: unittest
	$(LIVE_SQL) \
		test/sql/graph_entra_integration.test \
		test/sql/graph_planner_integration.test \
		test/sql/graph_sharepoint_integration.test \
		test/sql/graph_excel_integration.test \
		test/sql/graph_outlook_integration.test \
		test/sql/graph_teams_integration.test \
		test/sql/graph_excel_error_integration.test \
		test/sql/graph_sharepoint_error_integration.test \
		test/sql/graph_sharepoint_typed_read_integration.test

# The Microsoft integration tests that CREATE, UPDATE or DELETE data in the tenant. They are
# kept out of test_debug_ms so a read-only run never mutates anything; they additionally need
# the dedicated ERPL_MS_SHAREPOINT_TESTLIST_* / ERPL_MS_EXCEL_* targets to be sacrificial.
.PHONY: test_debug_ms_write
test_debug_ms_write: unittest
	$(LIVE_SQL) \
		test/sql/graph_excel_write_integration.test \
		test/sql/graph_sharepoint_write_integration.test \
		test/sql/graph_sharepoint_scalar_write_integration.test \
		test/sql/graph_sharepoint_attach_rw_integration.test \
		test/sql/graph_excel_workbook_attach_integration.test \
		test/sql/graph_excel_workbook_attach_name_integration.test

# Run Business Central integration tests against a live BC environment.
# Requires environment variables sourced from an Azure App Registration registered in BC.
# See .env.business_central for the required variables:
#   ERPL_BC_TENANT_ID    - Azure Directory (tenant) ID
#   ERPL_BC_CLIENT_ID    - Application (client) ID
#   ERPL_BC_CLIENT_SECRET - Client secret value
#   ERPL_BC_ENVIRONMENT  - BC environment name (e.g. 'Production')
#   ERPL_BC_COMPANY_ID   - Company GUID to run entity-read tests against
# Usage:
#   source .env.business_central && make test_debug_bc
test_debug_bc: unittest
	$(LIVE_SQL) \
		test/sql/business_central_integration.test \
		test/sql/business_central_error_integration.test

# What users see of the HTTP client: a DuckDB CLI with the release build's loadable extension against servers of our own on the
# loopback interface. Needs python3 and the openssl command, no network and no credentials. Override the binaries with ERPL_DUCKDB
# and ERPL_EXTENSION.
.PHONY: test_e2e
test_e2e:
	cd ${PROJ_DIR}test/e2e && ERPL_DUCKDB="$${ERPL_DUCKDB:-${PROJ_DIR}build/release/duckdb}" python3 -W ignore::ResourceWarning -m unittest discover -p 'test_*.py'

# Regression test for GitHub #45: when erpl_odata is consumed as a dependency (the duckdb
# submodule is absent from the fetched source), its dev-only C++ test target must NOT be
# built — otherwise test/cpp fails with "catch.hpp file not found". Pure CMake script,
# no toolchain/DuckDB configure required, so it runs identically on every platform.
.PHONY: test_build_guard
test_build_guard:
	cmake -DREPO_DIR='${PROJ_DIR}' -P test/cmake/test_cpp_tests_guard.cmake

# Check every SQL snippet and every function/setting/named-parameter name in README.md,
# docs/ and the Claude Code skills (plugins/erpl-odata/skills) against the built extension.
# Uses whichever of build/release/duckdb and build/debug/duckdb was built last (both link
# erpl_odata statically), so run `make dev` or `make release` first. Blocks that would reach
# a live system are parsed, not executed. Override the binary with
# DOCS_DUCKDB=/path/to/duckdb, and add DOCS_EXTENSION=/path/to/erpl_odata.duckdb_extension to
# check a stock DuckDB CLI against a loadable build (this is what CI does).
# Pass FILES="a.md b.md" to check only some files. The report is build/doc-snippets.tsv.
.PHONY: check_docs
check_docs:
	python3 scripts/check_doc_snippets.py \
		$(if $(DOCS_DUCKDB),--binary '$(DOCS_DUCKDB)') \
		$(if $(DOCS_EXTENSION),--extension '$(DOCS_EXTENSION)') \
		$(FILES)

# Validate the Claude Code marketplace and plugin manifests and the skills' frontmatter.
.PHONY: validate_plugin
validate_plugin:
	claude plugin validate .
	claude plugin validate plugins/erpl-odata

# Build and run the Catch2 suites of the datazoo-http submodule.
#
# That target is guarded on the submodule being the TOP-LEVEL cmake project, and erpl-odata
# add_subdirectory()s it - so the guard is false in every build this repo makes, and the
# suite was never compiled, let alone run. It is the only coverage of
# OAuth2CallbackHandler::ValidateState, the CSRF defence of the whole authorization_code
# flow, and of the PKCE/state token generator and the callback error page's HTML escaping.
#
# Configured standalone in its own build directory rather than folded into erpl_odata_tests:
# standalone is the configuration the guard already supports, so nothing in the submodule
# has to change. It needs Catch2 3 on the system; the target says so rather than silently
# doing nothing, which is how this went unnoticed in the first place. See GitHub #245.
OAUTH2_BUILD_DIR?=build/datazoo-http-tests

test_oauth2:
	@cmake -S datazoo-http -B ${OAUTH2_BUILD_DIR} > /dev/null || 		(echo "ERROR: could not configure datazoo-http standalone (is Catch2 3 installed?)"; exit 1)
	@cmake --build ${OAUTH2_BUILD_DIR} --parallel 4
	@test -x ${OAUTH2_BUILD_DIR}/test/datazoo_oauth2_unit_tests || 		(echo "ERROR: datazoo_oauth2_unit_tests was not built. Catch2 3 was probably not found, which is exactly the silent skip this target exists to prevent."; exit 1)
	ctest --test-dir ${OAUTH2_BUILD_DIR} --output-on-failure

# Run the statically linked C++ harness with an isolated writable HOME. DuckDB
# 1.x needs httpfs installed there for a few tests; the target does that once.
# ASAN_OPTIONS avoids a duplicate-symbol report from DuckDB's static test link.
TEST_CPP_BUILD_DIR ?= build/release
TEST_CPP_CONFIG ?= Release
AUDIT_TMPDIR ?= ${PROJ_DIR}tmp/audit_deprecations
.PHONY: audit_deprecations
audit_deprecations:
	mkdir -p '${AUDIT_TMPDIR}'
	cmake -S duckdb -B build/debug -DERPL_AUDIT_DEPRECATIONS=ON
	TMPDIR='${AUDIT_TMPDIR}' $(MAKE) debug

test_cpp: ${EXTENSION_CONFIG_STEP}
	cmake --build ${TEST_CPP_BUILD_DIR} --config ${TEST_CPP_CONFIG} --parallel 8 --target erpl_odata_tests
	mkdir -p '${PROJ_DIR}${TEST_CPP_BUILD_DIR}/test_home'
	@if [ ! -f '${PROJ_DIR}duckdb/src/include/duckdb/common/types/size.hpp' ]; then \
		cmake --build ${TEST_CPP_BUILD_DIR} --config ${TEST_CPP_CONFIG} --parallel 8 --target shell && \
		HOME='${PROJ_DIR}${TEST_CPP_BUILD_DIR}/test_home' ./${TEST_CPP_BUILD_DIR}/duckdb -c "INSTALL httpfs"; \
	fi
	HOME='${PROJ_DIR}${TEST_CPP_BUILD_DIR}/test_home' ASAN_OPTIONS=detect_odr_violation=0 ./${TEST_CPP_BUILD_DIR}/extension/erpl_odata/test/cpp/erpl_odata_tests

