"""Test model selection without importing Torch or loading weights."""
import importlib.util
import tempfile
import unittest
from pathlib import Path

SERVE = Path(__file__).resolve().parents[2] / "scripts/native/index_echo_serve.py"
spec = importlib.util.spec_from_file_location("index_echo_serve", SERVE)
serve = importlib.util.module_from_spec(spec)
spec.loader.exec_module(serve)


class IndexEchoSelectionTest(unittest.TestCase):
    def test_bootstrap_and_isolated_runtime(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            model = root / "Index-Echo-S2ST-2B"
            revision = serve.MODEL_REVISIONS["2B"]
            self.assertEqual(serve.selected_model(model, revision), (model, revision))
            self.assertEqual(serve.selected_model(model, revision, root / "missing"), (model, revision))

    def test_switch_and_rollback(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            selection = root / "model-selection"
            for name in ("9B", "2B"):
                selection.write_text(name + "\n")
                self.assertEqual(serve.selected_model(root / "Index-Echo-S2ST-2B",
                    serve.MODEL_REVISIONS["2B"], selection),
                    (root / f"Index-Echo-S2ST-{name}", serve.MODEL_REVISIONS[name]))

    def test_invalid_selection_fails_closed(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            selection = root / "model-selection"
            for invalid in ("", "../other", "4B", "/tmp/weights"):
                selection.write_text(invalid)
                with self.assertRaises(ValueError):
                    serve.selected_model(root / "Index-Echo-S2ST-2B",
                                         serve.MODEL_REVISIONS["2B"], selection)


if __name__ == "__main__":
    unittest.main()
