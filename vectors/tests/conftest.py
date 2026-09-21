from __future__ import annotations

import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
if str(REPO) not in sys.path:
    sys.path.insert(0, str(REPO))

DIRECTED = sorted((REPO / "vectors" / "directed").glob("*.yaml"))
PLANTED_BUG_RUNNER = f"{sys.executable} -m vectors.tests.planted_bug"


@pytest.fixture(scope="session")
def directed_vecs(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """All directed vectors compiled once into a temp dir."""
    from vectors.compile import compile_file
    out = tmp_path_factory.mktemp("directed")
    for y in DIRECTED:
        compile_file(y).write(out)
    return out
