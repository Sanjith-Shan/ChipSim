"""Build staleness: content hashing, dependency order, stamps."""

from pathlib import Path

import pytest

from harness import build
from harness.common import parse_versions


def tree(tmp: Path) -> Path:
    (tmp / "src" / "sub").mkdir(parents=True)
    (tmp / "src" / "a.c").write_text("int a;\n")
    (tmp / "src" / "sub" / "b.c").write_text("int b;\n")
    (tmp / "src" / "__pycache__").mkdir()
    (tmp / "src" / "__pycache__" / "x.pyc").write_bytes(b"junk")
    (tmp / "script.sh").write_text("#!/bin/sh\n")
    return tmp


def h(repo: Path, versions: list[str] = [], deps: list[str] = []) -> str:  # noqa: B006
    return build.hash_inputs(repo, ["src", "script.sh"], versions, ["script.sh"], deps)


def test_hash_is_deterministic_and_content_based(tmp_path: Path) -> None:
    repo = tree(tmp_path)
    first = h(repo)
    assert h(repo) == first
    (repo / "src" / "__pycache__" / "x.pyc").write_bytes(b"other junk")
    assert h(repo) == first, "caches are not inputs"
    (repo / "src" / "a.c").touch()
    assert h(repo) == first, "mtime alone does not make a component stale"
    (repo / "src" / "a.c").write_text("int a = 1;\n")
    assert h(repo) != first


def test_hash_sees_renames_versions_and_deps(tmp_path: Path) -> None:
    repo = tree(tmp_path)
    base = h(repo)
    assert h(repo, versions=["QEMU_TAG=v11.1.4"]) != base
    assert h(repo, deps=["0" * 64]) != base
    (repo / "src" / "a.c").rename(repo / "src" / "c.c")
    assert h(repo) != base


def test_missing_input_is_hashed_as_missing(tmp_path: Path) -> None:
    a = build.hash_inputs(tmp_path, ["nope"], [], ["x"], [])
    (tmp_path / "nope").write_text("")
    assert build.hash_inputs(tmp_path, ["nope"], [], ["x"], []) != a


def test_version_lines_by_prefix() -> None:
    pins = parse_versions("# c\nQEMU_TAG=v1\nQEMU_REPO=u\nTFA_TAG=v2\n\nbad line\n")
    assert pins == {"QEMU_TAG": "v1", "QEMU_REPO": "u", "TFA_TAG": "v2"}
    assert build.version_lines(build.COMPONENTS["qemu"], pins) == ["QEMU_REPO=u", "QEMU_TAG=v1"]


def test_order_puts_deps_first() -> None:
    assert build.order(["tfa"]) == ["uboot", "tfa"]
    assert build.order(["rootfs", "tfa"]) == ["linux", "rootfs", "uboot", "tfa"]
    assert build.order(["rootfs"], with_deps=False) == ["rootfs"]
    with pytest.raises(ValueError):
        build.order(["nope"])


def test_order_detects_cycles() -> None:
    comps = {"a": build._c("a", ["x"], [], deps=["b"]), "b": build._c("b", ["x"], [], deps=["a"])}
    with pytest.raises(ValueError, match="cycle"):
        build.order(["a"], comps)


def test_stamp_roundtrip(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("CHIPSIM_WORK", str(tmp_path))
    assert build.read_stamp("qemu") is None
    build.write_stamp("qemu", build.Stamp("abc", "2026-12-04T10:00:00Z", 12.5))
    st = build.read_stamp("qemu")
    assert st is not None and st.hash == "abc"
    assert (tmp_path / "stamps" / "qemu.json").exists()


def test_plan_reports_why(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("CHIPSIM_WORK", str(tmp_path))
    (c, hsh, stale, why), = build.plan(["rtl"])
    assert stale and why == "no stamp"
    build.write_stamp("rtl", build.Stamp(hsh, "t", 1.0))
    (_, _, stale, why), = build.plan(["rtl"])
    assert stale and why.startswith("output missing")
    for o in c.outputs:
        (tmp_path / o).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / o).write_text("")
    (_, _, stale, why), = build.plan(["rtl"])
    assert not stale and why == ""
