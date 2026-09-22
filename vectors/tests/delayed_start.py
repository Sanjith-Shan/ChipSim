"""A stand-in for a contention-modelling model's leftover-burst behaviour (spec 5.2): the spec
model, except that a START inside a leftover window begins its first fetch only when the
cut-off burst has left the bus. Used to test how the cross-check classifies such vectors.

    python -m vectors.tests.delayed_start --vec in.vec --out out.jsonl
"""

from __future__ import annotations

import sys

from vectors.specmodel import Channel, SpecModel
from vectors.specmodel_runner import main as runner_main


class DelayedStart(SpecModel):
    def _begin_fetch(self, c: Channel, t: int) -> None:
        if c.desc_count == 0 and c.index not in self._waiting_for_bus and self.leftover_until > t:
            self._waiting_for_bus.add(c.index)
            c.event_t = self.leftover_until  # first fetch waits for the bus
            return
        super()._begin_fetch(c, t)

    def _reset_block(self) -> None:
        super()._reset_block()
        self._waiting_for_bus: set[int] = set()

    def _step(self, c: Channel, t: int) -> None:
        if c.index in self._waiting_for_bus:
            self._waiting_for_bus.discard(c.index)
            return super()._begin_fetch(c, t)
        super()._step(c, t)


if __name__ == "__main__":
    sys.exit(runner_main(model_name="delayed-start", make_model=DelayedStart))
