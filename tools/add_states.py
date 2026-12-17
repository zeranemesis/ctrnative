"""python tools/add_states.py <cache>: the draw states the PC's games met, gathered into tools/known_states (shipped)."""
import sys
from pathlib import Path

from ctrn import merge_states

here = Path(__file__).parent / "known_states"
here.mkdir(exist_ok=True)
for met in sorted(Path(sys.argv[1]).glob("games/*/pipelines.pnpl.generic")):
    if n := merge_states(here / f"{met.parent.name}.generic", met):
        print(met.parent.name, n, "new")
