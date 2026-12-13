"""Exercise the offline gate with edited copies of real Saved Examples."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]


class ExampleContractTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.collections = shutil.copytree(ROOT / "postman/collections", Path(temp.name) / "collections")

    def check_gate(self):
        return subprocess.run(
            [sys.executable, str(ROOT / "scripts/check-api-contract.py"), "--skip-cli-lint",
             "--collections-dir", str(self.collections)],
            capture_output=True, text=True,
        )

    def test_models_response(self):
        example = next(self.collections.rglob("*模型列表*.resources/examples/*.example.yaml"))
        data = yaml.safe_load(example.read_text(encoding="utf-8"))
        result = self.check_gate()
        self.assertEqual(result.returncode, 0, result.stderr)
        for payload, field in [
            ({"models": "invalid"}, "models"),
            ({}, "models"),
            ({"models": [{"model": "test", "provider": 1}]}, "models[0].provider"),
        ]:
            with self.subTest(payload=payload):
                data["response"]["body"]["content"] = json.dumps(payload)
                example.write_text(yaml.safe_dump(data), encoding="utf-8")
                result = self.check_gate()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(str(example), result.stderr)
                self.assertIn("GET /api/models 200", result.stderr)
                self.assertIn(field, result.stderr)

    def test_error_status_selects_its_own_response(self):
        example = next(self.collections.rglob("*模型列表*.resources/examples/*.example.yaml"))
        data = yaml.safe_load(example.read_text(encoding="utf-8"))
        data["response"]["statusCode"] = 401
        for content, diagnostic in [
            ('{"code":"unauthenticated","error":"请先登录。"}', None),
            ('{"models":[]}', "code"),
            ('{"code":', "JSON"),
        ]:
            with self.subTest(content=content):
                data["response"]["body"]["content"] = content
                example.write_text(yaml.safe_dump(data), encoding="utf-8")
                result = self.check_gate()
                if diagnostic is None:
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertEqual(result.returncode, 1, result.stdout)
                    self.assertIn("GET /api/models 401", result.stderr)
                    self.assertIn(diagnostic, result.stderr)


if __name__ == "__main__":
    unittest.main()
