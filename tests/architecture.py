"""Check direct includes between first-party backend modules, without building the server."""

from graphlib import CycleError, TopologicalSorter
from pathlib import Path
import re
import unittest


BACKEND = Path(__file__).resolve().parents[1] / "backend"
INCLUDE = re.compile(r'^\s*#\s*include\s*["<]([^">]+)[">]')
VENDORED = {"llhttp", "nlohmann"}


def project_includes():
    for source in sorted(BACKEND.rglob("*")):
        if source.suffix not in {".cc", ".hpp"} or source.relative_to(BACKEND).parts[0] in VENDORED:
            continue
        for line, text in enumerate(source.read_text().splitlines(), 1):
            match = INCLUDE.match(text)
            if not match:
                continue
            name = match.group(1)
            target = source.parent / name
            if not target.is_file():
                target = BACKEND / name
            if target.is_file():
                yield source.relative_to(BACKEND), line, target.resolve().relative_to(BACKEND)


class ModuleBoundaries(unittest.TestCase):
    def test_backend_dependencies(self):
        graph = TopologicalSorter()
        forbidden = {
            "generation": {"http", "core", "net", "ServerConfig.hpp"},
            "http": {"core", "library", "attachments", "ServerConfig.hpp"},
            "runtime": {"core", "http", "generation"},
            "storage": {"library", "attachments"},
        }
        for source, line, target in project_includes():
            owner, dependency = source.parts[0], target.parts[0]
            if owner == dependency or dependency in VENDORED:
                continue
            with self.subTest(location=f"{source}:{line}", target=str(target)):
                self.assertNotIn("src", target.parts, "use the owning module's public headers")
                self.assertNotIn(dependency, forbidden.get(owner, ()))
            graph.add(owner, dependency)
        try:
            graph.prepare()
        except CycleError as error:
            self.fail(" -> ".join(error.args[1]))


if __name__ == "__main__":
    unittest.main()
