#!/usr/bin/env python3
"""Check data isolation and cleanup with two overlapping regression runs."""

from contextlib import ExitStack

from tests.support.databases import start_databases


def write_fixture(databases, value):
    databases.mysql("CREATE TABLE fixture_value (value INT NOT NULL);")
    databases.mysql(f"INSERT INTO fixture_value VALUES ({value});")
    databases.redis("SET", f"{databases.namespace}:fixture-value", str(value))


def check_fixture(databases, expected):
    assert databases.mysql("SELECT value FROM fixture_value;") == str(expected)
    assert databases.redis("GET", f"{databases.namespace}:fixture-value") == str(expected)


def check_removed(databases, observer):
    schemas = observer.mysql(
        f"SELECT SCHEMA_NAME FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = '{databases.database}';",
        use_database=False,
    )
    assert not schemas, f"test database survived cleanup: {schemas}"
    assert observer.redis("EXISTS", f"{databases.namespace}:fixture-value") == "0"


def main():
    with ExitStack() as later:
        with ExitStack() as earlier:
            first = start_databases(earlier)
            write_fixture(first, 1)
            second = start_databases(later)
            assert (first.mysql_port, first.redis_port) == (second.mysql_port, second.redis_port)
            assert (first.mysql_container, first.redis_container) == (second.mysql_container, second.redis_container)
            write_fixture(second, 2)
            check_fixture(first, 1)
            check_fixture(second, 2)
        check_removed(first, second)
        check_fixture(second, 2)
    check_removed(second, second)
    print("PASS overlapping regression runs reuse endpoints and clean up their own data")


if __name__ == "__main__":
    main()
