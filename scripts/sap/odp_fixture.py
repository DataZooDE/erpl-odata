#!/usr/bin/env python3
"""The SAP side of the ODP tests: a table, a delta-capable CDS view and two ODP OData services, made with erpl-adt.

  setup    create or update everything, load the test data, check the services from outside (a fresh system: a few minutes)
  check    one logon, then the services' $metadata and their number of rows; changes nothing
  reset    put the table back to its 250 rows
  change   update, insert and delete one row each
  delta    the delta end to end: full load, changes in SAP, delta, MERGE; the result must equal SAP's table

Only objects of its own, all in $TMP: ZJR_ODP_DATA, ZJR_ODP_V, ZCL_ODP_DATA, ZCL_ODP_CHANGE, ZCL_ODP_PROVISION and the services
Z_ODP_FCT_SRV and Z_ODP_DL2_SRV with the classes that SAP generates for them.

Environment: ERPL_SAP_PASSWORD (required), SAP_HOST (localhost), SAP_PORT (50000), SAP_CLIENT (001), SAP_USER (DEVELOPER),
SAP_LOCK (a file to hold a lock on while using the system), ERPL_ADT (a local erpl-adt instead of the pinned release),
ERPL_DUCKDB and ERPL_EXTENSION (for `delta`; default: the release build), ERPL_RFC_EXTENSION (for `delta`, optional: the file
erpl_rfc.duckdb_extension for DuckDB 1.5.5, with SAP's RFC library in LD_LIBRARY_PATH; the copy is then compared with SAP's table
row by row, read over RFC).

One logon is tried before anything else, and nothing is tried twice: SAP locks a user after five wrong passwords.
"""
from __future__ import annotations

import base64
import fcntl
import http.cookiejar
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
ERPL_ADT_VERSION = "2026.11.25"  # logs off after each command; releases before 2026.11.22 leave one session per call
HOST, PORT = os.environ.get("SAP_HOST", "localhost"), os.environ.get("SAP_PORT", "50000")
CLIENT, USER = os.environ.get("SAP_CLIENT", "001"), os.environ.get("SAP_USER", "DEVELOPER")
BASE = f"http://{HOST}:{PORT}"
SERVICES = ["Z_ODP_FCT_SRV", "Z_ODP_DL2_SRV"]
ENTITY_SET = "FactsOfZJRODPVSQL"
ROWS = 250
# name, type, address, file; in the order in which they need each other
OBJECTS = [
    ("ZJR_ODP_DATA", "TABL/DT", "ddic/tables", "zjr_odp_data.tabl.abap"),
    ("ZJR_ODP_V", "DDLS/DF", "ddic/ddl/sources", "zjr_odp_v.ddls.abap"),
    ("ZCL_ODP_DATA", "CLAS/OC", "oo/classes", "zcl_odp_data.abap"),
    ("ZCL_ODP_CHANGE", "CLAS/OC", "oo/classes", "zcl_odp_change.abap"),
    ("ZCL_ODP_PROVISION", "CLAS/OC", "oo/classes", "zcl_odp_provision.abap"),
]


def password() -> str:
    value = os.environ.get("ERPL_SAP_PASSWORD")
    if not value:
        sys.exit(f"Set ERPL_SAP_PASSWORD to the password of {USER}.")
    return value


# One HTTP session for all requests, ended at the end: a request without its cookie opens a new one, each lives 30 minutes, and at
# 100 per user SAP refuses every write ("Service cannot be reached").
SESSION = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))


def get(path: str, timeout: int = 60) -> tuple[int, str]:
    login = base64.b64encode(f"{USER}:{password()}".encode()).decode()
    request = urllib.request.Request(BASE + path, headers={"Authorization": "Basic " + login, "sap-client": CLIENT})
    try:
        with SESSION.open(request, timeout=timeout) as answer:
            return answer.status, answer.read().decode()
    except urllib.error.HTTPError as error:
        return error.code, error.read().decode(errors="replace")


def logon() -> None:
    try:
        status, _ = get("/sap/opu/odata/iwfnd/catalogservice;v=2/", 120)
    except OSError as error:
        sys.exit(f"No answer from {BASE}: {error}")
    if status != 200:
        sys.exit(f"The one trial logon of {USER} at {BASE} failed (HTTP {status}); nothing was started.")


def adt(*args: str, accept: tuple[int, ...] = (0,)) -> tuple[int, str]:
    base = [os.environ["ERPL_ADT"]] if os.environ.get("ERPL_ADT") else ["uvx", f"erpl-adt=={ERPL_ADT_VERSION}"]
    run = subprocess.run([*base, "--host", HOST, "--port", PORT, "--client", CLIENT, "--user", USER, "--password-env",
                          "ERPL_SAP_PASSWORD", *args], capture_output=True, text=True)
    if run.returncode not in accept:
        sys.exit(f"erpl-adt {' '.join(args)} failed ({run.returncode}):\n{run.stdout}{run.stderr}")
    return run.returncode, run.stdout


