"""Inject scenarios: registry, patch metadata, and that every mutation still applies."""

import shutil

import pytest

from harness import inject


def test_patch_header() -> None:
    text = ("Mutation: W1C clears every bit\nExpect: smoke\nSpec: 2.1\n\n"
            "--- a/qemu/hw/dma/chipsim_dma.c\n+++ b/qemu/hw/dma/chipsim_dma.c\nFoo: not meta\n")
    assert inject.parse_patch_header(text) == {"mutation": "W1C clears every bit",
                                               "expect": "smoke", "spec": "2.1"}


def test_registry() -> None:
    s = inject.scenarios()
    assert {"fault-src", "fault-recovery"} <= set(s)
    assert s["fault-recovery"].baremetal_bin == "baremetal/baremetal-fault.bin"
    assert "-global" in s["fault-src"].qemu_args
    muts = [x for x in s.values() if x.kind == "mutation"]
    assert len(muts) >= 5
    for m in muts:
        assert m.patch is not None and m.title and m.expect
        assert "models" not in m.stages and m.stages[0] == "spec"


@pytest.mark.skipif(shutil.which("patch") is None, reason="needs patch(1)")
def test_every_mutation_applies_to_current_source() -> None:
    bad = [(name, msg) for name, ok, msg in inject.check_patches() if not ok]
    assert not bad, bad


def test_caught_stage_ignores_stages_failing_on_the_good_build() -> None:
    from harness.result import FAIL, NOT_RUN, PASS, StageResult
    res = [StageResult("spec", PASS), StageResult("qtest", FAIL), StageResult("crosscheck", FAIL),
           StageResult("boot", NOT_RUN)]
    assert inject.caught_stage(res, None).stage == "qtest"  # type: ignore[union-attr]
    base = {"spec": PASS, "qtest": FAIL, "crosscheck": PASS, "boot": PASS}
    assert inject.caught_stage(res, base).stage == "crosscheck"  # type: ignore[union-attr]
    assert inject.caught_stage(res[:2], base) is None
