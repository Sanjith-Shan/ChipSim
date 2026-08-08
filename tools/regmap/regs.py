"""Stdlib-only register API for the harness and vector tools: `from tools.regmap import regs`."""
from .generated.chipsim_dma_regs import *  # noqa: F401,F403
from .generated.chipsim_dma_regs import Field, Reg, reg_at  # noqa: F401
