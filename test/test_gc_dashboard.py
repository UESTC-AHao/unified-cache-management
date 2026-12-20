"""Structural checks for the ucm-gc Grafana dashboard.

The daemon exports these series from C++ (gc_metrics_server.cc), so the dashboard and the
exporter must agree on names and labels; a renamed series would otherwise surface only as an
empty panel in production.
"""

import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DASHBOARD = ROOT / "examples" / "metrics" / "grafana_gc.json"
EXPORTER = ROOT / "ucm" / "store" / "posix" / "cc" / "gcd" / "gc_metrics_server.cc"

def _load():
    return json.loads(DASHBOARD.read_text(encoding="utf-8"))

def _exported_names():
    source = EXPORTER.read_text(encoding="utf-8")
    return set(re.findall(r'\{"(posix_(?:gc|store)_[a-z_]+)",', source)) | set(
        re.findall(r'w\.Family\("(posix_gc_[a-z_]+)"', source)
    )

def test_identity_is_stable():
    board = _load()
    assert board["uid"] == "ucm-posix-gc"
    assert board["id"] is None
    assert "ucm-gc" in board["tags"]

def test_every_queried_series_is_exported_by_the_daemon():
    exported = _exported_names()
    assert {"posix_gc_up", "posix_gc_running", "posix_store_usage_ratio"} <= exported
    queried = set()
    for panel in _load()["panels"]:
        for target in panel.get("targets", []):
            queried |= set(re.findall(r"ucm:(posix_[a-z_]+)", target["expr"]))
    assert queried, "dashboard queries no ucm-gc series"
    assert queried <= exported, sorted(queried - exported)

def test_per_target_panels_filter_and_split_by_backend():
    for panel in _load()["panels"]:
        for target in panel.get("targets", []):
            expr = target["expr"]
            if "posix_gc_up" in expr or "posix_gc_targets" in expr:
                assert "backend" not in expr
                continue
            assert 'backend=~"$backend"' in expr, panel["title"]
            assert "by (backend)" in expr, panel["title"]

def test_panels_are_documented_and_do_not_overlap():
    board = _load()
    ids = [panel["id"] for panel in board["panels"]]
    assert len(ids) == len(set(ids))
    occupied = set()
    for panel in board["panels"]:
        if panel["type"] != "row":
            assert "代码位置" in panel["description"], panel["title"]
        grid = panel["gridPos"]
        assert grid["x"] + grid["w"] <= 24, panel["title"]
        for x in range(grid["x"], grid["x"] + grid["w"]):
            for y in range(grid["y"], grid["y"] + grid["h"]):
                assert (x, y) not in occupied, panel["title"]
                occupied.add((x, y))

def test_variables_cascade_from_job_to_backend():
    variables = {item["name"]: item for item in _load()["templating"]["list"]}
    assert set(variables) == {"DS_PROMETHEUS", "job", "root", "backend"}
    assert 'job=~"$job"' in variables["root"]["definition"]
    assert 'root=~"$root"' in variables["backend"]["definition"]
