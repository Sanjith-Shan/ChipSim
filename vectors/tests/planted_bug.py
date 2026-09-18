"""A deliberately broken copy of the spec model, used to prove the cross-check and the shrinker
catch real divergences. Bug: an ABORT that lands while a chunk is in flight counts one byte
too many in CH_BYTES_DONE (a classic off-by-one in a progress counter).

    python -m vectors.tests.planted_bug --vec in.vec --out out.jsonl
"""

from __future__ import annotations

import sys

from vectors.specmodel import Channel, Err, Phase, SpecModel
from vectors.specmodel_runner import main as runner_main


class AbortOffByOne(SpecModel):
    def _fail(self, c: Channel, code: Err, t: int) -> None:
        in_flight = c.phase in (Phase.READ, Phase.WRITE)
        super()._fail(c, code, t)
        if code is Err.ABORTED and in_flight:
            c.bytes_done = (c.bytes_done + 1) & 0xFFFF_FFFF  # the planted bug


if __name__ == "__main__":
    sys.exit(runner_main(model_name="spec-bug", make_model=AbortOffByOne))
