"""Environment facts recorded in every summary."""

from pathlib import Path

import pytest

from harness import common


def test_git_commit_from_env_without_dot_git(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    # The build host's tree is a snapshot without .git; tools/wsl exports the commit instead.
    monkeypatch.setattr(common, "REPO", tmp_path)
    monkeypatch.delenv("GITHUB_SHA", raising=False)
    monkeypatch.setenv("CHIPSIM_GIT_COMMIT", "0123abcd")
    g = common.git_info()
    assert g["commit"] == "0123abcd" and g["source"] == "CHIPSIM_GIT_COMMIT"
    monkeypatch.delenv("CHIPSIM_GIT_COMMIT")
    assert common.git_info()["commit"] is None