def plain(source: str) -> str:
    return " ".join(source.split())  # SAP aligns the columns of a table's source


def run_class(name: str) -> str:
    out = adt("object", "run", name)[1].strip()
    print("  " + out.replace("\n", "\n  "))
    return out


def table_state(out: str) -> tuple[int, int]:
    found = re.search(r"rows=\s*(\d+) sum=\s*(\d+)", out)
    if not found:
        sys.exit("The class did not print the state of the table.")
    return int(found[1]), int(found[2])


def reset() -> None:
    out = run_class("ZCL_ODP_DATA")
    if table_state(out)[0] != ROWS:
        sys.exit(f"ZJR_ODP_DATA has {table_state(out)[0]} rows instead of {ROWS}.")
    if "changed=0" not in out:
        time.sleep(20)  # SAP records changes some seconds later (5 measured), also for a queue that was opened in the meantime


def check() -> None:
    for service in SERVICES:
        status, metadata = get(f"/sap/opu/odata/sap/{service}/$metadata")
        if status != 200:
            sys.exit(f"{service}: HTTP {status}. Run `odp_fixture.py setup`.\n{metadata[:400]}")
        for entity_set in (ENTITY_SET, "DeltaLinksOf" + ENTITY_SET):
            if f'<EntitySet Name="{entity_set}"' not in metadata:
                sys.exit(f"{service} has no entity set {entity_set}.")
        status, count = get(f"/sap/opu/odata/sap/{service}/{ENTITY_SET}/$count")
        if status != 200 or not count.strip().isdigit():
            sys.exit(f"{service}: {ENTITY_SET}/$count gave HTTP {status}: {count[:400]}")
        print(f"{service}: {ENTITY_SET}, {count.strip()} rows, with delta")


def setup() -> None:
    for name, kind, address, file in OBJECTS:
        uri, source = f"/sap/bc/adt/{address}/{name.lower()}/source/main", (HERE / file).read_text()
        found, current = adt("source", "read", uri, accept=(0, 2))
        if found == 0 and plain(current) == plain(source):
            print(f"{name}: unchanged")
            continue
        if found == 2:
            adt("object", "create", "--type", kind, "--name", name, "--package", "$TMP", "--description", "erpl-odata ODP test")
        adt("source", "write", uri, "--file", str(HERE / file), "--activate")
        print(f"{name}: {'created' if found == 2 else 'updated'}")
    reset()
    run_class("ZCL_ODP_PROVISION")
    check()


def sql(database: Path, statements: str) -> list[list]:
    """Run statements in a DuckDB CLI with the loadable extension; the rows of the last one."""
    build = ROOT / "build/release"
    cli = os.environ.get("ERPL_DUCKDB", str(build / "duckdb"))
    extension = os.environ.get("ERPL_EXTENSION", str(build / "extension/erpl_odata/erpl_odata.duckdb_extension"))
    script = f""".mode json
LOAD '{extension}';
CREATE SECRET sap (TYPE http_basic, USERNAME '{USER}', PASSWORD getenv('ERPL_SAP_PASSWORD'), SCOPE '{BASE}');
{statements}"""
    run = subprocess.run([cli, "-unsigned", "-bail", str(database)], input=script, capture_output=True, text=True,
                         env={**os.environ, "HOME": str(database.parent), "DATAZOO_DISABLE_TELEMETRY": "1"})
    if run.returncode != 0 or "Error" in run.stderr:
        sys.exit(f"DuckDB failed ({run.returncode}):\n{run.stdout[-2000:]}{run.stderr[-2000:]}")
    answers = re.findall(r"^\[.*?\]$", run.stdout, re.S | re.M)
    return [list(row.values()) for row in json.loads(answers[-1])] if answers else []


RFC_READER = """
import duckdb, json, os
db = duckdb.connect(config={"allow_unsigned_extensions": "true"})
db.execute("SET allow_persistent_secrets = false")
db.execute(f"LOAD '{os.environ['ERPL_RFC_EXTENSION']}'")
text = lambda name: "'" + os.environ[name].replace("'", "''") + "'"
db.execute(f"CREATE SECRET (TYPE sap_rfc, ASHOST {text('RFC_HOST')}, SYSNR '00', CLIENT {text('RFC_CLIENT')}, "
           f"USER {text('RFC_USER')}, PASSWD {text('ERPL_SAP_PASSWORD')}, LANG 'EN')")
print(json.dumps(db.execute("SELECT trim(ITEM_ID), trim(ITEM_NAME), ITEM_VALUE::INTEGER FROM sap_read_table('ZJR_ODP_DATA') ORDER BY 1").fetchall()))
"""


