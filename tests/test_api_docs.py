"""API reference stays generated from the sources: python -m unittest discover -s tests."""
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class ApiDocsTests(unittest.TestCase):
    def test_api_docs_are_current(self):
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "gen_api_docs.py"), "--check"],
            capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        public_doc = ROOT / "CSForge_API.md"
        doc = (public_doc if public_doc.is_file() else ROOT / "docs" / "CSForge_API.md").read_text(encoding="utf-8")
        for name in ("csforge.log", "csforge.on", "csforge.after", "csforge.inventory.add_item",
                     "on_purchase", "on_bridge", "game_build", "csforge.py", "`install`"):
            self.assertIn(name, doc)


if __name__ == "__main__":
    unittest.main()
