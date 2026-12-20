import json

from cstest import holders


def rows(**items):
    return {name: {"name": name, "bound": bound, "items": count, "bytes": count * 10} for name, (bound, count) in items.items()}


def test_check_expect():
    assert holders.check_expect({"world_zero": True, "max_items": {"A": 3}}) == ""
    assert "unknown key" in holders.check_expect({"zero": True})
    assert "takes true or false" in holders.check_expect({"steady": 1})
    assert "whole number" in holders.check_expect({"max_items": {"A": -1}})


def test_world_zero_and_limits():
    dumps = [rows(A=("World", 2), B=("World", 0), C=("Process", 9))]
    assert holders.evaluate({"world_zero": True}, dumps) == ["holders: World rows held after the world's end: A 2"]
    assert holders.evaluate({"world_zero": True, "max_items": {"A": 2}}, dumps) == []
    assert holders.evaluate({"max_items": {"C": 8}}, dumps) == ["holders: C holds 9 items, more than 8"]
    assert holders.evaluate({"max_items": {"Z": 1}}, dumps) == ["holders: no row named Z"]


def test_at():
    dumps = [rows(A=("World", 0)), rows(A=("World", 5))]
    assert holders.evaluate({"world_zero": True, "at": 1}, dumps) == []
    assert holders.evaluate({"world_zero": True}, dumps) == ["holders: World rows held after the world's end: A 5"]
    assert "did not write" in holders.evaluate({"world_zero": True, "at": 3}, dumps)[0]
    assert "census number" in holders.check_expect({"at": 0})


def test_steady():
    first, second = rows(P=("Process", 1)), rows(P=("Process", 4))
    assert holders.evaluate({"steady": True}, [first, second, rows(P=("Process", 4))]) == []
    assert "grew" in holders.evaluate({"steady": True}, [first, second, rows(P=("Process", 5))])[0]
    assert "at least three" in holders.evaluate({"steady": True}, [first, second])[0]


def test_check_run(tmp_path):
    (tmp_path / "CommunityShaders-Holders-1.json").write_text(json.dumps({"rows": [{"name": "A", "bound": "World", "items": 1}]}))
    (tmp_path / "CommunityShaders-Holders-2.json").write_text(json.dumps({"rows": [{"name": "A", "bound": "World", "items": 0}]}))
    result = holders.check_run({"holders": {"world_zero": True}}, tmp_path)
    assert result["failures"] == [] and result["censuses"] == 2
    assert holders.check_run({"holders": {"world_zero": True}}, tmp_path / "none")["failures"]
    assert holders.check_run({}, tmp_path) == {"checked": False, "failures": []}


def test_menu_growth():
    assert "census numbers" in holders.check_expect({"menus": [2]})
    world, menu = rows(E=("Record", 20000)), rows(E=("Record", 7000))
    dumps = [world, menu, world, rows(E=("Record", 7500)), world, rows(E=("Record", 13000))]
    expect = {"menus": [2, 4, 6], "menu_growth": {"E": 10}}
    assert holders.evaluate(expect, dumps) == [
        "holders: E grew from 7000 items at menu census 2 to 13000 at census 6, more than 10%"]
    assert holders.evaluate(expect, dumps[:5] + [menu]) == []
    assert holders.evaluate({"menus": [2, 4]}, dumps) == ["holders: menus and menu_growth go together"]
