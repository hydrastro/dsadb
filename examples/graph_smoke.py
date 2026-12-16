"""Small in-memory check for the optional graph-enabled extension."""
import dsadb
from examples.graph_paths import DDL
from examples.graph_closures import Closures
from examples.graph_risk import rank_closures
from examples.graph_weighted import compare_paths
from examples.graph_weighted import (Nearest, NearestPair, Route, RoutePair, cheapest_path, costs_from,
                                     minimum_costs, nearest_paths, nearest_sources,
                                     nearest_two_paths, nearest_two_sources)
from examples.graph_queries import component_count, component_sizes, components, connected

with dsadb.connect() as db:
    for s in DDL:
        db.execute(s)
    db.execute("INSERT INTO graph_vertex VALUES(1,NULL),(2,NULL),(3,NULL),(4,NULL)")
    db.execute("INSERT INTO graph_edge VALUES(7,1,2,'a',5),(8,2,1,'a',0),(9,2,3,'b',2)")
    assert components(db, backend="native") == [(1, 1), (2, 1), (3, 1), (4, 4)]
    assert component_count(db, mode="strong") == 3
    assert component_sizes(db, mode="strong") == [(1, 2), (3, 1), (4, 1)]
    assert connected(db, [(1, 3), (1, 4), (5, 5)]) == [True, False, None]
    assert cheapest_path(db, 1, 3, backend="native") == Route(7, (1, 7, 2, 9, 3))
    assert minimum_costs(db, [(1, 3), (2, 3), (4, 3)]) == [7, 2, None]
    assert costs_from(db, 1, max_cost=5, backend="native") == [(1, 0), (2, 5)]
    assert nearest_sources(db, [1, 2], [3, 4], backend="native") == [Nearest(3, 2, 2, 1), None]
    assert nearest_paths(db, [1, 2], [3], backend="native") == [Route(2, (2, 9, 3))]
    assert nearest_two_sources(db, [1, 2], [3, 4], backend="native") == [
        NearestPair(Nearest(3, 2, 2, 1), Nearest(3, 1, 7, 2)), None]
    assert nearest_two_paths(db, [1, 2], [3], backend="native") == [
        RoutePair(Route(2, (2, 9, 3)), Route(7, (1, 7, 2, 9, 3)))]
    closed = Closures(vertices=[2])
    change, = compare_paths(db, [1], [3], closures=closed, backend="native")
    assert change.before == Route(7, (1, 7, 2, 9, 3)) and change.after is None
    change, = compare_paths(db, [1, 2], [3], closures=Closures(edges=[7]), backup=True, backend="native")
    assert change.before.backup == Route(7, (1, 7, 2, 9, 3)) and change.after.backup is None
    assert connected(db, [(1, 3), (2, 2)], closures=closed, backend="native") == [False, None]
    risk = rank_closures(db, [1, 2], [3, 4], candidates=Closures(edges=[7, 9]), backend="native")
    assert [(r["id"], r["lost_both"], r["newly_exposed"]) for r in risk["ranking"]] == [(9, 1, 0), (7, 0, 1)]
print("Graph API smoke passed")
