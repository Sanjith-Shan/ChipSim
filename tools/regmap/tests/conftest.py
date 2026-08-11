from __future__ import annotations

import copy
import sys
from pathlib import Path
from typing import Any

import pytest
import yaml

# Make `tools.regmap` importable however pytest is started (pytest, python -m pytest, any cwd).
sys.path.insert(0, str(Path(__file__).resolve().parents[3]))

from tools.regmap.model import DEFAULT_SPEC, Spec, load

_RAW = yaml.safe_load(DEFAULT_SPEC.read_text())


@pytest.fixture(scope="session")
def spec() -> Spec:
    return load()


@pytest.fixture
def raw() -> dict[str, Any]:
    """A fresh, mutable copy of the YAML data."""
    return copy.deepcopy(_RAW)
