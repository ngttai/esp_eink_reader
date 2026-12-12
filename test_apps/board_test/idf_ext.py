# The board test uses the project's idf.py extension (gen-bmgr-config for the vendored board); one copy, at the root.
import importlib.util
from pathlib import Path

_spec = importlib.util.spec_from_file_location('esp_reader_idf_ext', Path(__file__).resolve().parents[2] / 'idf_ext.py')
_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mod)
action_extensions = _mod.action_extensions
