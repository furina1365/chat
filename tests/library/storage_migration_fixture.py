"""Verify a Library BLOB upgrade and the persistence of its resulting files."""

import argparse
from contextlib import ExitStack
import hashlib
from http.client import HTTPConnection
from pathlib import Path
import re
import secrets
import tempfile
import time

from tests.support import admin, http
from tests.support.databases import HOST, start_databases


MIGRATIONS = http.ROOT / "backend/db/migrations"
BINARY = b"\x00legacy\xff\r\nbytes\x00"
TEXT = "Legacy content with crème brûlée\n".encode()
PUBLIC_TOKEN = "1" * 64
OWNER_TOKEN = "2" * 64


def seed_legacy_library(databases):
    databases.mysql("DROP TABLE library_items, library_quota_guard; ALTER TABLE users DROP COLUMN library_share_access;")
    for name in ("library", "share-permissions", "share-settings"):
        databases.mysql((MIGRATIONS / f"20261206-{name}.sql").read_text())

    now = time.time_ns() // 1_000_000
    item_expiry, share_expiry = now + 300_000, now + 240_000
    account_hash = admin.password_hash()
    databases.mysql(f"""
        INSERT INTO users (id, username, password_hash, created_at, updated_at)
        VALUES (42, 'library_legacy', '{account_hash}', {now}, {now});
        INSERT INTO library_items
          (id,user_id,kind,name,content,size_bytes,created_at,expires_at,request_id,content_hash,
           share_token,share_expires_at,share_access)
        VALUES
          (75,42,'file','legacy.bin',UNHEX('{BINARY.hex()}'),{len(BINARY)},{now},{item_expiry},'legacy-file',
           '{hashlib.sha256(BINARY).hexdigest()}','{PUBLIC_TOKEN}',{share_expiry},'public'),
          (76,42,'text','legacy note',UNHEX('{TEXT.hex()}'),{len(TEXT)},{now},NULL,'legacy-text',
           '{hashlib.sha256(TEXT).hexdigest()}','{OWNER_TOKEN}',{share_expiry},NULL);
    """)
    return now, item_expiry, share_expiry


def download(port, path, cookie=""):
    client = HTTPConnection(HOST, port, timeout=5)
    try:
        client.request("GET", path, headers={"Cookie": cookie})
        response = client.getresponse()
        body = response.read()
        http.require(response.status == 200, f"GET {path}: HTTP {response.status}: {body[:200]!r}")
        return body
    finally:
        client.close()


def verify_items(port, process, cookie, timestamps):
    now, item_expiry, share_expiry = timestamps
    owner = http.Chat(port, process)
    owner.cookie = cookie
    public = http.Chat(port, process)
    listing, _ = owner.api("/api/library/items", 200)
    items = {item["id"]: item for item in listing["items"]}
    http.require(listing["default_access"] == "owner", "Account default changed during migration")
    http.require(items == {
        "75": {"id": "75", "kind": "file", "name": "legacy.bin", "size": len(BINARY),
               "created_at": now, "expires_at": item_expiry, "access_override": "public"},
        "76": {"id": "76", "kind": "text", "name": "legacy note", "size": len(TEXT),
               "created_at": now, "expires_at": None, "access_override": None},
    }, f"Unexpected migrated listing: {items}")
    search, _ = owner.api("/api/library/items?q=CREME%20BRULEE", 200)
    http.require(search["items"] == [items["76"]], "Migrated text body could not be found by search")
    for item_id, token, access, content in ((75, PUBLIC_TOKEN, "public", BINARY), (76, OWNER_TOKEN, "owner", TEXT)):
        saved, _ = owner.api(f"/api/library/share?id={item_id}", 200)
        share = saved["share"]
        http.require(share is not None and (share["token"], share["access"], share["expires_at"])
                     == (token, access, share_expiry), f"Share changed during migration: {saved}")
        http.require(download(port, f"/api/library/content?id={item_id}", cookie) == content,
                     f"Owner download changed for item {item_id}")
        path = f"/api/library/shared?token={token}"
        if access == "owner":
            denied, _ = public.api(path, 401)
            http.require(denied["code"] == "share_login_required", f"Unexpected denial: {denied}")
        http.require(download(port, path + "&download=1", cookie if access == "owner" else "") == content,
                     f"Shared download changed for item {item_id}")


def payload_paths(databases, storage):
    storage_id = databases.mysql("SELECT storage_id FROM library_quota_guard WHERE id=1")
    http.require(re.fullmatch(r"[0-9a-f]{32}", storage_id), f"Invalid storage directory: {storage_id!r}")
    rows = databases.mysql("SELECT id,storage_key,content IS NULL FROM library_items ORDER BY id").splitlines()
    http.require(len(rows) == 2, f"Expected two migrated rows: {rows}")
    files = {}
    for row in rows:
        item_id, key, content_is_null = row.split("\t")
        http.require(re.fullmatch(r"[0-9a-f]{64}", key) and content_is_null == "1",
                     f"Payload was not moved to disk: {row}")
        files[item_id] = storage / storage_id / key
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    args = parser.parse_args()
    server = args.server.resolve()

    with ExitStack() as stack:
        databases = start_databases(stack)
        fresh_columns = databases.mysql("SHOW COLUMNS FROM library_items").splitlines()
        http.require(all(row.split("\t")[0] != "content" for row in fresh_columns), "Fresh schema contains a BLOB")
        timestamps = seed_legacy_library(databases)
        databases.mysql((MIGRATIONS / "20261206-storage.sql").read_text())
        storage = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="chat-library-migration-"))) / "files"
        config = http.server_config(databases, pool_size=4)
        config["server"].update(host=HOST, io_threads=2, worker_threads=2, business_threads=4)
        config["auth"]["secure_cookie"] = False
        config["models"] = [http.model_config("fixture", 1, 5)]
        config["library"].update(storage_dir=str(storage), retention_seconds=600)

        with http.server_process(server, config) as (port, process, _):
            http.wait_for_listener(port, process)
            _, cookie = http.Chat(port, process).api("/api/auth/login", 200, {
                "identifier": "library_legacy", "password": admin.PASSWORD,
            })
            http.require(cookie, "Legacy account login did not return a cookie")
            cookie = cookie.split(";", 1)[0]
            verify_items(port, process, cookie, timestamps)
            paths = payload_paths(databases, storage)
            http.require(paths["75"].read_bytes() == BINARY and paths["76"].read_bytes() == TEXT,
                         "Migrated disk payload differs from the original BLOB")

        orphan = paths["75"].parent / secrets.token_hex(32)
        orphan.write_bytes(b"unreferenced staged content")
        with http.server_process(server, config) as (port, process, _):
            http.wait_for_listener(port, process)
            http.wait_for("stale payload removal", 5, lambda: not orphan.exists())
            verify_items(port, process, cookie, timestamps)
            http.require(payload_paths(databases, storage) == paths, "Restart changed the files assigned to live items")
            http.require(paths["75"].read_bytes() == BINARY and paths["76"].read_bytes() == TEXT,
                         "Restart did not preserve both live files")


if __name__ == "__main__":
    main()