def rows_over_rfc() -> list[list]:
    with tempfile.TemporaryDirectory() as folder:  # the RFC library writes a log into the current folder
        run = subprocess.run(["uv", "run", "--no-project", "--with", "duckdb==1.5.5", "python", "-c", RFC_READER], cwd=folder,
                             capture_output=True, text=True, env={**os.environ, "RFC_HOST": HOST, "RFC_CLIENT": CLIENT, "RFC_USER": USER})
    if run.returncode != 0:
        sys.exit(f"ERPL could not read ZJR_ODP_DATA:\n{run.stderr[-2000:]}")
    return json.loads(run.stdout.strip().splitlines()[-1])


def delta() -> None:
    service = SERVICES[1]
    read = f"odp_odata_read('{BASE}/sap/opu/odata/sap/{service}/{ENTITY_SET}', secret='sap')"
    state = "SELECT count(*) AS n, sum(ItemValue)::BIGINT AS total FROM target;"
    reset()
    get(f"/sap/opu/odata/sap/{service}/TerminateDeltasFor{ENTITY_SET}?$format=json")  # a queue of an earlier run
    with tempfile.TemporaryDirectory() as folder:
        database = Path(folder) / "state.duckdb"  # the delta token is stored here, so each step below is a new process
        [[rows, total]] = sql(database, f"CREATE TABLE target AS SELECT * FROM {read};\n{state}")
        if (rows, total) != (ROWS, ROWS * (ROWS + 1) // 2):
            sys.exit(f"The full load has {rows} rows with sum {total}.")
        print(f"full load: {rows} rows")
        if sql(database, f"SELECT count(*) AS n FROM {read};") != [[0]]:
            sys.exit("The first delta is not empty although nothing was changed.")
        print("delta without a change: 0 rows")

        wanted, seen, end = table_state(run_class("ZCL_ODP_CHANGE")), {}, time.time() + 180
        while True:
            changes = sql(database, f"CREATE OR REPLACE TABLE changes AS SELECT * FROM {read};\n"
                                    "SELECT ItemId, ODQ_CHANGEMODE, ItemName, ItemValue FROM changes ORDER BY ODQ_ENTITYCNTR;")
            seen.update({row[0]: row[1] for row in changes})
            # the recipe of docs/ODP.md, word for word but for the names
            [[rows, total]] = sql(database, f"""BEGIN;
DELETE FROM target WHERE ItemId IN (SELECT ItemId FROM changes);
INSERT INTO target SELECT * FROM changes WHERE ODQ_CHANGEMODE <> 'D'
QUALIFY row_number() OVER (PARTITION BY ItemId ORDER BY ODQ_ENTITYCNTR DESC) = 1;
COMMIT;
{state}""")
            for row in changes:
                print("change:", row)
            if (rows, total) == wanted:
                break
            if time.time() > end:
                sys.exit(f"After 3 minutes the copy has {rows} rows with sum {total}, SAP has {wanted}.")
            time.sleep(5)  # SAP records changes in a job of its own
        if set(seen) != {"ITEM000001", "ITEM000002", "NEW0000001"} or seen["ITEM000002"] != "D" or list(seen.values()).count("D") != 1:
            sys.exit(f"Unexpected changes: {seen}")
        if sql(database, f"SELECT count(*) AS n FROM {read};") != [[0]]:
            sys.exit("The changes arrive twice.")
        if os.environ.get("ERPL_RFC_EXTENSION"):
            if sql(database, "SELECT trim(ItemId) AS i, trim(ItemName) AS n, ItemValue AS v FROM target ORDER BY 1;") != rows_over_rfc():
                sys.exit("The copy differs from SAP's table.")
            print("row by row the same as SAP's table read over RFC")
        print(f"after the MERGE: {rows} rows with sum {total}, as in SAP; the next delta is empty")
    reset()


COMMANDS = {"setup": setup, "check": check, "reset": reset, "change": lambda: run_class("ZCL_ODP_CHANGE"), "delta": delta}

if __name__ == "__main__":
    if len(sys.argv) != 2 or sys.argv[1] not in COMMANDS:
        sys.exit(__doc__)
    password()
    with open(os.environ.get("SAP_LOCK") or os.devnull, "a") as lock:
        if os.environ.get("SAP_LOCK"):
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                print("Someone else uses the system; waiting for", os.environ["SAP_LOCK"], flush=True)
                fcntl.flock(lock, fcntl.LOCK_EX)
        logon()
        try:
            COMMANDS[sys.argv[1]]()
        finally:
            get("/sap/public/bc/icf/logoff")
