"""Measure service changes caused by simultaneous road and vertex closures."""
from itertools import tee

if __package__:
    from .graph_weighted import Nearest, compare_paths, compare_sources
else:
    from graph_weighted import Nearest, compare_paths, compare_sources


def _label(route):
    return Nearest(route.ids[-1], route.ids[0], route.cost, len(route.ids)//2) if route else None


def graph_impact(connection, sources, targets, *, closures, direction="out", edge_tag=None,
                 min_weight=None, max_cost=None, max_rows=100000, max_sources=100000,
                 max_targets=100000, details=False, routes=False, max_output_ids=100000,
                 backend="auto", backup=False):
    """Compare nearest assignments over one read view. Each repeated target is a request."""
    if any(type(n) is not int or n < 1 for n in (max_rows, max_sources, max_targets)):
        raise ValueError("impact requires positive row, source and target limits")
    if type(routes) is not bool:
        raise ValueError("routes must be a boolean")
    if routes and (type(max_output_ids) is not int or max_output_ids < 0):
        raise ValueError("routes require a nonnegative max_output_ids")
    batch, requests = tee(targets)
    query = compare_paths if routes else compare_sources
    options = dict(max_output_ids=max_output_ids) if routes else {}
    changes = query(connection, sources, batch, closures=closures, direction=direction, edge_tag=edge_tag,
                    min_weight=min_weight, max_cost=max_cost, max_rows=max_rows, max_sources=max_sources,
                    max_targets=max_targets, backend=backend, backup=backup, **options)
    groups, switches = {}, {}
    lost, unserved, entries = [], [], []
    switched = higher = extra = label_changes = route_changes = 0
    protected_before = protected_after = 0
    newly_exposed, lost_both = [], []

    def group(source):
        if source not in groups:
            groups[source] = dict(source=source, before=0, after=0, gained=0, transferred=0,
                                  lost=0, higher_cost=0, extra_cost=0)
            if backup:
                groups[source].update(newly_exposed=0, lost_both=0)
        return groups[source]

    for target, change in zip(requests, changes):
        before, after = change
        if backup:
            spare_a = before.backup if before else None
            spare_b = after.backup if after else None
            protected_before += spare_a is not None
            protected_after += spare_b is not None
            before = before.primary if before else None
            after = after.primary if after else None
        if routes:
            path_a, path_b = before, after
            before, after = _label(before), _label(after)
        if details:
            entry = dict(target=target, before=before._asdict() if before else None,
                         after=after._asdict() if after else None)
            if routes:
                entry.update(before_ids=path_a.ids if before else None, after_ids=path_b.ids if after else None)
            if backup:
                for key, spare in (("backup_before", spare_a), ("backup_after", spare_b)):
                    label = _label(spare) if routes else spare
                    entry[key] = label._asdict() if label else None
                    if routes:
                        entry[key + "_ids"] = spare.ids if spare else None
            entries.append(entry)
        if before is None:
            unserved.append(target)
            continue
        origin = group(before.source)
        origin["before"] += 1
        if backup and spare_a and not spare_b:
            if after is None:
                lost_both.append(target)
                origin["lost_both"] += 1
            else:
                newly_exposed.append(target)
                origin["newly_exposed"] += 1
        if after is None:
            origin["lost"] += 1
            lost.append(target)
            continue
        destination = group(after.source)
        destination["after"] += 1
        delta = after.cost - before.cost
        extra += delta
        origin["extra_cost"] += delta
        if delta:
            higher += 1
            origin["higher_cost"] += 1
        if before != after:
            label_changes += 1
        if routes and path_a.ids != path_b.ids:
            route_changes += 1
        if before.source != after.source:
            switched += 1
            origin["transferred"] += 1
            destination["gained"] += 1
            key = before.source, after.source
            if key not in switches:
                switches[key] = dict(source=before.source, destination=after.source, requests=0, extra_cost=0)
            switches[key]["requests"] += 1
            switches[key]["extra_cost"] += delta

    assigned = len(changes) - len(unserved)
    result = dict(schema_version=1, direction=direction, max_cost=max_cost,
                  vertex_ids_requested=len(closures.vertices), edge_ids_requested=len(closures.edges),
                  requested=len(changes), assigned_before=assigned, assigned_after=assigned-len(lost),
                  unassigned_before=unserved, lost_targets=lost, changed_labels=label_changes,
                  changed_source=switched, higher_cost=higher, extra_cost=extra,
                  by_source=[groups[s] for s in sorted(groups)],
                  transfers=[switches[k] for k in sorted(switches)])
    if routes:
        result["changed_routes"] = route_changes
    if backup:
        result.update(protected_before=protected_before, protected_after=protected_after,
                      newly_exposed_targets=newly_exposed, lost_both_targets=lost_both)
    if details:
        result["changes"] = entries
    return result
