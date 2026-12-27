"""Stand-in for jsonschema in the Zephyr build: Zephyr only uses it to check the board, SoC and module descriptions,
which are pinned here and passed the real one. It accepts everything."""
from . import exceptions, validators  # noqa: F401
