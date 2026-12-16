"""Bounded, reusable vertex and edge exclusions for one graph query."""
from dataclasses import dataclass

if __package__:
    from .graph_components import _integer
else:
    from graph_components import _integer


@dataclass(frozen=True, init=False)
class Closures:
    """Distinct signed IDs, with a shared input cap applied before deduplication."""
    vertices: tuple
    edges: tuple

    def __init__(self, *, vertices=(), edges=(), max_ids=100000):
        if type(max_ids) is not int or max_ids < 0:
            raise ValueError("max_ids must be a nonnegative integer")
        remaining = max_ids
        for name, items in (("vertices", vertices), ("edges", edges)):
            result = set()
            for item in items:
                if not remaining:
                    raise ValueError("closures exceed max_ids")
                remaining -= 1
                result.add(_integer(item))
            object.__setattr__(self, name, tuple(sorted(result)))

    def __bool__(self):
        return bool(self.vertices or self.edges)


def closure_options(closures):
    if closures is None:
        return {}
    if not isinstance(closures, Closures):
        raise ValueError("expected Closures(vertices=..., edges=...)")
    return {"closures": (closures.vertices, closures.edges)}
